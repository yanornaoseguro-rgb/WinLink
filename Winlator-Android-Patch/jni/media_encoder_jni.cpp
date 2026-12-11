#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <android/log.h>
#include <android/native_window.h>
#include <arpa/inet.h>
#include <jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/protocol.h"

#ifndef EGL_RECORDABLE_ANDROID
#define EGL_RECORDABLE_ANDROID 0x3142
#endif

#define LOG_TAG "WLMediaEncoder"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

using namespace wl::proto;

static_assert(std::endian::native == std::endian::little);

constexpr uint32_t kFlagKey = 1;     // BUFFER_FLAG_KEY_FRAME / SYNC_FRAME
constexpr uint32_t kFlagConfig = 2;  // BUFFER_FLAG_CODEC_CONFIG
constexpr int32_t kColorFormatSurface = 0x7F000789;

const float kQuad[16] = {
    -1.f, -1.f, 0.f, 1.f,  //
    1.f,  -1.f, 1.f, 1.f,  //
    -1.f, 1.f,  0.f, 0.f,  //
    1.f,  1.f,  1.f, 0.f,
};

uint64_t mono_ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

GLuint compile_shader(GLenum type, const char* src) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, nullptr);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    glDeleteShader(s);
    return 0;
  }
  return s;
}

AMediaCodec* configure_codec(const char* mime, int w, int h, int fps, int kbps, int iframe_s,
                             bool cbr) {
  AMediaCodec* mc = AMediaCodec_createEncoderByType(mime);
  if (!mc) return nullptr;
  AMediaFormat* f = AMediaFormat_new();
  AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
  AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, w);
  AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, h);
  AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_BIT_RATE, kbps * 1000);
  AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
  AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, iframe_s);
  AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, kColorFormatSurface);
  AMediaFormat_setInt32(f, "low-latency", 1);  // MediaFormat.KEY_LOW_LATENCY
  AMediaFormat_setInt32(f, "priority", 0);     // tempo real
  AMediaFormat_setInt32(f, "max-b-frames", 0);
  if (cbr) AMediaFormat_setInt32(f, "bitrate-mode", 2);  // BITRATE_MODE_CBR
  media_status_t st = AMediaCodec_configure(mc, f, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
  AMediaFormat_delete(f);
  if (st != AMEDIA_OK) {
    AMediaCodec_delete(mc);
    return nullptr;
  }
  return mc;
}

struct Encoder {
  int width = 0, height = 0, fps = 0, kbps = 0, iframe_s = 1;
  bool bgra = false;
  VideoCodec codec = VideoCodec::H264;

  AMediaCodec* mc = nullptr;
  ANativeWindow* win = nullptr;

  EGLDisplay dpy = EGL_NO_DISPLAY;
  EGLContext ctx = EGL_NO_CONTEXT;
  EGLSurface surf = EGL_NO_SURFACE;
  GLuint prog = 0, tex = 0;

  std::atomic<bool> stop{false};
  std::mutex mu;
  std::condition_variable cv;
  std::vector<uint8_t> back, front;
  bool has_frame = false;
  uint64_t back_ts_ns = 0;
  std::thread render_th, out_th;

  int sock = -1;
  uint32_t seq = 0;
  std::atomic<bool> need_key{true};
  uint64_t last_try_ns = 0;
  std::vector<uint8_t> config;

  ~Encoder() { shutdown(); }

  // ------------------------------------------------------------ EGL / GL
  bool init_egl() {
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, nullptr, nullptr)) return false;
    const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                         EGL_RED_SIZE,        8,                  EGL_GREEN_SIZE,   8,
                         EGL_BLUE_SIZE,       8,                  EGL_RECORDABLE_ANDROID, 1,
                         EGL_NONE};
    EGLConfig cfg = nullptr;
    EGLint n = 0;
    if (!eglChooseConfig(dpy, ca, &cfg, 1, &n) || n < 1) return false;
    const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    if (ctx == EGL_NO_CONTEXT) return false;
    surf = eglCreateWindowSurface(dpy, cfg, win, nullptr);
    if (surf == EGL_NO_SURFACE) return false;
    if (!eglMakeCurrent(dpy, surf, surf, ctx)) return false;

    std::string fs =
        std::string("precision mediump float;varying vec2 v;uniform sampler2D s;"
                    "void main(){gl_FragColor=texture2D(s,v).") +
        (bgra ? "bgra" : "rgba") + ";}";
    GLuint vsh = compile_shader(
        GL_VERTEX_SHADER, "attribute vec2 p;attribute vec2 t;varying vec2 v;"
                          "void main(){gl_Position=vec4(p,0.,1.);v=t;}");
    GLuint fsh = compile_shader(GL_FRAGMENT_SHADER, fs.c_str());
    if (!vsh || !fsh) return false;
    prog = glCreateProgram();
    glAttachShader(prog, vsh);
    glAttachShader(prog, fsh);
    glBindAttribLocation(prog, 0, "p");
    glBindAttribLocation(prog, 1, "t");
    glLinkProgram(prog);
    glDeleteShader(vsh);
    glDeleteShader(fsh);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) return false;
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "s"), 0);

    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glViewport(0, 0, width, height);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, kQuad);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, kQuad + 2);
    return glGetError() == GL_NO_ERROR;
  }

  void teardown_egl() {
    if (dpy == EGL_NO_DISPLAY) return;
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
    if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
    surf = EGL_NO_SURFACE;
    ctx = EGL_NO_CONTEXT;
    dpy = EGL_NO_DISPLAY;  // sem eglTerminate: o display e compartilhado com o resto do processo
  }

  void render_loop(std::promise<bool> ready) {
    bool ok = init_egl();
    ready.set_value(ok);
    if (!ok) {
      teardown_egl();
      return;
    }
    auto present_time = reinterpret_cast<PFNEGLPRESENTATIONTIMEANDROIDPROC>(
        eglGetProcAddress("eglPresentationTimeANDROID"));
    for (;;) {
      uint64_t ts;
      {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait(lk, [&] { return stop.load() || has_frame; });
        if (stop.load()) break;
        std::swap(back, front);
        ts = back_ts_ns;
        has_frame = false;
      }
      glBindTexture(GL_TEXTURE_2D, tex);
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, front.data());
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      if (present_time) present_time(dpy, surf, static_cast<EGLnsecsANDROID>(ts));
      eglSwapBuffers(dpy, surf);
    }
    teardown_egl();
  }

  // ------------------------------------------------------------ rede
  bool try_connect() {
    int s = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(kVideoPort);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
      ::close(s);
      return false;
    }
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    timeval tv{0, 500000};
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int buf = 1 << 20;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
    sock = s;
    return true;
  }

  void close_sock() {
    if (sock >= 0) {
      ::close(sock);
      sock = -1;
    }
  }

  bool ensure_connected() {
    if (sock >= 0) return true;
    uint64_t now = mono_ns();
    if (now - last_try_ns < 500000000ull) return false;
    last_try_ns = now;
    if (!try_connect()) return false;
    need_key.store(true);
    request_keyframe();
    LOGI("conectado em 127.0.0.1:%u", static_cast<unsigned>(kVideoPort));
    return true;
  }

  bool send_iov(iovec* iov, int cnt) {
    while (cnt > 0) {
      msghdr m{};
      m.msg_iov = iov;
      m.msg_iovlen = static_cast<size_t>(cnt);
      ssize_t r = ::sendmsg(sock, &m, MSG_NOSIGNAL);
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) return false;
      size_t left = static_cast<size_t>(r);
      while (cnt > 0 && left >= iov->iov_len) {
        left -= iov->iov_len;
        ++iov;
        --cnt;
      }
      if (cnt > 0) {
        iov->iov_base = static_cast<uint8_t*>(iov->iov_base) + left;
        iov->iov_len -= left;
      }
    }
    return true;
  }

  void request_keyframe() {
    if (!mc) return;
    AMediaFormat* p = AMediaFormat_new();
    AMediaFormat_setInt32(p, "request-sync", 0);
    AMediaCodec_setParameters(mc, p);
    AMediaFormat_delete(p);
  }

  void set_bitrate(int new_kbps) {
    if (!mc || new_kbps <= 0) return;
    AMediaFormat* p = AMediaFormat_new();
    AMediaFormat_setInt32(p, "video-bitrate", new_kbps * 1000);
    AMediaCodec_setParameters(mc, p);
    AMediaFormat_delete(p);
  }

  void send_frame(const uint8_t* data, size_t n, bool key, int64_t pts_us) {
    if (!ensure_connected()) return;
    if (need_key.load() && !key) return;
    const bool with_cfg = key && !config.empty();
    const size_t total = n + (with_cfg ? config.size() : 0);

    PacketHeader h{};
    h.magic = kMagic;
    h.type = static_cast<uint8_t>(MsgType::Video);
    h.version = kVersion;
    h.flags = 0;
    h.payload_size = static_cast<uint32_t>(sizeof(VideoPayload) + total);
    h.sequence = seq++;
    h.timestamp_us = mono_ns() / 1000;

    VideoPayload vp{};
    vp.codec = static_cast<uint8_t>(codec);
    vp.flags = key ? kVideoFlagKeyframe : 0;
    vp.width = static_cast<uint16_t>(width);
    vp.height = static_cast<uint16_t>(height);
    vp.reserved = 0;
    vp.pts_us = static_cast<uint64_t>(pts_us);
    vp.data_size = static_cast<uint32_t>(total);

    iovec iov[4];
    int cnt = 0;
    iov[cnt++] = {&h, sizeof h};
    iov[cnt++] = {&vp, sizeof vp};
    if (with_cfg) iov[cnt++] = {config.data(), config.size()};
    iov[cnt++] = {const_cast<uint8_t*>(data), n};

    if (!send_iov(iov, cnt)) {
      LOGE("falha no envio, reconectando");
      close_sock();
      need_key.store(true);
      return;
    }
    if (key) need_key.store(false);
  }

  void output_loop() {
    while (!stop.load()) {
      AMediaCodecBufferInfo info{};
      ssize_t idx = AMediaCodec_dequeueOutputBuffer(mc, &info, 10000);
      if (idx >= 0) {
        size_t cap = 0;
        uint8_t* buf = AMediaCodec_getOutputBuffer(mc, static_cast<size_t>(idx), &cap);
        if (buf && info.size > 0 && static_cast<size_t>(info.offset) + static_cast<size_t>(info.size) <= cap) {
          const uint8_t* p = buf + info.offset;
          size_t n = static_cast<size_t>(info.size);
          if (info.flags & kFlagConfig) {
            config.assign(p, p + n);
          } else {
            send_frame(p, n, (info.flags & kFlagKey) != 0, info.presentationTimeUs);
          }
        }
        AMediaCodec_releaseOutputBuffer(mc, static_cast<size_t>(idx), false);
      } else if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        ensure_connected();
      }
    }
  }

  // ------------------------------------------------------------ ciclo de vida
  bool start() {
    struct Try {
      const char* mime;
      VideoCodec c;
      bool cbr;
    };
    const char* want = codec == VideoCodec::H265 ? "video/hevc" : "video/avc";
    VideoCodec req = codec;
    const Try tries[] = {{want, req, true},
                         {want, req, false},
                         {"video/avc", VideoCodec::H264, true},
                         {"video/avc", VideoCodec::H264, false}};
    for (const Try& t : tries) {
      mc = configure_codec(t.mime, width, height, fps, kbps, iframe_s, t.cbr);
      if (mc) {
        codec = t.c;
        break;
      }
    }
    if (!mc) {
      LOGE("nenhum encoder de hardware aceitou a configuracao");
      return false;
    }
    if (AMediaCodec_createInputSurface(mc, &win) != AMEDIA_OK || !win) {
      LOGE("createInputSurface falhou");
      return false;
    }
    if (AMediaCodec_start(mc) != AMEDIA_OK) {
      LOGE("start falhou");
      return false;
    }
    back.assign(static_cast<size_t>(width) * height * 4, 0);
    front.assign(back.size(), 0);

    std::promise<bool> ready;
    std::future<bool> fut = ready.get_future();
    render_th = std::thread(&Encoder::render_loop, this, std::move(ready));
    if (!fut.get()) {
      LOGE("EGL/GL falhou");
      return false;
    }
    out_th = std::thread(&Encoder::output_loop, this);
    try_connect();
    last_try_ns = mono_ns();
    return true;
  }

  bool submit(const uint8_t* src, int stride_bytes) {
    const size_t row = static_cast<size_t>(width) * 4;
    {
      std::lock_guard<std::mutex> lk(mu);
      uint8_t* dst = back.data();
      for (int y = 0; y < height; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * row, src + static_cast<size_t>(y) * stride_bytes, row);
      }
      back_ts_ns = mono_ns();
      has_frame = true;
    }
    cv.notify_one();
    return true;
  }

  void shutdown() {
    stop.store(true);
    cv.notify_all();
    if (render_th.joinable()) render_th.join();
    if (out_th.joinable()) out_th.join();
    if (mc) {
      AMediaCodec_stop(mc);
      AMediaCodec_delete(mc);
      mc = nullptr;
    }
    if (win) {
      ANativeWindow_release(win);
      win = nullptr;
    }
    close_sock();
  }
};

}  // namespace

extern "C" {

JNIEXPORT jlong JNICALL Java_com_winlator_link_MediaEncoder_nativeCreate(
    JNIEnv*, jclass, jint codec, jint width, jint height, jint fps, jint bitrate_kbps,
    jint iframe_seconds, jboolean bgra) {
  if (width < 16 || height < 16 || width > 8192 || height > 8192 || (width & 1) || (height & 1) ||
      fps < 1 || fps > 240 || bitrate_kbps < 100) {
    LOGE("parametros invalidos");
    return 0;
  }
  auto* e = new Encoder();
  e->width = width;
  e->height = height;
  e->fps = fps;
  e->kbps = bitrate_kbps;
  e->iframe_s = iframe_seconds < 1 ? 1 : iframe_seconds;
  e->bgra = bgra == JNI_TRUE;
  e->codec = codec == static_cast<jint>(VideoCodec::H265) ? VideoCodec::H265 : VideoCodec::H264;
  if (!e->start()) {
    delete e;
    return 0;
  }
  return reinterpret_cast<jlong>(e);
}

JNIEXPORT jboolean JNICALL Java_com_winlator_link_MediaEncoder_nativeSubmitFrame(
    JNIEnv* env, jclass, jlong handle, jobject buffer, jint stride_bytes) {
  auto* e = reinterpret_cast<Encoder*>(handle);
  if (!e || !buffer) return JNI_FALSE;
  auto* p = static_cast<uint8_t*>(env->GetDirectBufferAddress(buffer));
  jlong cap = env->GetDirectBufferCapacity(buffer);
  if (!p || cap < 0) return JNI_FALSE;
  const jlong row = static_cast<jlong>(e->width) * 4;
  if (stride_bytes < row || cap < static_cast<jlong>(stride_bytes) * (e->height - 1) + row) return JNI_FALSE;
  return e->submit(p, stride_bytes) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_winlator_link_MediaEncoder_nativeRequestKeyframe(JNIEnv*, jclass,
                                                                                  jlong handle) {
  if (auto* e = reinterpret_cast<Encoder*>(handle)) e->request_keyframe();
}

JNIEXPORT void JNICALL Java_com_winlator_link_MediaEncoder_nativeSetBitrate(JNIEnv*, jclass,
                                                                             jlong handle, jint kbps) {
  if (auto* e = reinterpret_cast<Encoder*>(handle)) e->set_bitrate(kbps);
}

JNIEXPORT void JNICALL Java_com_winlator_link_MediaEncoder_nativeDestroy(JNIEnv*, jclass, jlong handle) {
  delete reinterpret_cast<Encoder*>(handle);
}

}  // extern "C"
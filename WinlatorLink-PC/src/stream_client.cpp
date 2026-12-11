#include "stream_client.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <SDL.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace wl {
namespace {

using namespace proto;

constexpr std::uint32_t kMaxPayload = 32u * 1024u * 1024u;

bool sendAll(SOCKET s, const void* data, std::size_t n) {
    const char* p = static_cast<const char*>(data);
    while (n > 0) {
        const int chunk = static_cast<int>(std::min<std::size_t>(n, 1u << 20));
        const int r = ::send(s, p, chunk, 0);
        if (r <= 0) return false;
        p += r;
        n -= static_cast<std::size_t>(r);
    }
    return true;
}

bool recvAll(SOCKET s, void* data, std::size_t n) {
    char* p = static_cast<char*>(data);
    while (n > 0) {
        const int chunk = static_cast<int>(std::min<std::size_t>(n, 1u << 20));
        const int r = ::recv(s, p, chunk, 0);
        if (r <= 0) return false;
        p += r;
        n -= static_cast<std::size_t>(r);
    }
    return true;
}

std::uint64_t nowUs() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

// Escolhe o formato de hardware quando oferecido; caso contrario, um formato de software.
AVPixelFormat getHwFormat(AVCodecContext* ctx, const AVPixelFormat* fmts) {
    auto* hw = static_cast<HwState*>(ctx->opaque);
    for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (hw && static_cast<int>(*p) == hw->pixFmt) {
            hw->active = true;
            return *p;
        }
    }
    if (hw) hw->active = false;
    for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p) {
        const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(*p);
        if (d && !(d->flags & AV_PIX_FMT_FLAG_HWACCEL)) return *p;
    }
    return AV_PIX_FMT_NONE;
}

}  // namespace

StreamClient::StreamClient(Options options) : opt_(std::move(options)) {
    vframe_ = av_frame_alloc();
    swFrame_ = av_frame_alloc();
    ready_ = av_frame_alloc();
    aframe_ = av_frame_alloc();
    vpkt_ = av_packet_alloc();
    apkt_ = av_packet_alloc();
    audioRate_ = static_cast<int>(opt_.audioSampleRate);
    audioChannels_ = opt_.audioChannels;
}

StreamClient::~StreamClient() {
    stop();
    closeVideoDecoder();
    closeAudioDecoder();
    av_frame_free(&vframe_);
    av_frame_free(&swFrame_);
    av_frame_free(&ready_);
    av_frame_free(&aframe_);
    av_packet_free(&vpkt_);
    av_packet_free(&apkt_);
}

bool StreamClient::start(std::string* error) {
    if (running_) return true;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        if (error) *error = "WSAStartup falhou";
        return false;
    }
    wsaStarted_ = true;

    openAudio();
    running_ = true;
    rx_ = std::thread(&StreamClient::rxLoop, this);
    return true;
}

void StreamClient::stop() {
    if (running_.exchange(false)) {
        {
            std::lock_guard<std::mutex> lk(sendMu_);
            if (sock_ != kInvalidSock) shutdown(static_cast<SOCKET>(sock_), SD_BOTH);
        }
        if (rx_.joinable()) rx_.join();
    }
    closeAudio();
    if (wsaStarted_) {
        WSACleanup();
        wsaStarted_ = false;
    }
}

// ------------------------------------------------------------------ rede

bool StreamClient::sleepWhileRunning(int ms) const {
    for (int waited = 0; waited < ms && running_; waited += 20) Sleep(20);
    return running_;
}

std::uintptr_t StreamClient::connectOnce() {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return kInvalidSock;

    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(opt_.port);
    if (inet_pton(AF_INET, opt_.host.c_str(), &addr.sin_addr) != 1) {
        closesocket(s);
        return kInvalidSock;
    }

    bool ok = false;
    const int rc = ::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
    if (rc == 0) {
        ok = true;
    } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
        for (int waited = 0; waited < 2000 && running_; waited += 100) {
            fd_set wf, ef;
            FD_ZERO(&wf);
            FD_ZERO(&ef);
            FD_SET(s, &wf);
            FD_SET(s, &ef);
            timeval tv{0, 100000};
            const int r = select(0, nullptr, &wf, &ef, &tv);
            if (r > 0) {
                ok = FD_ISSET(s, &wf) && !FD_ISSET(s, &ef);
                break;
            }
        }
    }

    if (!ok) {
        closesocket(s);
        return kInvalidSock;
    }

    nonBlocking = 0;
    ioctlsocket(s, FIONBIO, &nonBlocking);
    const BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay),
               sizeof nodelay);
    const int rcvbuf = 4 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof rcvbuf);
    return static_cast<std::uintptr_t>(s);
}

void StreamClient::rxLoop() {
    while (running_) {
        const std::uintptr_t s = connectOnce();
        if (s == kInvalidSock) {
            sleepWhileRunning(500);
            continue;
        }

        {
            std::lock_guard<std::mutex> lk(sendMu_);
            sock_ = s;
        }
        connected_ = true;
        std::fprintf(stderr, "[stream] conectado a %s:%u\n", opt_.host.c_str(), opt_.port);

        if (sendSessionConfig()) receiveLoop(s);

        connected_ = false;
        {
            std::lock_guard<std::mutex> lk(sendMu_);
            closesocket(static_cast<SOCKET>(s));
            sock_ = kInvalidSock;
        }
        resetStreamState();
        if (running_) std::fprintf(stderr, "[stream] desconectado, tentando novamente...\n");
        sleepWhileRunning(500);
    }
}

void StreamClient::receiveLoop(std::uintptr_t sock) {
    const SOCKET s = static_cast<SOCKET>(sock);
    std::vector<std::uint8_t> buf;

    while (running_) {
        PacketHeader h;
        if (!recvAll(s, &h, sizeof h)) return;
        if (h.magic != kMagic || h.version != kVersion || h.payload_size > kMaxPayload) return;

        buf.resize(h.payload_size);
        if (h.payload_size && !recvAll(s, buf.data(), h.payload_size)) return;

        switch (static_cast<MsgType>(h.type)) {
            case MsgType::Video:
                onVideo(buf.data(), buf.size());
                break;
            case MsgType::Audio:
                onAudio(buf.data(), buf.size());
                break;
            default:
                break;
        }
    }
}

bool StreamClient::sendSessionConfig() {
    SessionConfigPayload cfg;
    std::memset(&cfg, 0, sizeof cfg);
    cfg.width = opt_.width;
    cfg.height = opt_.height;
    cfg.fps = opt_.fps;
    cfg.video_codec = static_cast<std::uint8_t>(opt_.videoCodec);
    cfg.audio_codec = static_cast<std::uint8_t>(opt_.audioCodec);
    cfg.audio_channels = opt_.audioChannels;
    cfg.audio_sample_rate = opt_.audioSampleRate;
    cfg.bitrate_kbps = opt_.bitrateKbps;
    cfg.profile = static_cast<std::uint8_t>(opt_.profile);
    const std::size_t n = std::min<std::size_t>(opt_.exePath.size(), kMaxPath - 1);
    std::memcpy(cfg.exe_path, opt_.exePath.data(), n);
    return sendPacket(MsgType::SessionConfig, &cfg, sizeof cfg);
}

bool StreamClient::sendPacket(MsgType type, const void* body, std::size_t size) {
    std::array<std::uint8_t, 512> buf;
    const std::size_t total = sizeof(PacketHeader) + size;
    if (total > buf.size()) return false;

    PacketHeader h{};
    h.magic = kMagic;
    h.type = static_cast<std::uint8_t>(type);
    h.version = kVersion;
    h.flags = 0;
    h.payload_size = static_cast<std::uint32_t>(size);
    h.sequence = seq_.fetch_add(1);
    h.timestamp_us = nowUs();
    std::memcpy(buf.data(), &h, sizeof h);
    if (size) std::memcpy(buf.data() + sizeof h, body, size);

    std::lock_guard<std::mutex> lk(sendMu_);
    if (sock_ == kInvalidSock) return false;
    return sendAll(static_cast<SOCKET>(sock_), buf.data(), total);
}

bool StreamClient::sendKey(std::uint16_t scancode, std::uint16_t vkey, bool down,
                           std::uint8_t modifiers) {
    KeyEventPayload p{};
    p.scancode = scancode;
    p.vkey = vkey;
    p.action = static_cast<std::uint8_t>(down ? KeyAction::Down : KeyAction::Up);
    p.modifiers = modifiers;
    return sendPacket(MsgType::KeyEvent, &p, sizeof p);
}

bool StreamClient::sendMouse(MouseAction action, std::uint8_t button, std::int16_t wheel,
                             std::int32_t x, std::int32_t y, std::int16_t dx, std::int16_t dy) {
    MouseEventPayload p{};
    p.action = static_cast<std::uint8_t>(action);
    p.button = button;
    p.wheel = wheel;
    p.x = x;
    p.y = y;
    p.dx = dx;
    p.dy = dy;
    return sendPacket(MsgType::MouseEvent, &p, sizeof p);
}

bool StreamClient::sendGamepad(const GamepadEventPayload& pad) {
    return sendPacket(MsgType::GamepadEvent, &pad, sizeof pad);
}

void StreamClient::resetStreamState() {
    closeVideoDecoder();
    closeAudioDecoder();
    if (audioDev_) SDL_ClearQueuedAudio(audioDev_);
}

// ----------------------------------------------------------------- video

bool StreamClient::tryOpenVideo(AVCodecContext*& out, int hwType) {
    const AVCodecID id = vcodecId_ == static_cast<std::uint8_t>(VideoCodec::H265)
                             ? AV_CODEC_ID_HEVC
                             : AV_CODEC_ID_H264;
    const AVCodec* dec = avcodec_find_decoder(id);
    if (!dec) return false;

    AVCodecContext* ctx = avcodec_alloc_context3(dec);
    if (!ctx) return false;

    AVBufferRef* dev = nullptr;
    hw_ = HwState{};

    if (hwType != AV_HWDEVICE_TYPE_NONE) {
        const auto type = static_cast<AVHWDeviceType>(hwType);
        int pix = -1;
        for (int i = 0;; ++i) {
            const AVCodecHWConfig* cfg = avcodec_get_hw_config(dec, i);
            if (!cfg) break;
            if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
                cfg->device_type == type) {
                pix = static_cast<int>(cfg->pix_fmt);
                break;
            }
        }
        if (pix < 0 || av_hwdevice_ctx_create(&dev, type, nullptr, nullptr, 0) < 0) {
            avcodec_free_context(&ctx);
            return false;
        }
        hw_.pixFmt = pix;
        ctx->hw_device_ctx = av_buffer_ref(dev);
        ctx->extra_hw_frames = 4;
        ctx->thread_count = 1;
    } else {
        ctx->thread_count = 0;
        ctx->thread_type = FF_THREAD_SLICE;
    }

    ctx->opaque = &hw_;
    ctx->get_format = getHwFormat;
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->flags2 |= AV_CODEC_FLAG2_FAST;

    if (avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        av_buffer_unref(&dev);
        hw_ = HwState{};
        return false;
    }

    out = ctx;
    hwDevice_ = dev;
    decoderName_ = hwType != AV_HWDEVICE_TYPE_NONE
                       ? av_hwdevice_get_type_name(static_cast<AVHWDeviceType>(hwType))
                       : "software";
    return true;
}

bool StreamClient::ensureVideoDecoder(std::uint8_t codec) {
    if (vready_ && vcodecId_ == codec) return true;
    closeVideoDecoder();
    vcodecId_ = codec;

    if (codec == static_cast<std::uint8_t>(VideoCodec::Raw)) {
        vready_ = true;
        return true;
    }
    if (codec != static_cast<std::uint8_t>(VideoCodec::H264) &&
        codec != static_cast<std::uint8_t>(VideoCodec::H265))
        return false;

    const int kTypes[] = {AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_DXVA2, AV_HWDEVICE_TYPE_NONE};
    for (const int t : kTypes) {
        if (tryOpenVideo(vctx_, t)) {
            vready_ = true;
            loggedDecoder_ = false;
            return true;
        }
    }
    std::fprintf(stderr, "[video] nao foi possivel abrir um decodificador para codec %u\n", codec);
    return false;
}

void StreamClient::closeVideoDecoder() {
    if (vctx_) avcodec_free_context(&vctx_);
    if (hwDevice_) av_buffer_unref(&hwDevice_);
    hw_ = HwState{};
    vready_ = false;
}

void StreamClient::onVideo(const std::uint8_t* p, std::size_t n) {
    if (n < sizeof(VideoPayload)) return;
    VideoPayload vp;
    std::memcpy(&vp, p, sizeof vp);
    const std::uint8_t* data = p + sizeof vp;
    const std::size_t size = std::min<std::size_t>(vp.data_size, n - sizeof vp);
    if (size == 0) return;
    if (!ensureVideoDecoder(vp.codec)) return;

    if (vp.codec == static_cast<std::uint8_t>(VideoCodec::Raw)) {
        ingestRaw(vp, data, size);
        return;
    }

    if (av_new_packet(vpkt_, static_cast<int>(size)) < 0) return;
    std::memcpy(vpkt_->data, data, size);
    vpkt_->pts = static_cast<std::int64_t>(vp.pts_us);
    if (vp.flags & kVideoFlagKeyframe) vpkt_->flags |= AV_PKT_FLAG_KEY;

    const int rc = avcodec_send_packet(vctx_, vpkt_);
    av_packet_unref(vpkt_);
    if (rc < 0 && rc != AVERROR(EAGAIN)) return;

    while (avcodec_receive_frame(vctx_, vframe_) >= 0) {
        publishFrame(vframe_);
        av_frame_unref(vframe_);
    }
}

// Raw = NV12 sem compressao (largura x altura do proprio pacote).
void StreamClient::ingestRaw(const VideoPayload& vp, const std::uint8_t* data, std::size_t size) {
    const int w = vp.width;
    const int h = vp.height;
    if (w <= 0 || h <= 0 || (w & 1) || (h & 1)) return;
    if (size < static_cast<std::size_t>(w) * h * 3 / 2) return;

    av_frame_unref(swFrame_);
    swFrame_->format = AV_PIX_FMT_NV12;
    swFrame_->width = w;
    swFrame_->height = h;
    if (av_frame_get_buffer(swFrame_, 32) < 0) return;

    for (int y = 0; y < h; ++y)
        std::memcpy(swFrame_->data[0] + static_cast<std::ptrdiff_t>(y) * swFrame_->linesize[0],
                    data + static_cast<std::size_t>(y) * w, static_cast<std::size_t>(w));
    const std::uint8_t* uv = data + static_cast<std::size_t>(w) * h;
    for (int y = 0; y < h / 2; ++y)
        std::memcpy(swFrame_->data[1] + static_cast<std::ptrdiff_t>(y) * swFrame_->linesize[1],
                    uv + static_cast<std::size_t>(y) * w, static_cast<std::size_t>(w));

    std::lock_guard<std::mutex> lk(frameMu_);
    av_frame_unref(ready_);
    av_frame_move_ref(ready_, swFrame_);
    hasNew_ = true;
}

void StreamClient::publishFrame(AVFrame* frame) {
    av_frame_unref(swFrame_);

    if (hw_.active && frame->format == hw_.pixFmt) {
        if (av_hwframe_transfer_data(swFrame_, frame, 0) < 0) return;
        av_frame_copy_props(swFrame_, frame);
        if (!loggedDecoder_) {
            std::fprintf(stderr, "[video] decodificacao por hardware: %s\n", decoderName_.c_str());
            loggedDecoder_ = true;
        }
    } else {
        if (av_frame_ref(swFrame_, frame) < 0) return;
        if (!loggedDecoder_) {
            std::fprintf(stderr, "[video] decodificacao por software\n");
            loggedDecoder_ = true;
        }
    }

    const int fmt = swFrame_->format;
    if (fmt != AV_PIX_FMT_NV12 && fmt != AV_PIX_FMT_YUV420P && fmt != AV_PIX_FMT_YUVJ420P) {
        if (!loggedPixFmt_) {
            std::fprintf(stderr, "[video] formato de pixel nao suportado: %s\n",
                         av_get_pix_fmt_name(static_cast<AVPixelFormat>(fmt)));
            loggedPixFmt_ = true;
        }
        av_frame_unref(swFrame_);
        return;
    }

    std::lock_guard<std::mutex> lk(frameMu_);
    av_frame_unref(ready_);
    av_frame_move_ref(ready_, swFrame_);
    hasNew_ = true;
}

void StreamClient::uploadLocked(SDL_Renderer* renderer) {
    const int w = ready_->width;
    const int h = ready_->height;
    const bool nv12 = ready_->format == AV_PIX_FMT_NV12;
    const std::uint32_t pf = nv12 ? SDL_PIXELFORMAT_NV12 : SDL_PIXELFORMAT_IYUV;

    if (!tex_ || texW_ != w || texH_ != h || texFmt_ != pf) {
        if (tex_) SDL_DestroyTexture(tex_);
        tex_ = SDL_CreateTexture(renderer, pf, SDL_TEXTUREACCESS_STREAMING, w, h);
        texW_ = w;
        texH_ = h;
        texFmt_ = pf;
        if (!tex_) {
            std::fprintf(stderr, "[video] SDL_CreateTexture falhou: %s\n", SDL_GetError());
            return;
        }
    }

    if (nv12) {
        SDL_UpdateNVTexture(tex_, nullptr, ready_->data[0], ready_->linesize[0], ready_->data[1],
                            ready_->linesize[1]);
    } else {
        SDL_UpdateYUVTexture(tex_, nullptr, ready_->data[0], ready_->linesize[0], ready_->data[1],
                             ready_->linesize[1], ready_->data[2], ready_->linesize[2]);
    }
}

bool StreamClient::render(SDL_Renderer* renderer) {
    {
        std::lock_guard<std::mutex> lk(frameMu_);
        if (hasNew_ && ready_->width > 0 && ready_->height > 0) {
            uploadLocked(renderer);
            hasNew_ = false;
        }
    }
    if (!tex_) return false;
    SDL_RenderCopy(renderer, tex_, nullptr, nullptr);
    return true;
}

void StreamClient::releaseRender() {
    std::lock_guard<std::mutex> lk(frameMu_);
    if (tex_) {
        SDL_DestroyTexture(tex_);
        tex_ = nullptr;
    }
    texW_ = texH_ = 0;
    texFmt_ = 0;
}

// ----------------------------------------------------------------- audio

void StreamClient::openAudio() {
    SDL_AudioSpec want{};
    SDL_AudioSpec have{};
    want.freq = static_cast<int>(opt_.audioSampleRate);
    want.format = AUDIO_S16SYS;
    want.channels = opt_.audioChannels;
    want.samples = 1024;
    want.callback = nullptr;  // modo fila (SDL_QueueAudio)

    audioDev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (!audioDev_) {
        std::fprintf(stderr, "[audio] SDL_OpenAudioDevice falhou: %s\n", SDL_GetError());
        return;
    }
    audioRate_ = have.freq;
    audioChannels_ = have.channels;
    SDL_PauseAudioDevice(audioDev_, 0);
}

void StreamClient::closeAudio() {
    if (audioDev_) {
        SDL_CloseAudioDevice(audioDev_);
        audioDev_ = 0;
    }
}

bool StreamClient::ensureAudioDecoder(const AudioPayload& ap) {
    if (actx_) return true;
    const AVCodec* dec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
    if (!dec) return false;

    actx_ = avcodec_alloc_context3(dec);
    if (!actx_) return false;
    actx_->sample_rate = ap.sample_rate ? static_cast<int>(ap.sample_rate) : 48000;
    av_channel_layout_default(&actx_->ch_layout, ap.channels ? ap.channels : audioChannels_);

    if (avcodec_open2(actx_, dec, nullptr) < 0) {
        avcodec_free_context(&actx_);
        return false;
    }
    return true;
}

void StreamClient::closeAudioDecoder() {
    if (actx_) avcodec_free_context(&actx_);
    if (swr_) swr_free(&swr_);
}

void StreamClient::queuePcm(const void* data, std::size_t size) {
    if (!audioDev_ || size == 0) return;
    const Uint32 limit = static_cast<Uint32>(audioRate_) * static_cast<Uint32>(audioChannels_) * 2u / 4u;
    if (SDL_GetQueuedAudioSize(audioDev_) > limit) SDL_ClearQueuedAudio(audioDev_);  // limita latencia (~250 ms)
    SDL_QueueAudio(audioDev_, data, static_cast<Uint32>(size));
}

void StreamClient::convertAndQueue(AVFrame* frame) {
    if (!swr_) {
        AVChannelLayout outLayout{};
        av_channel_layout_default(&outLayout, audioChannels_);
        const int rc = swr_alloc_set_opts2(&swr_, &outLayout, AV_SAMPLE_FMT_S16, audioRate_,
                                           &frame->ch_layout,
                                           static_cast<AVSampleFormat>(frame->format),
                                           frame->sample_rate, 0, nullptr);
        av_channel_layout_uninit(&outLayout);
        if (rc < 0 || swr_init(swr_) < 0) {
            swr_free(&swr_);
            return;
        }
    }

    const int maxOut = swr_get_out_samples(swr_, frame->nb_samples);
    if (maxOut <= 0) return;
    pcm_.resize(static_cast<std::size_t>(maxOut) * static_cast<std::size_t>(audioChannels_) * 2u);

    std::uint8_t* outPlanes[1] = {pcm_.data()};
    const int got = swr_convert(swr_, outPlanes, maxOut,
                                const_cast<const std::uint8_t**>(frame->extended_data),
                                frame->nb_samples);
    if (got > 0)
        queuePcm(pcm_.data(), static_cast<std::size_t>(got) * static_cast<std::size_t>(audioChannels_) * 2u);
}

void StreamClient::onAudio(const std::uint8_t* p, std::size_t n) {
    if (!audioDev_ || n < sizeof(AudioPayload)) return;
    AudioPayload ap;
    std::memcpy(&ap, p, sizeof ap);
    const std::uint8_t* data = p + sizeof ap;
    const std::size_t size = std::min<std::size_t>(ap.data_size, n - sizeof ap);
    if (size == 0) return;

    if (ap.codec == static_cast<std::uint8_t>(AudioCodec::Pcm16)) {
        queuePcm(data, size);
        return;
    }
    if (ap.codec != static_cast<std::uint8_t>(AudioCodec::Opus)) return;
    if (!ensureAudioDecoder(ap)) return;

    if (av_new_packet(apkt_, static_cast<int>(size)) < 0) return;
    std::memcpy(apkt_->data, data, size);
    const int rc = avcodec_send_packet(actx_, apkt_);
    av_packet_unref(apkt_);
    if (rc < 0 && rc != AVERROR(EAGAIN)) return;

    while (avcodec_receive_frame(actx_, aframe_) >= 0) {
        convertAndQueue(aframe_);
        av_frame_unref(aframe_);
    }
}

}  // namespace wl

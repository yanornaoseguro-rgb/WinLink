#pragma once
// WinlatorLink - cliente de stream (video/audio/input). Estrutura: src/stream_client.hpp
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/protocol.h"

struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwrContext;
struct SDL_Renderer;
struct SDL_Texture;

namespace wl {

struct HwState {
    int pixFmt = -1;  // AVPixelFormat do decodificador por hardware (-1 = nenhum)
    bool active = false;
};

class StreamClient {
public:
    struct Options {
        std::string host = "127.0.0.1";
        std::uint16_t port = proto::kVideoPort;
        std::uint16_t width = 1280;
        std::uint16_t height = 720;
        std::uint8_t fps = 60;
        std::uint32_t bitrateKbps = 15000;
        proto::VideoCodec videoCodec = proto::VideoCodec::H264;
        proto::AudioCodec audioCodec = proto::AudioCodec::Opus;
        std::uint8_t audioChannels = 2;
        std::uint32_t audioSampleRate = 48000;
        proto::AppProfile profile = proto::AppProfile::App;
        std::string exePath;  // UTF-8
    };

    explicit StreamClient(Options options);
    ~StreamClient();

    StreamClient(const StreamClient&) = delete;
    StreamClient& operator=(const StreamClient&) = delete;

    // Abre o audio SDL e inicia a thread de rede (conecta/reconecta sozinha).
    bool start(std::string* error = nullptr);
    void stop();
    bool connected() const { return connected_.load(); }

    // Thread principal (SDL): envia o ultimo frame decodificado ao renderer.
    // Retorna false enquanto nenhum frame chegou.
    bool render(SDL_Renderer* renderer);
    // Chamar antes de SDL_DestroyRenderer.
    void releaseRender();

    // Entrada (qualquer thread).
    bool sendKey(std::uint16_t scancode, std::uint16_t vkey, bool down, std::uint8_t modifiers);
    bool sendMouse(proto::MouseAction action, std::uint8_t button, std::int16_t wheel,
                   std::int32_t x, std::int32_t y, std::int16_t dx, std::int16_t dy);
    bool sendGamepad(const proto::GamepadEventPayload& pad);

private:
    static constexpr std::uintptr_t kInvalidSock = ~std::uintptr_t{0};

    // rede
    void rxLoop();
    std::uintptr_t connectOnce();
    void receiveLoop(std::uintptr_t sock);
    bool sendSessionConfig();
    bool sendPacket(proto::MsgType type, const void* body, std::size_t size);
    bool sleepWhileRunning(int ms) const;
    void resetStreamState();

    // video
    void onVideo(const std::uint8_t* p, std::size_t n);
    bool ensureVideoDecoder(std::uint8_t codec);
    bool tryOpenVideo(AVCodecContext*& ctx, int hwType);
    void closeVideoDecoder();
    void ingestRaw(const proto::VideoPayload& vp, const std::uint8_t* data, std::size_t size);
    void publishFrame(AVFrame* frame);
    void uploadLocked(SDL_Renderer* renderer);

    // audio
    void openAudio();
    void closeAudio();
    void onAudio(const std::uint8_t* p, std::size_t n);
    bool ensureAudioDecoder(const proto::AudioPayload& ap);
    void closeAudioDecoder();
    void convertAndQueue(AVFrame* frame);
    void queuePcm(const void* data, std::size_t size);

    Options opt_;

    // rede
    std::atomic<bool> running_{false};
    std::atomic<bool> connected_{false};
    bool wsaStarted_ = false;
    std::thread rx_;
    std::mutex sendMu_;
    std::uintptr_t sock_ = kInvalidSock;  // protegido por sendMu_
    std::atomic<std::uint32_t> seq_{0};

    // decodificacao de video (somente thread de rede)
    AVCodecContext* vctx_ = nullptr;
    AVBufferRef* hwDevice_ = nullptr;
    AVFrame* vframe_ = nullptr;
    AVFrame* swFrame_ = nullptr;
    AVPacket* vpkt_ = nullptr;
    HwState hw_;
    std::string decoderName_;
    std::uint8_t vcodecId_ = 0;
    bool vready_ = false;
    bool loggedDecoder_ = false;
    bool loggedPixFmt_ = false;

    // ultimo frame pronto (thread de rede escreve, thread principal le)
    std::mutex frameMu_;
    AVFrame* ready_ = nullptr;
    bool hasNew_ = false;
    SDL_Texture* tex_ = nullptr;
    int texW_ = 0;
    int texH_ = 0;
    std::uint32_t texFmt_ = 0;

    // audio
    std::uint32_t audioDev_ = 0;
    int audioRate_ = 48000;
    int audioChannels_ = 2;
    AVCodecContext* actx_ = nullptr;
    SwrContext* swr_ = nullptr;
    AVFrame* aframe_ = nullptr;
    AVPacket* apkt_ = nullptr;
    std::vector<std::uint8_t> pcm_;
};

}  // namespace wl

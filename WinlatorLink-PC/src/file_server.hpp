#pragma once
// WinlatorLink - servidor de arquivos remoto (TCP, multi-thread). Estrutura: src/file_server.hpp
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wl {

// Conversoes UTF-8 <-> std::filesystem::path (Windows).
std::filesystem::path utf8ToPath(const std::string& utf8);
std::string pathToUtf8(const std::filesystem::path& path);

// Expoe somente a pasta raiz informada (somente leitura) para o Android.
// Caminhos recebidos sao relativos a raiz (separador '/' ou '\') ou absolutos
// dentro da raiz; qualquer tentativa de sair dela e negada.
class FileServer {
public:
    FileServer();
    ~FileServer();

    FileServer(const FileServer&) = delete;
    FileServer& operator=(const FileServer&) = delete;

    bool start(const std::filesystem::path& rootDir, std::uint16_t port = 27184,
               std::string* error = nullptr);
    void stop();
    bool running() const { return running_.load(); }

private:
    struct Connection;

    void acceptLoop();
    void serve(Connection& conn);

    std::filesystem::path root_;
    std::uintptr_t listen_;
    std::atomic<bool> running_{false};
    bool wsaStarted_ = false;
    std::thread acceptThread_;
    std::mutex mu_;
    std::vector<std::unique_ptr<Connection>> conns_;
};

}  // namespace wl

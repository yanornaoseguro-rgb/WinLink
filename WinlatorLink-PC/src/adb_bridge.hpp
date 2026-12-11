#pragma once
// WinlatorLink - ponte ADB. Estrutura: src/adb_bridge.hpp
#include <cstdint>
#include <string>
#include <vector>

#include "pe_analyzer.hpp"

namespace wl {

class AdbBridge {
public:
    struct Options {
        std::string adbPath = "adb";
        std::string serial;  // vazio = primeiro dispositivo autorizado
        std::string component = "com.winlator.link/.LinkActivity";
        std::uint16_t videoPort = 27183;
        std::uint16_t controlPort = 27184;
    };

    AdbBridge() = default;
    explicit AdbBridge(Options options) : opt_(std::move(options)) {}
    ~AdbBridge();

    AdbBridge(const AdbBridge&) = delete;
    AdbBridge& operator=(const AdbBridge&) = delete;

    // Verifica se ha um dispositivo em estado "device" e fixa o serial.
    bool deviceConnected(std::string* error = nullptr);

    // adb reverse tcp:27183 tcp:27183 e tcp:27184 tcp:27184 (idempotente).
    bool setupTunnels(std::string* error = nullptr);

    // am start -n <component> --es exe_path <exe> --es profile <3D|APP>
    bool launch(const std::string& exePath, Profile profile, std::string* error = nullptr);

    // Remove os tunneis criados por esta instancia.
    void cleanup();

    const std::string& serial() const { return serial_; }

private:
    struct Result {
        int exitCode = -1;
        std::string output;
    };

    Result runAdb(const std::vector<std::string>& args) const;
    std::vector<std::string> withSerial(std::vector<std::string> args) const;

    Options opt_;
    std::string serial_;
    std::vector<std::uint16_t> tunnels_;
};

}  // namespace wl

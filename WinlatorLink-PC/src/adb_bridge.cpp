#include "adb_bridge.hpp"

#include <array>
#include <cstdio>
#include <sstream>

#ifdef _WIN32
#define WL_POPEN _popen
#define WL_PCLOSE _pclose
#else
#include <sys/wait.h>
#define WL_POPEN popen
#define WL_PCLOSE pclose
#endif

namespace wl {
namespace {

// Escapa um argumento para o shell do host.
std::string hostQuote(const std::string& s) {
#ifdef _WIN32
    std::string r = "\"";
    for (char c : s) {
        if (c == '"') r += "\\\"";
        else r += c;
    }
    r += '"';
    return r;
#else
    std::string r = "'";
    for (char c : s) {
        if (c == '\'') r += "'\\''";
        else r += c;
    }
    r += '\'';
    return r;
#endif
}

// Escapa um argumento para o shell do Android (sh).
std::string deviceQuote(const std::string& s) {
    std::string r = "'";
    for (char c : s) {
        if (c == '\'') r += "'\\''";
        else r += c;
    }
    r += '\'';
    return r;
}

std::string trim(const std::string& s) {
    const char* ws = " \t\r\n";
    const auto b = s.find_first_not_of(ws);
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(ws);
    return s.substr(b, e - b + 1);
}

void setError(std::string* error, const std::string& msg) {
    if (error) *error = msg;
}

}  // namespace

AdbBridge::~AdbBridge() { cleanup(); }

AdbBridge::Result AdbBridge::runAdb(const std::vector<std::string>& args) const {
    std::string cmd = hostQuote(opt_.adbPath);
    for (const auto& a : args) cmd += " " + hostQuote(a);
    cmd += " 2>&1";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";  // cmd.exe /c remove o primeiro par de aspas
#endif

    Result res;
    FILE* pipe = WL_POPEN(cmd.c_str(), "r");
    if (!pipe) {
        res.output = "falha ao executar o adb";
        return res;
    }
    std::array<char, 512> buf{};
    while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe)) res.output += buf.data();

    const int rc = WL_PCLOSE(pipe);
#ifdef _WIN32
    res.exitCode = rc;
#else
    res.exitCode = WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
#endif
    return res;
}

std::vector<std::string> AdbBridge::withSerial(std::vector<std::string> args) const {
    std::vector<std::string> out;
    if (!serial_.empty()) {
        out.push_back("-s");
        out.push_back(serial_);
    }
    out.insert(out.end(), args.begin(), args.end());
    return out;
}

bool AdbBridge::deviceConnected(std::string* error) {
    const Result res = runAdb({"devices"});
    if (res.exitCode != 0) {
        setError(error, "adb indisponivel: " + trim(res.output));
        return false;
    }

    std::istringstream in(res.output);
    std::string line;
    std::string firstReady;
    std::string wantedState;
    bool wantedFound = false;
    std::string otherState;

    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '*' || line.rfind("List of devices", 0) == 0) continue;

        const auto sep = line.find_first_of(" \t");
        if (sep == std::string::npos) continue;
        const std::string serial = line.substr(0, sep);
        const std::string state = trim(line.substr(sep + 1)).substr(0, trim(line.substr(sep + 1)).find_first_of(" \t"));

        if (!opt_.serial.empty()) {
            if (serial == opt_.serial) {
                wantedFound = true;
                wantedState = state;
            }
        } else if (state == "device") {
            if (firstReady.empty()) firstReady = serial;
        } else if (otherState.empty()) {
            otherState = state;
        }
    }

    if (!opt_.serial.empty()) {
        if (!wantedFound) {
            setError(error, "dispositivo " + opt_.serial + " nao encontrado");
            return false;
        }
        if (wantedState != "device") {
            setError(error, "dispositivo " + opt_.serial + " em estado '" + wantedState + "'");
            return false;
        }
        serial_ = opt_.serial;
        return true;
    }

    if (firstReady.empty()) {
        setError(error, otherState.empty()
                            ? "nenhum dispositivo conectado"
                            : "dispositivo em estado '" + otherState +
                                  "' (autorize a depuracao USB no aparelho)");
        return false;
    }
    serial_ = firstReady;
    return true;
}

bool AdbBridge::setupTunnels(std::string* error) {
    if (serial_.empty() && !deviceConnected(error)) return false;

    for (const std::uint16_t port : {opt_.videoPort, opt_.controlPort}) {
        const std::string spec = "tcp:" + std::to_string(port);

        runAdb(withSerial({"reverse", "--remove", spec}));  // garante idempotencia

        const Result res = runAdb(withSerial({"reverse", spec, spec}));
        if (res.exitCode != 0) {
            setError(error, "falha em 'adb reverse " + spec + "': " + trim(res.output));
            cleanup();
            return false;
        }
        tunnels_.push_back(port);
    }
    return true;
}

bool AdbBridge::launch(const std::string& exePath, Profile profile, std::string* error) {
    if (exePath.empty()) {
        setError(error, "caminho do .exe vazio");
        return false;
    }
    if (serial_.empty() && !deviceConnected(error)) return false;

    const std::string deviceCmd = "am start -n " + deviceQuote(opt_.component) +
                                  " --es exe_path " + deviceQuote(exePath) +
                                  " --es profile " + deviceQuote(profileName(profile));

    const Result res = runAdb(withSerial({"shell", deviceCmd}));
    const bool bad = res.exitCode != 0 || res.output.find("Error") != std::string::npos ||
                     res.output.find("Exception") != std::string::npos;
    if (bad) {
        setError(error, "falha em 'am start': " + trim(res.output));
        return false;
    }
    return true;
}

void AdbBridge::cleanup() {
    for (const std::uint16_t port : tunnels_)
        runAdb(withSerial({"reverse", "--remove", "tcp:" + std::to_string(port)}));
    tunnels_.clear();
}

}  // namespace wl

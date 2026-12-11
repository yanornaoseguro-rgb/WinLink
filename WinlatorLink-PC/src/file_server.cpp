#include "file_server.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <unordered_map>

#include "common/protocol.h"

namespace fs = std::filesystem;

namespace wl {
namespace {

using namespace proto;

constexpr std::uintptr_t kInvalidSock = ~std::uintptr_t{0};
constexpr std::uint32_t kMaxRequest = 64u * 1024u;
constexpr std::uint32_t kMaxChunk = 1u << 20;
constexpr std::size_t kMaxHandles = 256;
constexpr std::uint32_t kMaxDirEntries = 128;

constexpr std::int32_t code(FsStatus s) { return static_cast<std::int32_t>(s); }

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                        nullptr);
    return s;
}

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

PacketHeader makeHeader(MsgType type, std::uint32_t seq, std::uint32_t payloadSize) {
    PacketHeader h{};
    h.magic = kMagic;
    h.type = static_cast<std::uint8_t>(type);
    h.version = kVersion;
    h.flags = 0;
    h.payload_size = payloadSize;
    h.sequence = seq;
    h.timestamp_us = nowUs();
    return h;
}

template <class T>
bool reply(SOCKET s, const PacketHeader& req, const T& body, const void* extra = nullptr,
           std::size_t extraSize = 0) {
    std::vector<std::uint8_t> out(sizeof(PacketHeader) + sizeof(T) + extraSize);
    const PacketHeader hd = makeHeader(static_cast<MsgType>(req.type), req.sequence,
                                       static_cast<std::uint32_t>(sizeof(T) + extraSize));
    std::memcpy(out.data(), &hd, sizeof hd);
    std::memcpy(out.data() + sizeof hd, &body, sizeof(T));
    if (extraSize) std::memcpy(out.data() + sizeof hd + sizeof(T), extra, extraSize);
    return sendAll(s, out.data(), out.size());
}

std::uint64_t fileTimeToUnix(const FILETIME& ft) {
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    constexpr std::uint64_t kEpochDiff = 116444736000000000ULL;
    if (u.QuadPart < kEpochDiff) return 0;
    return (u.QuadPart - kEpochDiff) / 10000000ULL;
}

std::uint32_t toProtoAttrs(DWORD a) {
    std::uint32_t r = 0;
    if (a & FILE_ATTRIBUTE_DIRECTORY) r |= kAttrDirectory;
    if (a & FILE_ATTRIBUTE_READONLY) r |= kAttrReadOnly;
    if (a & FILE_ATTRIBUTE_HIDDEN) r |= kAttrHidden;
    return r;
}

bool statPath(const fs::path& p, std::uint64_t& size, std::uint64_t& mtime, std::uint32_t& attrs) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return false;
    size = (static_cast<std::uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
    mtime = fileTimeToUnix(d.ftLastWriteTime);
    attrs = toProtoAttrs(d.dwFileAttributes);
    if (attrs & kAttrDirectory) size = 0;
    return true;
}

// Resolve um caminho remoto para um caminho local garantidamente dentro de root.
bool resolvePath(const fs::path& root, const char* raw, fs::path& out) {
    std::string s(raw);
    std::replace(s.begin(), s.end(), '\\', '/');

    const fs::path asGiven = utf8ToPath(s);
    fs::path candidate;
    if (asGiven.has_root_name()) {  // ex.: C:/pasta/jogo.exe
        candidate = asGiven;
    } else {
        while (!s.empty() && s.front() == '/') s.erase(s.begin());
        candidate = root / utf8ToPath(s);
    }

    std::error_code ec;
    const fs::path canon = fs::weakly_canonical(candidate, ec);
    if (ec) return false;

    const fs::path rel = canon.lexically_relative(root);
    if (rel.empty() || *rel.begin() == fs::path("..")) return false;

    out = canon;
    return true;
}

FsStatus listDir(const fs::path& dir, std::uint32_t start, std::uint32_t maxEntries,
                 std::vector<FsDirEntry>& out, std::uint32_t& next) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir / fs::path(L"*")).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return GetLastError() == ERROR_ACCESS_DENIED ? FsStatus::AccessDenied : FsStatus::NotFound;
    }

    std::uint32_t idx = 0;
    next = start;
    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;

        const std::uint32_t cur = idx++;
        if (cur < start) continue;
        if (out.size() >= maxEntries) break;
        next = cur + 1;

        const std::string utf8 = wideToUtf8(name);
        if (utf8.empty() || utf8.size() >= kMaxName) continue;

        FsDirEntry e;
        std::memset(&e, 0, sizeof e);
        e.size = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                     ? 0
                     : ((static_cast<std::uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow);
        e.mtime_unix = fileTimeToUnix(fd.ftLastWriteTime);
        e.attributes = toProtoAttrs(fd.dwFileAttributes);
        std::memcpy(e.name, utf8.data(), utf8.size());
        out.push_back(e);
    } while (FindNextFileW(h, &fd));

    FindClose(h);
    return FsStatus::Ok;
}

struct OpenFile {
    std::ifstream in;
    std::uint64_t size = 0;
};

struct Session {
    std::unordered_map<std::uint32_t, OpenFile> files;
    std::uint32_t nextHandle = 1;
};

// Retorna false para encerrar a conexao.
bool handleRequest(SOCKET s, const fs::path& root, const PacketHeader& h,
                   const std::vector<std::uint8_t>& payload, Session& sess) {
    switch (static_cast<MsgType>(h.type)) {
        case MsgType::FsOpen: {
            FsOpenRequest rq;
            if (payload.size() < sizeof rq) return false;
            std::memcpy(&rq, payload.data(), sizeof rq);
            rq.path[kMaxPath - 1] = '\0';

            FsOpenResponse rs{};
            rs.request_id = rq.request_id;

            fs::path p;
            std::uint64_t size = 0, mtime = 0;
            std::uint32_t attrs = 0;
            if (!resolvePath(root, rq.path, p)) {
                rs.status = code(FsStatus::AccessDenied);
            } else if (!statPath(p, size, mtime, attrs)) {
                rs.status = code(FsStatus::NotFound);
            } else if ((attrs & kAttrDirectory) || sess.files.size() >= kMaxHandles) {
                rs.status = code(FsStatus::InvalidArgument);
            } else {
                OpenFile of;
                of.in.open(p, std::ios::binary);
                if (!of.in) {
                    rs.status = code(FsStatus::AccessDenied);
                } else {
                    of.size = size;
                    const std::uint32_t handle = sess.nextHandle++;
                    sess.files.emplace(handle, std::move(of));
                    rs.handle = handle;
                    rs.size = size;
                    rs.status = code(FsStatus::Ok);
                }
            }
            return reply(s, h, rs);
        }

        case MsgType::FsReadChunk: {
            FsReadChunkRequest rq;
            if (payload.size() < sizeof rq) return false;
            std::memcpy(&rq, payload.data(), sizeof rq);

            constexpr std::size_t prefix = sizeof(PacketHeader) + sizeof(FsReadChunkResponse);
            std::vector<std::uint8_t> out(prefix);
            FsReadChunkResponse rs{};
            rs.request_id = rq.request_id;
            std::uint32_t got = 0;

            const std::uint32_t len = std::min<std::uint32_t>(rq.length, kMaxChunk);
            const auto it = sess.files.find(rq.handle);
            if (it == sess.files.end()) {
                rs.status = code(FsStatus::InvalidHandle);
            } else if (len == 0) {
                rs.status = code(FsStatus::InvalidArgument);
            } else if (rq.offset >= it->second.size) {
                rs.status = code(FsStatus::EndOfFile);
            } else {
                out.resize(prefix + len);
                std::ifstream& in = it->second.in;
                in.clear();
                in.seekg(static_cast<std::streamoff>(rq.offset));
                in.read(reinterpret_cast<char*>(out.data() + prefix),
                        static_cast<std::streamsize>(len));
                got = static_cast<std::uint32_t>(in.gcount());
                if (in.bad()) rs.status = code(FsStatus::IoError);
                else rs.status = code(got > 0 ? FsStatus::Ok : FsStatus::EndOfFile);
            }
            rs.bytes_read = got;

            const PacketHeader hd = makeHeader(MsgType::FsReadChunk, h.sequence,
                                               static_cast<std::uint32_t>(sizeof rs + got));
            std::memcpy(out.data(), &hd, sizeof hd);
            std::memcpy(out.data() + sizeof hd, &rs, sizeof rs);
            return sendAll(s, out.data(), prefix + got);
        }

        case MsgType::FsStat: {
            FsStatRequest rq;
            if (payload.size() < sizeof rq) return false;
            std::memcpy(&rq, payload.data(), sizeof rq);
            rq.path[kMaxPath - 1] = '\0';

            FsStatResponse rs{};
            rs.request_id = rq.request_id;

            fs::path p;
            if (!resolvePath(root, rq.path, p)) {
                rs.status = code(FsStatus::AccessDenied);
            } else if (!statPath(p, rs.size, rs.mtime_unix, rs.attributes)) {
                rs.status = code(FsStatus::NotFound);
            } else {
                rs.status = code(FsStatus::Ok);
            }
            return reply(s, h, rs);
        }

        case MsgType::FsReadDir: {
            FsReadDirRequest rq;
            if (payload.size() < sizeof rq) return false;
            std::memcpy(&rq, payload.data(), sizeof rq);
            rq.path[kMaxPath - 1] = '\0';

            FsReadDirResponse rs{};
            rs.request_id = rq.request_id;
            rs.next_index = rq.start_index;
            std::vector<FsDirEntry> entries;

            fs::path p;
            std::uint64_t size = 0, mtime = 0;
            std::uint32_t attrs = 0;
            if (!resolvePath(root, rq.path, p)) {
                rs.status = code(FsStatus::AccessDenied);
            } else if (!statPath(p, size, mtime, attrs)) {
                rs.status = code(FsStatus::NotFound);
            } else if (!(attrs & kAttrDirectory)) {
                rs.status = code(FsStatus::InvalidArgument);
            } else {
                const std::uint32_t maxEntries =
                    std::clamp<std::uint32_t>(rq.max_entries, 1u, kMaxDirEntries);
                std::uint32_t next = rq.start_index;
                FsStatus st = listDir(p, rq.start_index, maxEntries, entries, next);
                if (st == FsStatus::Ok && entries.empty()) st = FsStatus::EndOfDir;
                rs.status = code(st);
                rs.next_index = next;
            }
            rs.count = static_cast<std::uint32_t>(entries.size());
            return reply(s, h, rs, entries.data(), entries.size() * sizeof(FsDirEntry));
        }

        case MsgType::FsClose: {
            FsCloseRequest rq;
            if (payload.size() < sizeof rq) return false;
            std::memcpy(&rq, payload.data(), sizeof rq);

            FsCloseResponse rs{};
            rs.request_id = rq.request_id;
            rs.status = code(sess.files.erase(rq.handle) ? FsStatus::Ok : FsStatus::InvalidHandle);
            return reply(s, h, rs);
        }

        default:
            return true;  // tipos desconhecidos sao ignorados
    }
}

}  // namespace

std::filesystem::path utf8ToPath(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                      nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), w.data(), n);
    return fs::path(w);
}

std::string pathToUtf8(const std::filesystem::path& path) { return wideToUtf8(path.wstring()); }

struct FileServer::Connection {
    SOCKET sock = INVALID_SOCKET;
    std::thread th;
    std::atomic<bool> done{false};
};

FileServer::FileServer() : listen_(kInvalidSock) {}

FileServer::~FileServer() { stop(); }

bool FileServer::start(const std::filesystem::path& rootDir, std::uint16_t port,
                       std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return false;
    };

    if (running_) return fail("servidor ja esta em execucao");

    std::error_code ec;
    const fs::path canon = fs::weakly_canonical(rootDir, ec);
    if (ec || !fs::is_directory(canon, ec)) return fail("pasta raiz invalida: " + pathToUtf8(rootDir));
    root_ = canon;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return fail("WSAStartup falhou");
    wsaStarted_ = true;

    SOCKET ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        stop();
        return fail("socket() falhou");
    }

    const BOOL exclusive = TRUE;  // impede que outro processo divida a porta
    setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
               sizeof exclusive);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // o tunel adb chega via loopback

    if (::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == SOCKET_ERROR ||
        ::listen(ls, SOMAXCONN) == SOCKET_ERROR) {
        const int err = WSAGetLastError();
        closesocket(ls);
        stop();
        return fail("bind/listen na porta " + std::to_string(port) + " falhou (erro " +
                    std::to_string(err) + ")");
    }

    listen_ = static_cast<std::uintptr_t>(ls);
    running_ = true;
    acceptThread_ = std::thread(&FileServer::acceptLoop, this);
    return true;
}

void FileServer::stop() {
    if (running_.exchange(false)) {
        const SOCKET ls = static_cast<SOCKET>(listen_);
        listen_ = kInvalidSock;
        closesocket(ls);  // desbloqueia accept()
        if (acceptThread_.joinable()) acceptThread_.join();

        std::vector<std::unique_ptr<Connection>> local;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& c : conns_)
                if (c->sock != INVALID_SOCKET) shutdown(c->sock, SD_BOTH);
            local.swap(conns_);
        }
        for (auto& c : local)
            if (c->th.joinable()) c->th.join();
    }
    if (wsaStarted_) {
        WSACleanup();
        wsaStarted_ = false;
    }
}

void FileServer::acceptLoop() {
    const SOCKET ls = static_cast<SOCKET>(listen_);
    while (running_) {
        const SOCKET c = ::accept(ls, nullptr, nullptr);
        if (c == INVALID_SOCKET) {
            if (!running_) break;
            Sleep(10);
            continue;
        }

        const BOOL nodelay = TRUE;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay),
                   sizeof nodelay);

        auto conn = std::make_unique<Connection>();
        conn->sock = c;
        Connection* raw = conn.get();

        std::lock_guard<std::mutex> lk(mu_);
        std::erase_if(conns_, [](auto& cn) {
            if (!cn->done) return false;
            if (cn->th.joinable()) cn->th.join();
            return true;
        });
        if (!running_) {
            closesocket(c);
            break;
        }
        conns_.push_back(std::move(conn));
        raw->th = std::thread([this, raw] { serve(*raw); });
    }
}

void FileServer::serve(Connection& conn) {
    const SOCKET s = conn.sock;
    Session sess;
    std::vector<std::uint8_t> payload;

    for (;;) {
        PacketHeader h;
        if (!recvAll(s, &h, sizeof h)) break;
        if (h.magic != kMagic || h.version != kVersion || h.payload_size > kMaxRequest) break;

        payload.resize(h.payload_size);
        if (h.payload_size && !recvAll(s, payload.data(), h.payload_size)) break;
        if (!handleRequest(s, root_, h, payload, sess)) break;
    }

    std::lock_guard<std::mutex> lk(mu_);
    closesocket(conn.sock);
    conn.sock = INVALID_SOCKET;
    conn.done = true;
}

}  // namespace wl

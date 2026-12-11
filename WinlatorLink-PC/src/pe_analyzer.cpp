#include "pe_analyzer.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>

namespace wl {
namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

struct Section {
    u32 va;
    u32 vsize;
    u32 raw;
    u32 rawSize;
};

class Reader {
public:
    explicit Reader(const std::filesystem::path& p) : f_(p, std::ios::binary) {
        if (f_) {
            f_.seekg(0, std::ios::end);
            const auto end = f_.tellg();
            size_ = end < 0 ? 0 : static_cast<u64>(end);
        }
    }

    bool ok() const { return f_.is_open() && size_ > 0; }
    u64 size() const { return size_; }

    bool read(u64 off, void* dst, std::size_t n) {
        if (off > size_ || n > size_ - off) return false;
        f_.clear();
        f_.seekg(static_cast<std::streamoff>(off));
        f_.read(static_cast<char*>(dst), static_cast<std::streamsize>(n));
        return static_cast<std::size_t>(f_.gcount()) == n;
    }

    bool u16At(u64 off, u16& v) {
        u8 b[2];
        if (!read(off, b, 2)) return false;
        v = static_cast<u16>(b[0] | (b[1] << 8));
        return true;
    }

    bool u32At(u64 off, u32& v) {
        u8 b[4];
        if (!read(off, b, 4)) return false;
        v = static_cast<u32>(b[0]) | (static_cast<u32>(b[1]) << 8) |
            (static_cast<u32>(b[2]) << 16) | (static_cast<u32>(b[3]) << 24);
        return true;
    }

    bool u64At(u64 off, u64& v) {
        u32 lo = 0, hi = 0;
        if (!u32At(off, lo) || !u32At(off + 4, hi)) return false;
        v = static_cast<u64>(lo) | (static_cast<u64>(hi) << 32);
        return true;
    }

    bool cstringAt(u64 off, std::string& out) {
        if (off >= size_) return false;
        std::array<char, 256> buf{};
        const std::size_t n = static_cast<std::size_t>(std::min<u64>(buf.size(), size_ - off));
        if (!read(off, buf.data(), n)) return false;
        std::size_t len = 0;
        while (len < n && buf[len] != '\0') ++len;
        if (len == n) return false;  // sem terminador dentro do limite
        out.assign(buf.data(), len);
        return true;
    }

private:
    std::ifstream f_;
    u64 size_ = 0;
};

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool rvaToOffset(const std::vector<Section>& secs, u32 sizeOfHeaders, u32 rva, u64& off) {
    if (rva < sizeOfHeaders) {
        off = rva;
        return true;
    }
    for (const auto& s : secs) {
        const u64 span = std::max<u64>(s.vsize, s.rawSize);
        if (rva >= s.va && rva < static_cast<u64>(s.va) + span) {
            off = static_cast<u64>(s.raw) + (rva - s.va);
            return true;
        }
    }
    return false;
}

void addImport(PeInfo& info, const std::string& raw) {
    const std::string name = toLower(raw);
    if (std::find(info.imports.begin(), info.imports.end(), name) == info.imports.end())
        info.imports.push_back(name);
}

// Percorre uma tabela de descritores (import: 20 bytes, delay-load: 32 bytes).
void walkDescriptors(Reader& r, const std::vector<Section>& secs, u32 sizeOfHeaders, u32 dirRva,
                     u32 entrySize, u32 nameFieldOffset, bool delayLoad, u64 imageBase,
                     PeInfo& info) {
    u64 base = 0;
    if (dirRva == 0 || !rvaToOffset(secs, sizeOfHeaders, dirRva, base)) return;

    constexpr u32 kMaxEntries = 2048;
    for (u32 i = 0; i < kMaxEntries; ++i) {
        std::array<u8, 32> entry{};
        const u64 at = base + static_cast<u64>(i) * entrySize;
        if (!r.read(at, entry.data(), entrySize)) return;

        const bool allZero = std::all_of(entry.begin(), entry.begin() + entrySize,
                                         [](u8 b) { return b == 0; });
        if (allZero) return;

        u32 nameRva = 0;
        r.u32At(at + nameFieldOffset, nameRva);

        if (delayLoad) {
            u32 attrs = 0;
            r.u32At(at, attrs);
            if ((attrs & 1u) == 0 && nameRva >= imageBase)  // campos antigos usam VA
                nameRva = static_cast<u32>(nameRva - imageBase);
        }
        if (nameRva == 0) continue;

        u64 nameOff = 0;
        std::string name;
        if (rvaToOffset(secs, sizeOfHeaders, nameRva, nameOff) && r.cstringAt(nameOff, name) &&
            !name.empty())
            addImport(info, name);
    }
}

void classify(PeInfo& info) {
    for (const auto& dll : info.imports) {
        if (dll == "d3d9.dll") info.d3d9 = true;
        else if (dll == "d3d10.dll") info.d3d10 = true;
        else if (dll == "d3d11.dll") info.d3d11 = true;
        else if (dll == "d3d12.dll") info.d3d12 = true;
        else if (dll == "vulkan-1.dll") info.vulkan = true;
        else if (dll == "opengl32.dll") info.opengl = true;
    }
    info.profile = info.uses3D() ? Profile::Graphics3D : Profile::App;
}

PeInfo fail(PeInfo info, const std::string& msg) {
    info.valid = false;
    info.error = msg;
    return info;
}

}  // namespace

PeInfo analyzePe(const std::filesystem::path& exePath) {
    PeInfo info;

    Reader r(exePath);
    if (!r.ok()) return fail(info, "nao foi possivel abrir o arquivo: " + exePath.string());

    u16 mz = 0;
    if (!r.u16At(0, mz) || mz != 0x5A4D) return fail(info, "assinatura MZ invalida");

    u32 peOff = 0;
    if (!r.u32At(0x3C, peOff)) return fail(info, "e_lfanew ilegivel");

    u32 sig = 0;
    if (!r.u32At(peOff, sig) || sig != 0x00004550u) return fail(info, "assinatura PE invalida");

    u16 numSections = 0, optSize = 0;
    if (!r.u16At(peOff + 4, info.machine) || !r.u16At(peOff + 6, numSections) ||
        !r.u16At(peOff + 20, optSize))
        return fail(info, "cabecalho COFF truncado");
    if (numSections == 0 || numSections > 96) return fail(info, "numero de secoes invalido");

    const u64 opt = static_cast<u64>(peOff) + 24;
    u16 magic = 0;
    if (!r.u16At(opt, magic)) return fail(info, "cabecalho opcional truncado");

    u64 imageBase = 0;
    u64 dirBase = 0;
    u64 numDirsOff = 0;
    if (magic == 0x10B) {
        info.is64 = false;
        u32 ib = 0;
        if (!r.u32At(opt + 28, ib)) return fail(info, "ImageBase ilegivel");
        imageBase = ib;
        dirBase = opt + 96;
        numDirsOff = opt + 92;
    } else if (magic == 0x20B) {
        info.is64 = true;
        if (!r.u64At(opt + 24, imageBase)) return fail(info, "ImageBase ilegivel");
        dirBase = opt + 112;
        numDirsOff = opt + 108;
    } else {
        return fail(info, "magic do cabecalho opcional desconhecido");
    }

    u32 sizeOfHeaders = 0, numDirs = 0;
    if (!r.u32At(opt + 60, sizeOfHeaders) || !r.u16At(opt + 68, info.subsystem) ||
        !r.u32At(numDirsOff, numDirs))
        return fail(info, "campos do cabecalho opcional ilegiveis");

    std::vector<Section> secs;
    const u64 secTable = opt + optSize;
    for (u16 i = 0; i < numSections; ++i) {
        const u64 at = secTable + static_cast<u64>(i) * 40;
        Section s{};
        if (!r.u32At(at + 8, s.vsize) || !r.u32At(at + 12, s.va) ||
            !r.u32At(at + 16, s.rawSize) || !r.u32At(at + 20, s.raw))
            return fail(info, "tabela de secoes truncada");
        secs.push_back(s);
    }

    // Diretorio 1: Import Table
    if (numDirs > 1) {
        u32 rva = 0;
        if (r.u32At(dirBase + 1 * 8, rva))
            walkDescriptors(r, secs, sizeOfHeaders, rva, 20, 12, false, imageBase, info);
    }
    // Diretorio 13: Delay Import Table
    if (numDirs > 13) {
        u32 rva = 0;
        if (r.u32At(dirBase + 13 * 8, rva))
            walkDescriptors(r, secs, sizeOfHeaders, rva, 32, 4, true, imageBase, info);
    }

    info.valid = true;
    classify(info);
    return info;
}

const char* profileName(Profile profile) {
    return profile == Profile::Graphics3D ? "3D" : "APP";
}

}  // namespace wl

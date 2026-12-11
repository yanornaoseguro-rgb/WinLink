#pragma once
// WinlatorLink - analisador de cabecalho PE. Estrutura: src/pe_analyzer.hpp
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace wl {

enum class Profile { App, Graphics3D };

struct PeInfo {
    bool valid = false;
    bool is64 = false;
    std::uint16_t machine = 0;
    std::uint16_t subsystem = 0;
    std::vector<std::string> imports;  // DLLs importadas (minusculas, sem duplicatas)

    bool d3d9 = false;
    bool d3d10 = false;
    bool d3d11 = false;
    bool d3d12 = false;
    bool vulkan = false;
    bool opengl = false;

    Profile profile = Profile::App;
    std::string error;

    bool uses3D() const { return d3d9 || d3d10 || d3d11 || d3d12 || vulkan || opengl; }
};

// Le o .exe e detecta importacoes (normais e delay-load) de APIs 3D.
PeInfo analyzePe(const std::filesystem::path& exePath);

// "3D" ou "APP".
const char* profileName(Profile profile);

}  // namespace wl

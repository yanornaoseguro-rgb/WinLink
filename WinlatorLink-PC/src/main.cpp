// WinlatorLink - cliente PC (Windows). Estrutura: src/main.cpp
#include <windows.h>
#include <commdlg.h>
#include <xinput.h>

#include <SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "adb_bridge.hpp"
#include "common/protocol.h"
#include "file_server.hpp"
#include "pe_analyzer.hpp"
#include "stream_client.hpp"

namespace fs = std::filesystem;
namespace proto = wl::proto;

namespace {

// ------------------------------------------------------------ argumentos

struct Args {
    std::string exe;
    int width = 1280;
    int height = 720;
    int fps = 60;
    int bitrate = 15000;  // kbps
    proto::VideoCodec codec = proto::VideoCodec::H264;
    int profile = -1;  // -1 auto (analise PE), 0 app, 1 3d
};

void printUsage() {
    std::fprintf(stderr,
                 "Uso: winlatorlink [arquivo.exe] [opcoes]\n"
                 "  --width N        largura do stream (padrao 1280)\n"
                 "  --height N       altura do stream (padrao 720)\n"
                 "  --fps N          quadros por segundo (padrao 60)\n"
                 "  --bitrate N      kbps (padrao 15000)\n"
                 "  --codec h264|hevc\n"
                 "  --profile auto|3d|app\n"
                 "Sem arquivo.exe, abre o seletor de arquivos.\n");
}

bool parseArgs(int argc, char** argv, Args& a) {
    for (int i = 1; i < argc; ++i) {
        const std::string k = argv[i];
        auto next = [&](std::string& v) {
            if (i + 1 >= argc) return false;
            v = argv[++i];
            return true;
        };
        std::string v;
        if (k == "--help" || k == "-h") {
            return false;
        } else if (k == "--width") {
            if (!next(v)) return false;
            a.width = std::atoi(v.c_str());
        } else if (k == "--height") {
            if (!next(v)) return false;
            a.height = std::atoi(v.c_str());
        } else if (k == "--fps") {
            if (!next(v)) return false;
            a.fps = std::atoi(v.c_str());
        } else if (k == "--bitrate") {
            if (!next(v)) return false;
            a.bitrate = std::atoi(v.c_str());
        } else if (k == "--codec") {
            if (!next(v)) return false;
            if (v == "h264") a.codec = proto::VideoCodec::H264;
            else if (v == "hevc" || v == "h265") a.codec = proto::VideoCodec::H265;
            else return false;
        } else if (k == "--profile") {
            if (!next(v)) return false;
            if (v == "auto") a.profile = -1;
            else if (v == "3d") a.profile = 1;
            else if (v == "app") a.profile = 0;
            else return false;
        } else if (!k.empty() && k[0] == '-') {
            std::fprintf(stderr, "Opcao desconhecida: %s\n", k.c_str());
            return false;
        } else {
            a.exe = k;
        }
    }
    return a.width >= 16 && a.width <= 8192 && a.height >= 16 && a.height <= 8192 &&
           a.fps >= 1 && a.fps <= 240 && a.bitrate >= 100 && a.bitrate <= 200000;
}

std::string pickExeFile() {
    std::vector<wchar_t> buf(32768, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.lpstrFilter = L"Executaveis (*.exe)\0*.exe\0Todos os arquivos (*.*)\0*.*\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrTitle = L"WinlatorLink - escolha o .exe";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (!GetOpenFileNameW(&ofn)) return {};
    return wl::pathToUtf8(fs::path(buf.data()));
}

// -------------------------------------------------------------- teclado

// SDL scancode (HID) -> scancode Set 1 do Windows (0xE0xx = estendido).
std::uint16_t sdlToSet1(SDL_Scancode sc) {
    static constexpr std::uint8_t kLetters[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22,
                                                  0x23, 0x17, 0x24, 0x25, 0x26, 0x32, 0x31,
                                                  0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16,
                                                  0x2F, 0x11, 0x2D, 0x15, 0x2C};
    static constexpr std::uint8_t kFKeys[12] = {0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40,
                                                0x41, 0x42, 0x43, 0x44, 0x57, 0x58};
    static constexpr std::uint8_t kKeypad[9] = {0x4F, 0x50, 0x51, 0x4B, 0x4C,
                                                0x4D, 0x47, 0x48, 0x49};
    const int s = static_cast<int>(sc);
    if (s >= 4 && s <= 29) return kLetters[s - 4];
    if (s >= 30 && s <= 38) return static_cast<std::uint16_t>(0x02 + (s - 30));
    if (s == 39) return 0x0B;
    if (s >= 58 && s <= 69) return kFKeys[s - 58];
    if (s >= 89 && s <= 97) return kKeypad[s - 89];
    if (s >= 104 && s <= 114) return static_cast<std::uint16_t>(0x64 + (s - 104));  // F13-F23
    if (s == 115) return 0x76;                                                       // F24

    switch (sc) {
        case SDL_SCANCODE_RETURN: return 0x1C;
        case SDL_SCANCODE_ESCAPE: return 0x01;
        case SDL_SCANCODE_BACKSPACE: return 0x0E;
        case SDL_SCANCODE_TAB: return 0x0F;
        case SDL_SCANCODE_SPACE: return 0x39;
        case SDL_SCANCODE_MINUS: return 0x0C;
        case SDL_SCANCODE_EQUALS: return 0x0D;
        case SDL_SCANCODE_LEFTBRACKET: return 0x1A;
        case SDL_SCANCODE_RIGHTBRACKET: return 0x1B;
        case SDL_SCANCODE_BACKSLASH: return 0x2B;
        case SDL_SCANCODE_NONUSHASH: return 0x2B;
        case SDL_SCANCODE_SEMICOLON: return 0x27;
        case SDL_SCANCODE_APOSTROPHE: return 0x28;
        case SDL_SCANCODE_GRAVE: return 0x29;
        case SDL_SCANCODE_COMMA: return 0x33;
        case SDL_SCANCODE_PERIOD: return 0x34;
        case SDL_SCANCODE_SLASH: return 0x35;
        case SDL_SCANCODE_CAPSLOCK: return 0x3A;
        case SDL_SCANCODE_PRINTSCREEN: return 0xE037;
        case SDL_SCANCODE_SCROLLLOCK: return 0x46;
        case SDL_SCANCODE_INSERT: return 0xE052;
        case SDL_SCANCODE_HOME: return 0xE047;
        case SDL_SCANCODE_PAGEUP: return 0xE049;
        case SDL_SCANCODE_DELETE: return 0xE053;
        case SDL_SCANCODE_END: return 0xE04F;
        case SDL_SCANCODE_PAGEDOWN: return 0xE051;
        case SDL_SCANCODE_RIGHT: return 0xE04D;
        case SDL_SCANCODE_LEFT: return 0xE04B;
        case SDL_SCANCODE_DOWN: return 0xE050;
        case SDL_SCANCODE_UP: return 0xE048;
        case SDL_SCANCODE_NUMLOCKCLEAR: return 0x45;
        case SDL_SCANCODE_KP_DIVIDE: return 0xE035;
        case SDL_SCANCODE_KP_MULTIPLY: return 0x37;
        case SDL_SCANCODE_KP_MINUS: return 0x4A;
        case SDL_SCANCODE_KP_PLUS: return 0x4E;
        case SDL_SCANCODE_KP_ENTER: return 0xE01C;
        case SDL_SCANCODE_KP_0: return 0x52;
        case SDL_SCANCODE_KP_PERIOD: return 0x53;
        case SDL_SCANCODE_NONUSBACKSLASH: return 0x56;
        case SDL_SCANCODE_APPLICATION: return 0xE05D;
        case SDL_SCANCODE_LCTRL: return 0x1D;
        case SDL_SCANCODE_LSHIFT: return 0x2A;
        case SDL_SCANCODE_LALT: return 0x38;
        case SDL_SCANCODE_LGUI: return 0xE05B;
        case SDL_SCANCODE_RCTRL: return 0xE01D;
        case SDL_SCANCODE_RSHIFT: return 0x36;
        case SDL_SCANCODE_RALT: return 0xE038;
        case SDL_SCANCODE_RGUI: return 0xE05C;
        default: return 0;
    }
}

std::uint8_t sdlModifiers() {
    const Uint16 m = static_cast<Uint16>(SDL_GetModState());
    std::uint8_t r = 0;
    if (m & KMOD_SHIFT) r |= 0x01;
    if (m & KMOD_CTRL) r |= 0x02;
    if (m & KMOD_ALT) r |= 0x04;
    if (m & KMOD_GUI) r |= 0x08;
    return r;
}

// SDL: 1 esq, 2 meio, 3 dir, 4 X1, 5 X2 -> protocolo: 0 esq, 1 dir, 2 meio, 3 X1, 4 X2.
int mapButton(Uint8 b) {
    switch (b) {
        case SDL_BUTTON_LEFT: return 0;
        case SDL_BUTTON_RIGHT: return 1;
        case SDL_BUTTON_MIDDLE: return 2;
        case SDL_BUTTON_X1: return 3;
        case SDL_BUTTON_X2: return 4;
        default: return -1;
    }
}

std::int16_t clamp16(int v) {
    return static_cast<std::int16_t>(std::clamp(v, -32768, 32767));
}

// --------------------------------------------------------------- XInput

void gamepadLoop(wl::StreamClient& client, const std::atomic<bool>& stop,
                 const std::atomic<bool>& focused) {
    struct Slot {
        bool connected = false;
        DWORD packet = 0;
        ULONGLONG nextProbe = 0;
    };
    Slot slots[XUSER_MAX_COUNT];
    bool wasFocused = true;

    auto sendNeutral = [&](DWORD i) {
        proto::GamepadEventPayload p{};
        p.pad_id = static_cast<std::uint8_t>(i);
        client.sendGamepad(p);
    };

    while (!stop) {
        if (!focused) {
            if (wasFocused) {
                for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i)
                    if (slots[i].connected) sendNeutral(i);
                wasFocused = false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        if (!wasFocused) {
            for (auto& s : slots) s.packet = 0xFFFFFFFFu;  // forca reenvio do estado atual
            wasFocused = true;
        }

        const ULONGLONG now = GetTickCount64();
        for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
            Slot& s = slots[i];
            if (!s.connected && now < s.nextProbe) continue;

            XINPUT_STATE st{};
            if (XInputGetState(i, &st) == ERROR_SUCCESS) {
                if (!s.connected || st.dwPacketNumber != s.packet) {
                    proto::GamepadEventPayload p{};
                    p.pad_id = static_cast<std::uint8_t>(i);
                    p.buttons = st.Gamepad.wButtons;
                    p.left_trigger = st.Gamepad.bLeftTrigger;
                    p.right_trigger = st.Gamepad.bRightTrigger;
                    p.left_x = st.Gamepad.sThumbLX;
                    p.left_y = st.Gamepad.sThumbLY;
                    p.right_x = st.Gamepad.sThumbRX;
                    p.right_y = st.Gamepad.sThumbRY;
                    client.sendGamepad(p);
                    s.connected = true;
                    s.packet = st.dwPacketNumber;
                }
            } else {
                if (s.connected) {
                    sendNeutral(i);
                    s.connected = false;
                }
                s.nextProbe = now + 1000;  // sondar slots vazios e lento: 1x por segundo
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}

BOOL WINAPI onConsoleEvent(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        SDL_Event ev{};
        ev.type = SDL_QUIT;
        SDL_PushEvent(&ev);
        if (type == CTRL_CLOSE_EVENT) Sleep(3000);  // tempo para limpar tuneis adb
        return TRUE;
    }
    return FALSE;
}

}  // namespace

int main(int argc, char** argv) {
    Args args;
    if (!parseArgs(argc, argv, args)) {
        printUsage();
        return 1;
    }

    if (args.exe.empty()) args.exe = pickExeFile();
    if (args.exe.empty()) {
        std::fprintf(stderr, "Nenhum .exe selecionado.\n");
        return 1;
    }

    std::error_code ec;
    const fs::path exe = fs::absolute(wl::utf8ToPath(args.exe), ec);
    if (ec || !fs::is_regular_file(exe, ec)) {
        std::fprintf(stderr, "Arquivo nao encontrado: %s\n", args.exe.c_str());
        return 1;
    }
    const std::string exeUtf8 = wl::pathToUtf8(exe);
    const std::string exeName = wl::pathToUtf8(exe.filename());

    // --- perfil (3D / APP)
    const wl::PeInfo pe = wl::analyzePe(exe);
    wl::Profile profile = pe.valid ? pe.profile : wl::Profile::App;
    if (!pe.valid) std::fprintf(stderr, "Aviso: PE invalido (%s); usando perfil APP.\n", pe.error.c_str());
    if (args.profile == 1) profile = wl::Profile::Graphics3D;
    if (args.profile == 0) profile = wl::Profile::App;
    const bool relativeMouse = profile == wl::Profile::Graphics3D;

    std::printf("Executavel: %s (%s)\nPerfil: %s\n", exeUtf8.c_str(),
                pe.valid ? (pe.is64 ? "x64" : "x86") : "?", wl::profileName(profile));

    // --- adb + tuneis
    std::string err;
    wl::AdbBridge adb;
    if (!adb.deviceConnected(&err)) {
        std::fprintf(stderr, "ADB: %s\n", err.c_str());
        return 2;
    }
    if (!adb.setupTunnels(&err)) {
        std::fprintf(stderr, "ADB: %s\n", err.c_str());
        return 2;
    }

    // --- servidor de arquivos (pasta do .exe)
    wl::FileServer files;
    if (!files.start(exe.parent_path(), proto::kControlPort, &err)) {
        std::fprintf(stderr, "Servidor de arquivos: %s\n", err.c_str());
        return 3;
    }

    // --- SDL
    SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_MODE_WARP, "0");  // modo relativo via Raw Input (WM_INPUT)
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "direct3d11");
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS) != 0) {
        std::fprintf(stderr, "SDL_Init falhou: %s\n", SDL_GetError());
        return 4;
    }

    SDL_Window* window =
        SDL_CreateWindow("WinlatorLink", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                         args.width, args.height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    SDL_Renderer* renderer =
        window ? SDL_CreateRenderer(window, -1,
                                    SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC)
               : nullptr;
    if (!window || !renderer) {
        std::fprintf(stderr, "Falha ao criar janela/renderer: %s\n", SDL_GetError());
        if (renderer) SDL_DestroyRenderer(renderer);
        if (window) SDL_DestroyWindow(window);
        SDL_Quit();
        return 4;
    }
    SDL_RenderSetLogicalSize(renderer, args.width, args.height);
    SetConsoleCtrlHandler(onConsoleEvent, TRUE);

    // --- cliente de stream
    wl::StreamClient::Options opt;
    opt.width = static_cast<std::uint16_t>(args.width);
    opt.height = static_cast<std::uint16_t>(args.height);
    opt.fps = static_cast<std::uint8_t>(args.fps);
    opt.bitrateKbps = static_cast<std::uint32_t>(args.bitrate);
    opt.videoCodec = args.codec;
    opt.profile = relativeMouse ? proto::AppProfile::Graphics3D : proto::AppProfile::App;
    opt.exePath = exeUtf8.size() < proto::kMaxPath ? exeUtf8 : exeName;

    wl::StreamClient client(opt);
    if (!client.start(&err)) {
        std::fprintf(stderr, "Stream: %s\n", err.c_str());
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 5;
    }

    if (!adb.launch(exeUtf8, profile, &err)) {
        std::fprintf(stderr, "ADB: %s\n", err.c_str());
        client.releaseRender();
        client.stop();
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 6;
    }

    // --- gamepad (thread propria a ~250 Hz)
    std::atomic<bool> stopPads{false};
    std::atomic<bool> focused{true};
    std::thread padThread(gamepadLoop, std::ref(client), std::cref(stopPads), std::cref(focused));

    // --- estado de entrada
    bool captured = false;  // somente perfil 3D
    int accDx = 0, accDy = 0;
    bool posDirty = false;
    std::int32_t absX = 0, absY = 0;
    std::unordered_map<std::uint16_t, std::uint16_t> keysDown;  // scancode -> vkey
    bool lastConnected = false;
    bool fullscreen = false;

    auto setCapture = [&](bool on) {
        if (!relativeMouse) return;
        captured = on;
        SDL_SetRelativeMouseMode(on ? SDL_TRUE : SDL_FALSE);
    };
    auto toLogical = [&](int wx, int wy, std::int32_t& x, std::int32_t& y) {
        float lx = 0.f, ly = 0.f;
        SDL_RenderWindowToLogical(renderer, wx, wy, &lx, &ly);
        x = std::clamp(static_cast<std::int32_t>(std::lround(lx)), 0, args.width - 1);
        y = std::clamp(static_cast<std::int32_t>(std::lround(ly)), 0, args.height - 1);
    };
    auto flushMotion = [&]() {
        if (relativeMouse) {
            if (accDx != 0 || accDy != 0) {
                client.sendMouse(proto::MouseAction::Move, 0, 0, 0, 0, clamp16(accDx), clamp16(accDy));
                accDx = accDy = 0;
            }
        } else if (posDirty) {
            client.sendMouse(proto::MouseAction::Move, 0, 0, absX, absY, 0, 0);
            posDirty = false;
        }
    };
    auto releaseKeys = [&]() {
        for (const auto& [sc, vk] : keysDown) client.sendKey(sc, vk, false, 0);
        keysDown.clear();
    };

    setCapture(true);

    bool running = true;
    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
                case SDL_QUIT:
                    running = false;
                    break;

                case SDL_WINDOWEVENT:
                    if (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                        focused = true;
                    } else if (e.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                        focused = false;
                        flushMotion();
                        releaseKeys();
                        setCapture(false);
                    }
                    break;

                case SDL_KEYDOWN:
                case SDL_KEYUP: {
                    const bool down = e.type == SDL_KEYDOWN;
                    const SDL_Scancode ssc = e.key.keysym.scancode;

                    // Atalhos locais: Ctrl+Alt+G libera/captura o mouse; Ctrl+Alt+Enter alterna tela cheia.
                    const Uint16 mod = static_cast<Uint16>(SDL_GetModState());
                    if (down && (mod & KMOD_CTRL) && (mod & KMOD_ALT)) {
                        if (e.key.keysym.sym == SDLK_g) {
                            if (e.key.repeat == 0) setCapture(!captured);
                            break;
                        }
                        if (e.key.keysym.sym == SDLK_RETURN) {
                            if (e.key.repeat == 0) {
                                fullscreen = !fullscreen;
                                SDL_SetWindowFullscreen(window, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
                            }
                            break;
                        }
                    }

                    const std::uint16_t sc = sdlToSet1(ssc);
                    if (sc == 0) break;

                    if (down) {
                        if (e.key.repeat) break;
                        const std::uint16_t vk = static_cast<std::uint16_t>(MapVirtualKeyW(sc, MAPVK_VSC_TO_VK_EX));
                        keysDown[sc] = vk;
                        client.sendKey(sc, vk, true, sdlModifiers());
                    } else {
                        const auto it = keysDown.find(sc);
                        if (it == keysDown.end()) break;  // 'up' de atalho consumido
                        client.sendKey(sc, it->second, false, sdlModifiers());
                        keysDown.erase(it);
                    }
                    break;
                }

                case SDL_MOUSEMOTION:
                    if (relativeMouse) {
                        if (captured) {
                            accDx += e.motion.xrel;
                            accDy += e.motion.yrel;
                        }
                    } else {
                        toLogical(e.motion.x, e.motion.y, absX, absY);
                        posDirty = true;
                    }
                    break;

                case SDL_MOUSEBUTTONDOWN:
                case SDL_MOUSEBUTTONUP: {
                    const bool down = e.type == SDL_MOUSEBUTTONDOWN;
                    if (relativeMouse && !captured) {
                        if (down && e.button.button == SDL_BUTTON_LEFT) setCapture(true);
                        break;
                    }
                    const int b = mapButton(e.button.button);
                    if (b < 0) break;
                    flushMotion();
                    std::int32_t x = 0, y = 0;
                    if (!relativeMouse) {
                        toLogical(e.button.x, e.button.y, x, y);
                        absX = x;
                        absY = y;
                    }
                    client.sendMouse(down ? proto::MouseAction::Down : proto::MouseAction::Up,
                                     static_cast<std::uint8_t>(b), 0, x, y, 0, 0);
                    break;
                }

                case SDL_MOUSEWHEEL: {
                    if (relativeMouse && !captured) break;
                    flushMotion();
                    float dy = e.wheel.preciseY;
                    if (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) dy = -dy;
                    const int w = static_cast<int>(std::lround(dy * 120.0f));
                    if (w != 0)
                        client.sendMouse(proto::MouseAction::Wheel, 0, clamp16(w),
                                         relativeMouse ? 0 : absX, relativeMouse ? 0 : absY, 0, 0);
                    break;
                }

                default:
                    break;
            }
        }
        flushMotion();

        const bool connectedNow = client.connected();
        if (connectedNow != lastConnected) {
            lastConnected = connectedNow;
            const std::string title = "WinlatorLink - " + exeName + " [" + wl::profileName(profile) +
                                      "] - " + (connectedNow ? "conectado" : "aguardando Android");
            SDL_SetWindowTitle(window, title.c_str());
        }

        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        client.render(renderer);
        SDL_RenderPresent(renderer);
    }

    // --- encerramento
    stopPads = true;
    if (padThread.joinable()) padThread.join();
    setCapture(false);
    client.releaseRender();
    client.stop();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    files.stop();
    adb.cleanup();
    return 0;
}

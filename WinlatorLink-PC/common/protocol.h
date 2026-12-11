#pragma once
// WinlatorLink - protocolo binario (little-endian, structs sem padding).
// Estrutura do projeto: common/protocol.h
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace wl::proto {

constexpr std::uint32_t kMagic = 0x4B4E4C57u;  // "WLNK" em little-endian
constexpr std::uint8_t kVersion = 1;
constexpr std::uint16_t kVideoPort = 27183;
constexpr std::uint16_t kControlPort = 27184;
constexpr std::size_t kMaxPath = 260;
constexpr std::size_t kMaxName = 256;

enum class MsgType : std::uint8_t {
    Video = 0x01,
    Audio = 0x02,
    KeyEvent = 0x03,
    MouseEvent = 0x04,
    GamepadEvent = 0x05,
    SessionConfig = 0x06,
    FsOpen = 0x10,
    FsReadChunk = 0x11,
    FsStat = 0x12,
    FsReadDir = 0x13,
    FsClose = 0x14,
};

enum class VideoCodec : std::uint8_t { H264 = 0, H265 = 1, Raw = 2 };
enum class AudioCodec : std::uint8_t { Pcm16 = 0, Opus = 1 };
enum class AppProfile : std::uint8_t { App = 0, Graphics3D = 1 };
enum class KeyAction : std::uint8_t { Up = 0, Down = 1 };
enum class MouseAction : std::uint8_t { Move = 0, Down = 1, Up = 2, Wheel = 3 };
enum class FsStatus : std::int32_t {
    Ok = 0,
    NotFound = 1,
    AccessDenied = 2,
    InvalidHandle = 3,
    IoError = 4,
    InvalidArgument = 5,
    EndOfDir = 6,
    EndOfFile = 7,
};

constexpr std::uint8_t kVideoFlagKeyframe = 0x01;
constexpr std::uint32_t kAttrDirectory = 0x01;
constexpr std::uint32_t kAttrReadOnly = 0x02;
constexpr std::uint32_t kAttrHidden = 0x04;

#pragma pack(push, 1)

// Cabecalho presente antes de todo payload.
struct PacketHeader {
    std::uint32_t magic;         // kMagic
    std::uint8_t type;           // MsgType
    std::uint8_t version;        // kVersion
    std::uint16_t flags;
    std::uint32_t payload_size;  // bytes apos o cabecalho (inclui dados variaveis)
    std::uint32_t sequence;
    std::uint64_t timestamp_us;
};

// 0x01 - seguido de data_size bytes do frame codificado.
struct VideoPayload {
    std::uint8_t codec;  // VideoCodec
    std::uint8_t flags;  // kVideoFlagKeyframe
    std::uint16_t width;
    std::uint16_t height;
    std::uint16_t reserved;
    std::uint64_t pts_us;
    std::uint32_t data_size;
};

// 0x02 - seguido de data_size bytes de audio.
struct AudioPayload {
    std::uint8_t codec;  // AudioCodec
    std::uint8_t channels;
    std::uint16_t reserved;
    std::uint32_t sample_rate;
    std::uint64_t pts_us;
    std::uint32_t data_size;
};

// 0x03
struct KeyEventPayload {
    std::uint16_t scancode;
    std::uint16_t vkey;
    std::uint8_t action;     // KeyAction
    std::uint8_t modifiers;  // bit0 Shift, bit1 Ctrl, bit2 Alt, bit3 Meta
    std::uint16_t reserved;
};

// 0x04
struct MouseEventPayload {
    std::uint8_t action;  // MouseAction
    std::uint8_t button;  // 0 esquerdo, 1 direito, 2 meio, 3 X1, 4 X2
    std::int16_t wheel;
    std::int32_t x;       // posicao absoluta
    std::int32_t y;
    std::int16_t dx;      // movimento relativo
    std::int16_t dy;
};

// 0x05
struct GamepadEventPayload {
    std::uint8_t pad_id;
    std::uint8_t reserved;
    std::uint16_t buttons;  // bitmask
    std::uint8_t left_trigger;
    std::uint8_t right_trigger;
    std::int16_t left_x;
    std::int16_t left_y;
    std::int16_t right_x;
    std::int16_t right_y;
};

// 0x06
struct SessionConfigPayload {
    std::uint16_t width;
    std::uint16_t height;
    std::uint8_t fps;
    std::uint8_t video_codec;  // VideoCodec
    std::uint8_t audio_codec;  // AudioCodec
    std::uint8_t audio_channels;
    std::uint32_t audio_sample_rate;
    std::uint32_t bitrate_kbps;
    std::uint8_t profile;  // AppProfile
    std::uint8_t reserved[3];
    char exe_path[kMaxPath];  // terminado em NUL
};

// 0x10 OPEN
struct FsOpenRequest {
    std::uint32_t request_id;
    std::uint32_t flags;  // 0 = somente leitura
    char path[kMaxPath];
};
struct FsOpenResponse {
    std::uint32_t request_id;
    std::int32_t status;  // FsStatus
    std::uint32_t handle;
    std::uint64_t size;
};

// 0x11 READ_CHUNK - resposta seguida de bytes_read bytes.
struct FsReadChunkRequest {
    std::uint32_t request_id;
    std::uint32_t handle;
    std::uint64_t offset;
    std::uint32_t length;
};
struct FsReadChunkResponse {
    std::uint32_t request_id;
    std::int32_t status;  // FsStatus
    std::uint32_t bytes_read;
};

// 0x12 STAT
struct FsStatRequest {
    std::uint32_t request_id;
    char path[kMaxPath];
};
struct FsStatResponse {
    std::uint32_t request_id;
    std::int32_t status;  // FsStatus
    std::uint64_t size;
    std::uint64_t mtime_unix;
    std::uint32_t attributes;
};

// 0x13 READDIR - resposta seguida de count FsDirEntry.
struct FsReadDirRequest {
    std::uint32_t request_id;
    std::uint32_t start_index;
    std::uint32_t max_entries;
    char path[kMaxPath];
};
struct FsDirEntry {
    std::uint64_t size;
    std::uint64_t mtime_unix;
    std::uint32_t attributes;
    char name[kMaxName];
};
struct FsReadDirResponse {
    std::uint32_t request_id;
    std::int32_t status;  // FsStatus
    std::uint32_t count;
    std::uint32_t next_index;
};

// 0x14 CLOSE
struct FsCloseRequest {
    std::uint32_t request_id;
    std::uint32_t handle;
};
struct FsCloseResponse {
    std::uint32_t request_id;
    std::int32_t status;  // FsStatus
};

#pragma pack(pop)

static_assert(sizeof(PacketHeader) == 24);
static_assert(sizeof(VideoPayload) == 20);
static_assert(sizeof(AudioPayload) == 20);
static_assert(sizeof(KeyEventPayload) == 8);
static_assert(sizeof(MouseEventPayload) == 16);
static_assert(sizeof(GamepadEventPayload) == 14);
static_assert(sizeof(SessionConfigPayload) == 280);
static_assert(sizeof(FsOpenRequest) == 268);
static_assert(sizeof(FsOpenResponse) == 20);
static_assert(sizeof(FsReadChunkRequest) == 20);
static_assert(sizeof(FsReadChunkResponse) == 12);
static_assert(sizeof(FsStatRequest) == 264);
static_assert(sizeof(FsStatResponse) == 28);
static_assert(sizeof(FsReadDirRequest) == 272);
static_assert(sizeof(FsDirEntry) == 276);
static_assert(sizeof(FsReadDirResponse) == 16);
static_assert(sizeof(FsCloseRequest) == 8);
static_assert(sizeof(FsCloseResponse) == 8);

static_assert(std::is_trivially_copyable_v<PacketHeader>);
static_assert(std::is_trivially_copyable_v<SessionConfigPayload>);
static_assert(std::is_trivially_copyable_v<FsDirEntry>);

}  // namespace wl::proto

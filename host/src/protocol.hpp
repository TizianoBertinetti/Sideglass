#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>

namespace twinscreen {

inline constexpr std::array<uint8_t, 4> kMagic = {'T', 'W', 'N', 'S'};
inline constexpr uint16_t kDefaultDiscoveryPort = 55100;
inline constexpr uint16_t kDefaultStreamPort = 55101;
inline constexpr size_t kHeaderSize = 12;

inline constexpr std::array<uint8_t, 2> kUdpMagic = {'T', 'W'};
inline constexpr size_t kUdpHeaderSize = 20; // 16 + send timestamp (u32, host microseconds)
inline constexpr size_t kUdpMaxPayload = 1360;

enum class PacketType : uint8_t {
    Config          = 0x01,
    VideoFrame      = 0x02, // 1 packet = 1 complete H.264 Annex-B Access Unit
    Touch           = 0x03, // Client -> Host (8 bytes: action u8, reserved u8, x_norm u16, y_norm u16, reserved u16)
                            //  action: 0=down, 1=move, 2=up, 3=right_click, 4=wheel (y_norm = 32768 + wheel_delta)
    Ping            = 0x04,
    RequestKeyFrame = 0x05, // Client -> Host (0 bytes)
    Feedback        = 0x07, // Client -> Host (10 bytes: queue_delay_ms u16, lost_frames u16,
                            //  recv_kbps u32, rendered_frames u16) every ~250 ms on UDP sessions
    ClientHello     = 0x06, // Client -> Host (4, 12 or 16 bytes: udp_port u16, flags u16,
                            //  [max_width u16, max_height u16, max_blocks_per_frame u32],
                            //  [screen_w_mm u16, screen_h_mm u16])
};

inline constexpr uint8_t kFrameFlagKeyFrame = 0x01;
inline constexpr uint8_t kFrameFlagFecParity = 0x02;
inline constexpr uint16_t kFecGroupSize = 6;
// Config.flags bit 0 (Wi-Fi): after a loss the client keeps decoding, with leftovers of the old picture,
// while the complete frame it asked for arrives. The name is from when the encoder's intra refresh was
// trusted to heal the picture; on AMD HEVC it does nothing.
inline constexpr uint16_t kConfigFlagIntraRefresh = 0x0001;
inline constexpr uint16_t kConfigFlagHevc = 0x0002;
inline constexpr uint16_t kClientFlagHevc = 0x0002;

// A decrypted TCP record holds exactly one packet: 12-byte header + payload.
struct PacketView {
    PacketType type{};
    std::span<const uint8_t> payload;
};

[[nodiscard]] inline bool parse_packet(std::span<const uint8_t> record, PacketView& out) noexcept {
    if (record.size() < kHeaderSize || std::memcmp(record.data(), kMagic.data(), kMagic.size()) != 0) {
        return false;
    }
    const uint32_t len = (static_cast<uint32_t>(record[8]) << 24) | (static_cast<uint32_t>(record[9]) << 16) |
                         (static_cast<uint32_t>(record[10]) << 8) | record[11];
    if (len != record.size() - kHeaderSize) return false;
    out.type = static_cast<PacketType>(record[4]);
    out.payload = record.subspan(kHeaderSize);
    return true;
}

struct Feedback {
    uint16_t queue_delay_ms = 0;
    uint16_t lost_frames = 0;
    uint32_t recv_kbps = 0;
    uint16_t rendered_frames = 0;
};

struct StreamConfig {
    uint16_t width = 1664;
    uint16_t height = 1040;
    uint16_t fps = 60;
    uint16_t flags = 0;
};

struct TouchEvent {
    uint8_t action = 0; // 0=down, 1=move, 2=up, 3=right_click
    uint16_t x_norm = 0; // 0..65535
    uint16_t y_norm = 0; // 0..65535
};

struct ClientHello {
    uint16_t udp_port = 0;
    uint16_t flags = 0;
    // Hardware decoder limits reported by the tablet (0 = unknown). The Redmi Pad SE's
    // Snapdragon 680 tops out at 1920x1088 / 8160 macroblocks per frame at 60 fps, below its own
    // 1920x1200 panel; exceeding it makes Android fall back to a ~140 ms software decoder.
    uint16_t max_width = 0;
    uint16_t max_height = 0;
    uint32_t max_blocks_per_frame = 0; // 16x16 macroblocks
    // Physical size of the tablet screen in its current orientation (0 = unknown).
    uint16_t screen_w_mm = 0;
    uint16_t screen_h_mm = 0;
};

inline void write_be16(uint8_t* dst, uint16_t v) noexcept {
    dst[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    dst[1] = static_cast<uint8_t>(v & 0xFF);
}

inline void write_be32(uint8_t* dst, uint32_t v) noexcept {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    dst[3] = static_cast<uint8_t>(v & 0xFF);
}

[[nodiscard]] inline uint16_t read_be16(const uint8_t* src) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) | src[1]);
}

[[nodiscard]] inline uint32_t read_be32(const uint8_t* src) noexcept {
    return (static_cast<uint32_t>(src[0]) << 24) |
           (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) |
           static_cast<uint32_t>(src[3]);
}

inline std::array<uint8_t, kHeaderSize> encode_header(
    PacketType type,
    uint32_t payload_size,
    uint8_t flags = 0
) noexcept {
    std::array<uint8_t, kHeaderSize> hdr{};
    std::memcpy(hdr.data(), kMagic.data(), kMagic.size());
    hdr[4] = static_cast<uint8_t>(type);
    hdr[5] = flags;
    hdr[6] = 0;
    hdr[7] = 0;
    write_be32(hdr.data() + 8, payload_size);
    return hdr;
}

inline std::array<uint8_t, 8> encode_config(const StreamConfig& cfg) noexcept {
    std::array<uint8_t, 8> buf{};
    write_be16(buf.data() + 0, cfg.width);
    write_be16(buf.data() + 2, cfg.height);
    write_be16(buf.data() + 4, cfg.fps);
    write_be16(buf.data() + 6, cfg.flags);
    return buf;
}

inline std::array<uint8_t, kUdpHeaderSize> encode_udp_header(
    uint8_t flags,
    uint32_t frame_id,
    uint16_t frag_idx,
    uint16_t frag_count,
    uint32_t frame_size,
    uint32_t send_ts_us
) noexcept {
    std::array<uint8_t, kUdpHeaderSize> hdr{};
    hdr[0] = kUdpMagic[0];
    hdr[1] = kUdpMagic[1];
    hdr[2] = flags;
    hdr[3] = 0;
    write_be32(hdr.data() + 4, frame_id);
    write_be16(hdr.data() + 8, frag_idx);
    write_be16(hdr.data() + 10, frag_count);
    write_be32(hdr.data() + 12, frame_size);
    write_be32(hdr.data() + 16, send_ts_us);
    return hdr;
}

[[nodiscard]] inline TouchEvent decode_touch(std::span<const uint8_t> payload) noexcept {
    TouchEvent ev{};
    if (payload.size() >= 8) {
        ev.action = payload[0];
        ev.x_norm = read_be16(payload.data() + 2);
        ev.y_norm = read_be16(payload.data() + 4);
    }
    return ev;
}

[[nodiscard]] inline Feedback decode_feedback(std::span<const uint8_t> payload) noexcept {
    Feedback fb{};
    if (payload.size() >= 10) {
        fb.queue_delay_ms = read_be16(payload.data() + 0);
        fb.lost_frames = read_be16(payload.data() + 2);
        fb.recv_kbps = read_be32(payload.data() + 4);
        fb.rendered_frames = read_be16(payload.data() + 8);
    }
    return fb;
}

[[nodiscard]] inline ClientHello decode_client_hello(std::span<const uint8_t> payload) noexcept {
    ClientHello hello{};
    if (payload.size() >= 4) {
        hello.udp_port = read_be16(payload.data() + 0);
        hello.flags = read_be16(payload.data() + 2);
    }
    if (payload.size() >= 12) {
        hello.max_width = read_be16(payload.data() + 4);
        hello.max_height = read_be16(payload.data() + 6);
        hello.max_blocks_per_frame = read_be32(payload.data() + 8);
    }
    if (payload.size() >= 16) {
        hello.screen_w_mm = read_be16(payload.data() + 12);
        hello.screen_h_mm = read_be16(payload.data() + 14);
    }
    return hello;
}

} // namespace twinscreen

namespace twinscreen {

// Largest stream size with the capture's aspect ratio that the client's decoder can handle.
// Width is kept a multiple of 8 and height even (NV12/H.264 friendly).
struct StreamSize {
    uint16_t width;
    uint16_t height;
};

[[nodiscard]] inline StreamSize fit_stream_size(uint16_t src_w, uint16_t src_h, const ClientHello& hello) noexcept {
    if (src_w == 0 || src_h == 0) {
        return {64, 64};
    }
    double scale = 1.0;
    if (hello.max_width > 0) scale = std::min(scale, static_cast<double>(hello.max_width) / src_w);
    if (hello.max_height > 0) scale = std::min(scale, static_cast<double>(hello.max_height) / src_h);
    for (int guard = 0; guard < 600; ++guard) {
        const auto w = static_cast<uint16_t>(static_cast<int>(src_w * scale) / 8 * 8);
        const auto h = static_cast<uint16_t>(static_cast<int>(src_h * scale) / 2 * 2);
        // Lo que cuenta es el tamaño codificado: AMF redondea el ancho a 64 en HEVC (1800 sale como 1856).
        const uint32_t coded_w = (w + 63u) / 64 * 64;
        const uint32_t blocks = coded_w / 16 * ((h + 15u) / 16);
        if (w >= 64 && h >= 64 && (hello.max_width == 0 || coded_w <= hello.max_width) && (hello.max_blocks_per_frame == 0 || blocks <= hello.max_blocks_per_frame)) {
            return {w, h};
        }
        scale *= 0.9975;
    }
    return {
        std::max<uint16_t>(64, static_cast<uint16_t>(src_w / 2 / 8 * 8)),
        std::max<uint16_t>(64, static_cast<uint16_t>(src_h / 2 / 2 * 2)),
    };
}

} // namespace twinscreen

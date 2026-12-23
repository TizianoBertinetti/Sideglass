#pragma once

#include <d3d11.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace twinscreen {

enum class VideoCodec { H264, Hevc };

struct EncoderConfig {
    uint16_t width = 1920;
    uint16_t height = 1200;
    uint16_t fps = 60;
    uint32_t bitrate_bps = 16'000'000;
    // Lossy links (Wi-Fi/UDP): refresh the picture with a moving intra stripe instead of relying
    // on huge IDR frames, which rarely arrive intact over Wi-Fi.
    bool intra_refresh = false;
    VideoCodec codec = VideoCodec::H264;
};

// Common interface for the hardware H.264 encoders. Every call to encode() is synchronous:
// it returns the Access Unit of *that* input frame (no hidden pipeline delay), which is what
// keeps glass-to-glass latency low (same contract Sunshine enforces with async_depth=1).
class VideoEncoder {
public:
    virtual ~VideoEncoder() = default;

    // Encodes one texture created on the capture device: the BGRA desktop texture when
    // wants_bgra() is true, otherwise an NV12 texture. On success `out` holds a full Annex-B
    // access unit (SPS/PPS are included on IDR frames).
    virtual bool encode(ID3D11Texture2D* input, int64_t pts_100ns, bool force_idr,
                        std::vector<uint8_t>& out, bool& is_idr) = 0;

    [[nodiscard]] virtual const std::string& name() const noexcept = 0;
    [[nodiscard]] virtual bool wants_bgra() const noexcept { return false; }
    [[nodiscard]] virtual VideoCodec codec() const noexcept { return VideoCodec::H264; }

    // True only if the moving intra stripe is really configured (the app relies on it after a loss).
    [[nodiscard]] virtual bool intra_refresh_active() const noexcept { return false; }

    // Changes the target bitrate on the fly (adaptive bitrate). Returns false if unsupported.
    virtual bool set_bitrate(uint32_t /*bps*/) { return false; }
};

enum class EncoderBackend { Auto, Amf, MediaFoundation, Nvenc };

inline constexpr UINT kVendorNvidia = 0x10DE;

// Creates the best available encoder: the GPU maker's native one (AMD AMF or NVIDIA NVENC, whichever
// matches the captured display), then Media Foundation (Intel, or a native one that failed).
// `allow_bgra_input` = the stream has the capture's size, so the encoder may take the desktop
// texture directly and convert colours in the video engine.
std::unique_ptr<VideoEncoder> create_video_encoder(
    EncoderBackend backend,
    ID3D11Device* device,
    const EncoderConfig& cfg,
    bool allow_bgra_input,
    std::string& error_out);

} // namespace twinscreen

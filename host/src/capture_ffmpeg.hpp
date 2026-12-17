#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <stop_token>
#include <string>

namespace twinscreen {

enum class EncoderKind {
    Amf,  // AMD VCN/AMF hardware H.264 (Ryzen 5 5600G Vega 7)
    X264, // Software libx264 fallback
};

struct CaptureOptions {
    int display_index = 0;
    uint16_t width = 1664;
    uint16_t height = 1040;
    uint16_t fps = 60;
    std::string bitrate = "8M";
    EncoderKind encoder = EncoderKind::Amf;
    bool scale_output = true;
    bool test_pattern = false;
};

// Runs FFmpeg capture+encode and invokes `on_nal` for each complete Annex-B NAL unit.
// Blocks until `stop_token` is requested, `on_nal` returns false, or FFmpeg exits.
bool stream_capture_h264(
    const CaptureOptions& opts,
    std::stop_token st,
    std::function<bool(std::span<const uint8_t>)> on_nal
);

} // namespace twinscreen

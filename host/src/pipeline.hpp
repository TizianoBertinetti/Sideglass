// Captura DXGI -> conversión a NV12 en la placa -> codificador por hardware.
#pragma once

#include "d3d11_converter.hpp"
#include "dxgi_capture.hpp"
#include "host_server.hpp"
#include "protocol.hpp"
#include "video_encoder.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>

namespace twinscreen {

struct Pipeline {
    DxgiCapture capture;
    D3D11Converter converter;
    std::unique_ptr<VideoEncoder> encoder;
    uint16_t width = 0;
    uint16_t height = 0;

    bool init(const HostConfig& cfg, const ClientHello& hello, bool intra_refresh, uint32_t bitrate_bps,
              VideoCodec codec, std::string& err);

    // Returns the texture to hand to the encoder for the given capture slot.
    ID3D11Texture2D* encoder_input(ID3D11Texture2D* frame_tex);
};

// Time spent in each stage since the last reset.
struct StageStats {
    double sum_cap = 0, sum_conv = 0, sum_enc = 0;
    double max_enc = 0;
    uint64_t encodes = 0, captures = 0, idr = 0, skipped_backpressure = 0;
    uint64_t bytes = 0;

    void on_encoded(double conv_ms, double enc_ms, bool is_idr) {
        sum_conv += conv_ms;
        sum_enc += enc_ms;
        max_enc = std::max(max_enc, enc_ms);
        idr += is_idr ? 1 : 0;
        ++encodes;
    }
    [[nodiscard]] double conv_ms() const { return sum_conv / static_cast<double>(std::max<uint64_t>(1, encodes)); }
    [[nodiscard]] double enc_ms() const { return sum_enc / static_cast<double>(std::max<uint64_t>(1, encodes)); }
    void reset() { *this = StageStats{}; }
};

// The tablet panel is SDR. If Windows has HDR on for the virtual display, Desktop Duplication returns
// HDR-mapped pixels and everything looks washed out, so switch that one display to SDR.
void ensure_sdr_if_virtual(const DisplayInfo& d, const HostConfig& cfg);

} // namespace twinscreen

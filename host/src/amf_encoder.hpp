#pragma once

#include "precise_wait.hpp"
#include "video_encoder.hpp"

#include <core/Context.h>
#include <components/Component.h>

#include <type_traits>
#include <utility>
#include <vector>

namespace twinscreen {

class AmfH264Encoder final : public VideoEncoder {
public:
    AmfH264Encoder() = default;
    ~AmfH264Encoder() override;

    AmfH264Encoder(const AmfH264Encoder&) = delete;
    AmfH264Encoder& operator=(const AmfH264Encoder&) = delete;

    bool init(ID3D11Device* device, const EncoderConfig& cfg, bool bgra_input, std::string& error_out);

    bool encode(ID3D11Texture2D* input, int64_t pts_100ns, bool force_idr,
                std::vector<uint8_t>& out, bool& is_idr) override;

    [[nodiscard]] const std::string& name() const noexcept override { return name_; }
    bool set_bitrate(uint32_t bps) override;
    [[nodiscard]] bool wants_bgra() const noexcept override { return input_format_ == amf::AMF_SURFACE_BGRA; }
    [[nodiscard]] VideoCodec codec() const noexcept override { return cfg_.codec; }
    [[nodiscard]] bool intra_refresh_active() const noexcept override { return intra_refresh_active_; }

private:
    // Best effort: an old driver may not know a setting, and the encoder still works without it.
    template <typename T>
    void set(const wchar_t* name, const T& value) {
        if constexpr (std::is_same_v<T, bool> || std::is_class_v<T>) {
            encoder_->SetProperty(name, value);
        } else {
            encoder_->SetProperty(name, static_cast<amf_int64>(value)); // an enum or int must not turn into a bool
        }
    }
    void configure_hevc(bool bgra_input);
    void configure_avc(bool bgra_input);
    amf::AMFSurfacePtr surface_for(ID3D11Texture2D* input, bool key_frame);
    bool submit(const amf::AMFSurfacePtr& surface);
    amf::AMFBufferPtr wait_output();

    EncoderConfig cfg_{};
    amf::AMFContextPtr context_;
    amf::AMFComponentPtr encoder_;
    std::vector<std::pair<ID3D11Texture2D*, amf::AMFSurfacePtr>> surface_cache_;
    std::string name_ = "AMD AMF H.264";
    amf::AMF_SURFACE_FORMAT input_format_ = amf::AMF_SURFACE_NV12;
    bool force_next_idr_ = false;
    PreciseWait wait_;
    // Frames submitted whose output we gave up waiting for: their outputs are still queued in
    // AMF and must be discarded, or every later call would return the previous frame.
    int late_outputs_ = 0;
    bool intra_refresh_active_ = false;
};

} // namespace twinscreen

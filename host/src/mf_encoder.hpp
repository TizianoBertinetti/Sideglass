#pragma once

#include "precise_wait.hpp"
#include "video_encoder.hpp"

#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace twinscreen {

// Native Windows Media Foundation H.264 Hardware Encoder (AMD VCN / Intel QSV / NVIDIA NVENC)
// accepting D3D11 NV12 textures directly on GPU and emitting complete H.264 Access Units.
class MfH264Encoder final : public VideoEncoder {
public:
    MfH264Encoder() = default;
    ~MfH264Encoder() override;

    MfH264Encoder(const MfH264Encoder&) = delete;
    MfH264Encoder& operator=(const MfH264Encoder&) = delete;

    bool init(ID3D11Device* d3d11_device, const EncoderConfig& cfg, std::string& error_out);

    bool encode(ID3D11Texture2D* input, int64_t pts_100ns, bool force_idr,
                std::vector<uint8_t>& out, bool& is_idr) override;

    [[nodiscard]] const std::string& name() const noexcept override { return encoder_name_; }
    [[nodiscard]] VideoCodec codec() const noexcept override { return cfg_.codec; }
    bool set_bitrate(uint32_t bps) override;

private:
    bool try_encoder(IMFActivate* candidate, ID3D11Device* d3d11_device);
    bool configure_mft(ID3D11Device* d3d11_device, std::string& error_out);
    bool share_device(ID3D11Device* d3d11_device, std::string& error_out);
    void set_low_latency();
    bool set_types(std::string& error_out);
    bool start_streaming(std::string& error_out);
    bool prepare_output();
    HRESULT process_output(Microsoft::WRL::ComPtr<IMFSample>& sample);
    bool drain_one_output(std::vector<uint8_t>& out_access_unit, bool& is_keyframe);

    Microsoft::WRL::ComPtr<IMFTransform> mft_;
    Microsoft::WRL::ComPtr<IMFMediaEventGenerator> event_gen_;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> dxgi_manager_;
    Microsoft::WRL::ComPtr<IMFSample> output_sample_; // unused when the encoder brings its own
    Microsoft::WRL::ComPtr<IMFMediaBuffer> output_buffer_;
    PreciseWait wait_;

    void request_keyframe();
    bool wait_event(MediaEventType& type, int timeout_ms);

    EncoderConfig cfg_{};
    std::string encoder_name_ = "Unknown";
    bool is_async_ = false;
    bool mft_provides_samples_ = false;
    DWORD output_buf_size_ = 0;
    bool started_ = false;
    bool mf_started_ = false;
    bool pending_need_input_ = false;
};

} // namespace twinscreen

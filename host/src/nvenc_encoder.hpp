#pragma once

#include "video_encoder.hpp"

#include <nvEncodeAPI.h>
#include <wrl/client.h>

#include <vector>

namespace twinscreen {

// Codificador nativo de NVIDIA (NVENC). La DLL viene con el driver; acá solo está el encabezado (MIT).
class NvencEncoder final : public VideoEncoder {
public:
    NvencEncoder() = default;
    ~NvencEncoder() override;

    NvencEncoder(const NvencEncoder&) = delete;
    NvencEncoder& operator=(const NvencEncoder&) = delete;

    bool init(ID3D11Device* device, const EncoderConfig& cfg, std::string& error_out);

    bool encode(ID3D11Texture2D* nv12, int64_t pts_100ns, bool force_idr,
                std::vector<uint8_t>& out, bool& is_idr) override;

    [[nodiscard]] const std::string& name() const noexcept override { return name_; }
    [[nodiscard]] VideoCodec codec() const noexcept override { return cfg_.codec; }
    [[nodiscard]] bool intra_refresh_active() const noexcept override { return intra_refresh_active_; }
    bool set_bitrate(uint32_t bps) override;

private:
    struct Input {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        NV_ENC_REGISTERED_PTR registered = nullptr;
    };

    [[nodiscard]] int cap(NV_ENC_CAPS which) const;
    [[nodiscard]] NV_ENC_REGISTERED_PTR register_input(ID3D11Texture2D* texture);
    // Espera el cuadro enviado y copia su salida; con `out` nulo la descarta.
    bool finish_frame(int timeout_ms, std::vector<uint8_t>* out, bool& is_idr);
    void apply_bitrate(uint32_t bps);

    const NV_ENCODE_API_FUNCTION_LIST* api_ = nullptr;
    void* session_ = nullptr;
    EncoderConfig cfg_{};
    NV_ENC_INITIALIZE_PARAMS init_params_{};
    NV_ENC_CONFIG config_{};
    NV_ENC_OUTPUT_PTR bitstream_ = nullptr;
    NV_ENC_INPUT_PTR mapped_ = nullptr;
    HANDLE event_ = nullptr;
    bool event_registered_ = false;
    std::vector<Input> inputs_;
    std::string name_ = "NVIDIA NVENC";
    bool intra_refresh_active_ = false;
    bool pending_ = false;        // hay un cuadro enviado cuya salida todavía no se leyó
    bool force_next_idr_ = false;
};

} // namespace twinscreen

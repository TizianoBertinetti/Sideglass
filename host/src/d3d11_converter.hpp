#pragma once

#include <d3d11.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <string>
#include <utility>

namespace twinscreen {

// BGRA8 -> NV12 (BT.709 limited range) conversion + bilinear scaling with two tiny pixel shaders,
// rendering straight into the R8 (luma) and R8G8 (chroma) planes of an NV12 texture.
//
// Why not ID3D11VideoProcessor: on AMD APUs (Vega 7 / Ryzen 5600G) a 1080p VideoProcessorBlt
// costs ~15 ms of GPU time and serialises with the encoder, capping the stream at ~50 fps. The
// shader path costs well under 1 ms. Sunshine converts with shaders for the same reason.
class D3D11Converter {
public:
    static constexpr size_t kRingSize = 3;

    D3D11Converter() = default;
    ~D3D11Converter() = default;

    D3D11Converter(const D3D11Converter&) = delete;
    D3D11Converter& operator=(const D3D11Converter&) = delete;

    bool init(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        uint16_t src_width,
        uint16_t src_height,
        uint16_t dst_width,
        uint16_t dst_height,
        std::string& error_out
    );

    // Converts src_bgra into the next NV12 texture of the ring buffer.
    bool convert(ID3D11Texture2D* src_bgra);

    [[nodiscard]] ID3D11Texture2D* nv12_texture() const noexcept {
        return nv12_ring_[current_slot_].Get();
    }

private:
    using Tex = Microsoft::WRL::ComPtr<ID3D11Texture2D>;
    using Rtv = Microsoft::WRL::ComPtr<ID3D11RenderTargetView>;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11Multithread> multithread_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_y_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_uv_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cbuffer_;

    std::array<Tex, kRingSize> nv12_ring_;
    std::array<Rtv, kRingSize> rtv_y_;
    std::array<Rtv, kRingSize> rtv_uv_;
    size_t current_slot_ = 0;

    struct SrvEntry {
        ID3D11Texture2D* tex = nullptr;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    };
    std::array<SrvEntry, 4> srv_cache_{};
    size_t srv_next_ = 0;

    uint16_t src_width_ = 0;
    uint16_t src_height_ = 0;
    uint16_t dst_width_ = 0;
    uint16_t dst_height_ = 0;
};

} // namespace twinscreen

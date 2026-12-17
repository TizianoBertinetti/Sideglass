#include "d3d11_converter.hpp"

#include <d3dcompiler.h>

#include <format>

namespace twinscreen {

namespace {

// Full-screen triangle; texcoords cover [0,1].
constexpr char kShaderSource[] = R"(
cbuffer Params : register(b0) {
    float2 chroma_offset; // half a source texel, so each chroma sample averages a 2x2 block
    float2 pad;
};
Texture2D<float4> src : register(t0);
SamplerState samp : register(s0);

struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

// BT.709, limited (studio) range.
static const float3 kY = float3(0.2126, 0.7152, 0.0722) * (219.0 / 255.0);
static const float3 kU = float3(-0.1146, -0.3854, 0.5) * (224.0 / 255.0);
static const float3 kV = float3(0.5, -0.4542, -0.0458) * (224.0 / 255.0);

float ps_y(VSOut i) : SV_Target {
    float3 rgb = src.Sample(samp, i.uv).rgb;
    return dot(rgb, kY) + 16.0 / 255.0;
}

float2 ps_uv(VSOut i) : SV_Target {
    float3 rgb = src.Sample(samp, i.uv - chroma_offset).rgb
               + src.Sample(samp, i.uv + chroma_offset).rgb
               + src.Sample(samp, i.uv + float2(chroma_offset.x, -chroma_offset.y)).rgb
               + src.Sample(samp, i.uv + float2(-chroma_offset.x, chroma_offset.y)).rgb;
    rgb *= 0.25;
    return float2(dot(rgb, kU), dot(rgb, kV)) + 128.0 / 255.0;
}
)";

bool compile(const char* entry, const char* target, Microsoft::WRL::ComPtr<ID3DBlob>& out, std::string& err) {
    Microsoft::WRL::ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, "twinscreen_nv12", nullptr, nullptr,
                                  entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &errors);
    if (FAILED(hr)) {
        err = std::format("D3DCompile({}) failed: {}", entry,
                          errors ? static_cast<const char*>(errors->GetBufferPointer()) : "unknown");
        return false;
    }
    return true;
}

} // namespace

bool D3D11Converter::init(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    uint16_t src_width,
    uint16_t src_height,
    uint16_t dst_width,
    uint16_t dst_height,
    std::string& error_out
) {
    device_ = device;
    context_ = context;
    if (device_) {
        device_->QueryInterface(IID_PPV_ARGS(&multithread_));
    }
    src_width_ = src_width;
    src_height_ = src_height;
    dst_width_ = dst_width;
    dst_height_ = dst_height;

    Microsoft::WRL::ComPtr<ID3DBlob> vs_blob, psy_blob, psuv_blob;
    if (!compile("vs_main", "vs_5_0", vs_blob, error_out) ||
        !compile("ps_y", "ps_5_0", psy_blob, error_out) ||
        !compile("ps_uv", "ps_5_0", psuv_blob, error_out)) {
        return false;
    }
    HRESULT hr = device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &vs_);
    if (SUCCEEDED(hr)) hr = device->CreatePixelShader(psy_blob->GetBufferPointer(), psy_blob->GetBufferSize(), nullptr, &ps_y_);
    if (SUCCEEDED(hr)) hr = device->CreatePixelShader(psuv_blob->GetBufferPointer(), psuv_blob->GetBufferSize(), nullptr, &ps_uv_);
    if (FAILED(hr)) {
        error_out = std::format("Create shaders failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    hr = device->CreateSamplerState(&sd, &sampler_);
    if (FAILED(hr)) {
        error_out = "CreateSamplerState failed";
        return false;
    }

    // A chroma sample covers 2x2 destination pixels = (2*src/dst) source texels; offset by a quarter
    // of that footprint in each direction so 4 bilinear taps average the whole block.
    const float params[4] = {
        0.5f / static_cast<float>(dst_width),
        0.5f / static_cast<float>(dst_height),
        0.0f, 0.0f,
    };
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(params);
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA init{params, 0, 0};
    hr = device->CreateBuffer(&bd, &init, &cbuffer_);
    if (FAILED(hr)) {
        error_out = "CreateBuffer(cbuffer) failed";
        return false;
    }

    D3D11_TEXTURE2D_DESC nv12_desc{};
    nv12_desc.Width = dst_width;
    nv12_desc.Height = dst_height;
    nv12_desc.MipLevels = 1;
    nv12_desc.ArraySize = 1;
    nv12_desc.Format = DXGI_FORMAT_NV12;
    nv12_desc.SampleDesc.Count = 1;
    nv12_desc.Usage = D3D11_USAGE_DEFAULT;
    nv12_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    for (size_t i = 0; i < kRingSize; ++i) {
        hr = device->CreateTexture2D(&nv12_desc, nullptr, &nv12_ring_[i]);
        if (FAILED(hr)) {
            error_out = std::format("CreateTexture2D(NV12 #{}) failed (0x{:08X})", i, static_cast<uint32_t>(hr));
            return false;
        }
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        rd.Format = DXGI_FORMAT_R8_UNORM; // luma plane
        hr = device->CreateRenderTargetView(nv12_ring_[i].Get(), &rd, &rtv_y_[i]);
        if (SUCCEEDED(hr)) {
            rd.Format = DXGI_FORMAT_R8G8_UNORM; // interleaved chroma plane
            hr = device->CreateRenderTargetView(nv12_ring_[i].Get(), &rd, &rtv_uv_[i]);
        }
        if (FAILED(hr)) {
            error_out = std::format("NV12 plane RTVs not supported by driver (0x{:08X})", static_cast<uint32_t>(hr));
            return false;
        }
    }
    return true;
}

bool D3D11Converter::convert(ID3D11Texture2D* src_bgra) {
    if (!src_bgra) return false;

    ID3D11ShaderResourceView* src_srv = nullptr;
    for (const auto& entry : srv_cache_) {
        if (entry.tex == src_bgra && entry.srv) {
            src_srv = entry.srv.Get();
            break;
        }
    }
    if (!src_srv) {
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> new_srv;
        if (FAILED(device_->CreateShaderResourceView(src_bgra, nullptr, &new_srv))) {
            return false;
        }
        srv_cache_[srv_next_] = {src_bgra, new_srv};
        srv_next_ = (srv_next_ + 1) % srv_cache_.size();
        src_srv = new_srv.Get();
    }

    current_slot_ = (current_slot_ + 1) % kRingSize;

    struct ContextLock {
        ID3D11Multithread* mt = nullptr;
        explicit ContextLock(ID3D11Multithread* m) : mt(m) {
            if (mt) mt->Enter();
        }
        ~ContextLock() {
            if (mt) mt->Leave();
        }
    } ctx_lock(multithread_.Get());

    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->IASetInputLayout(nullptr);
    context_->VSSetShader(vs_.Get(), nullptr, 0);
    context_->PSSetShaderResources(0, 1, &src_srv);
    context_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
    context_->PSSetConstantBuffers(0, 1, cbuffer_.GetAddressOf());
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context_->RSSetState(nullptr);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(dst_width_);
    vp.Height = static_cast<float>(dst_height_);
    vp.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &vp);
    context_->OMSetRenderTargets(1, rtv_y_[current_slot_].GetAddressOf(), nullptr);
    context_->PSSetShader(ps_y_.Get(), nullptr, 0);
    context_->Draw(3, 0);

    vp.Width = static_cast<float>(dst_width_ / 2);
    vp.Height = static_cast<float>(dst_height_ / 2);
    context_->RSSetViewports(1, &vp);
    context_->OMSetRenderTargets(1, rtv_uv_[current_slot_].GetAddressOf(), nullptr);
    context_->PSSetShader(ps_uv_.Get(), nullptr, 0);
    context_->Draw(3, 0);

    // Unbind so the encoder (and next capture copy) can use the resources without hazards.
    ID3D11RenderTargetView* null_rtv = nullptr;
    ID3D11ShaderResourceView* null_srv = nullptr;
    context_->OMSetRenderTargets(1, &null_rtv, nullptr);
    context_->PSSetShaderResources(0, 1, &null_srv);
    context_->Flush();
    return true;
}

} // namespace twinscreen

#include "dxgi_capture.hpp"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <iostream>
#include <vector>

namespace twinscreen {

namespace {

constexpr char kCursorShaderSource[] = R"(
cbuffer CursorRect : register(b0) {
    float4 rect_ndc; // x0, y0 (top-left NDC), w, h (NDC)
};
Texture2D<float4> cursor_tex : register(t0);
SamplerState cursor_samp : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut vs_main(uint id : SV_VertexID) {
    float2 corner = float2((id & 1) ? 1.0 : 0.0, (id & 2) ? 1.0 : 0.0);
    VSOut o;
    o.uv = corner;
    o.pos = float4(
        rect_ndc.x + corner.x * rect_ndc.z,
        rect_ndc.y - corner.y * rect_ndc.w,
        0.0,
        1.0
    );
    return o;
}

float4 ps_main(VSOut i) : SV_Target {
    return cursor_tex.Sample(cursor_samp, i.uv);
}
)";

bool compile_shader(
    const char* entry,
    const char* target,
    Microsoft::WRL::ComPtr<ID3DBlob>& out,
    std::string& err
) {
    Microsoft::WRL::ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(
        kCursorShaderSource,
        sizeof(kCursorShaderSource) - 1,
        "twinscreen_cursor",
        nullptr,
        nullptr,
        entry,
        target,
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &out,
        &errors
    );
    if (FAILED(hr)) {
        err = std::format(
            "D3DCompile({}) failed: {}",
            entry,
            errors ? static_cast<const char*>(errors->GetBufferPointer()) : "unknown"
        );
        return false;
    }
    return true;
}

} // namespace

bool DxgiCapture::init(int output_index, std::string& error_out) {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        error_out = std::format("CreateDXGIFactory1 failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> target_adapter;
    Microsoft::WRL::ComPtr<IDXGIOutput> target_output;
    int current_idx = 0;

    for (UINT a = 0;; ++a) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        for (UINT o = 0;; ++o) {
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(output->GetDesc(&desc)) || !desc.AttachedToDesktop) {
                continue;
            }
            if (current_idx == output_index) {
                target_adapter = adapter;
                target_output = output;
                origin_x_ = desc.DesktopCoordinates.left;
                origin_y_ = desc.DesktopCoordinates.top;
                width_ = static_cast<uint16_t>(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
                height_ = static_cast<uint16_t>(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
                break;
            }
            ++current_idx;
        }
        if (target_output) break;
    }

    if (!target_output) {
        error_out = std::format("DXGI output index {} not found", output_index);
        return false;
    }

    hr = target_output.As(&output1_);
    if (FAILED(hr)) {
        error_out = std::format("QueryInterface IDXGIOutput1 failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }

    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D_FEATURE_LEVEL chosen_level = D3D_FEATURE_LEVEL_11_0;

    hr = D3D11CreateDevice(
        target_adapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        flags,
        levels,
        static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION,
        &device_,
        &chosen_level,
        &context_
    );
    if (FAILED(hr)) {
        error_out = std::format("D3D11CreateDevice failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }

    // Required when sharing ID3D11Device with Media Foundation hardware MFT and converter thread
    if (SUCCEEDED(device_.As(&multithread_))) {
        multithread_->SetMultithreadProtected(TRUE);
    }

    raise_gpu_priority();

    // Clean desktop texture (without cursor, prevents cursor trails when desktop is static)
    D3D11_TEXTURE2D_DESC raw_desc{};
    raw_desc.Width = width_;
    raw_desc.Height = height_;
    raw_desc.MipLevels = 1;
    raw_desc.ArraySize = 1;
    raw_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    raw_desc.SampleDesc.Count = 1;
    raw_desc.Usage = D3D11_USAGE_DEFAULT;
    raw_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    hr = device_->CreateTexture2D(&raw_desc, nullptr, &raw_desktop_tex_);
    if (FAILED(hr)) {
        error_out = std::format("CreateTexture2D (raw BGRA) failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }

    // Pure GPU render target texture (no GDI sync overhead)
    D3D11_TEXTURE2D_DESC tex_desc{};
    tex_desc.Width = width_;
    tex_desc.Height = height_;
    tex_desc.MipLevels = 1;
    tex_desc.ArraySize = 1;
    tex_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    tex_desc.SampleDesc.Count = 1;
    tex_desc.Usage = D3D11_USAGE_DEFAULT;
    tex_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    for (int i = 0; i < kFrameSlots; ++i) {
        hr = device_->CreateTexture2D(&tex_desc, nullptr, &frame_tex_[i]);
        if (FAILED(hr)) {
            error_out = std::format("CreateTexture2D (frame BGRA #{}) failed (0x{:08X})", i, static_cast<uint32_t>(hr));
            return false;
        }
        hr = device_->CreateRenderTargetView(frame_tex_[i].Get(), nullptr, &frame_rtv_[i]);
        if (FAILED(hr)) {
            error_out = std::format("CreateRenderTargetView (frame #{}) failed (0x{:08X})", i, static_cast<uint32_t>(hr));
            return false;
        }
    }

    if (!init_cursor_pipeline(error_out)) {
        return false;
    }

    return create_duplication(error_out);
}

bool DxgiCapture::init_cursor_pipeline(std::string& error_out) {
    Microsoft::WRL::ComPtr<ID3DBlob> vs_blob, ps_blob;
    if (!compile_shader("vs_main", "vs_5_0", vs_blob, error_out) ||
        !compile_shader("ps_main", "ps_5_0", ps_blob, error_out)) {
        return false;
    }

    HRESULT hr = device_->CreateVertexShader(
        vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &cursor_vs_);
    if (SUCCEEDED(hr)) {
        hr = device_->CreatePixelShader(
            ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &cursor_ps_);
    }
    if (FAILED(hr)) {
        error_out = std::format("Create cursor shaders failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = 16;
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device_->CreateBuffer(&cbd, nullptr, &cursor_cb_);
    if (FAILED(hr)) {
        error_out = "CreateBuffer (cursor_cb) failed";
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    hr = device_->CreateSamplerState(&sd, &cursor_sampler_);
    if (FAILED(hr)) {
        error_out = "CreateSamplerState (cursor) failed";
        return false;
    }

    // Premultiplied alpha blend
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = device_->CreateBlendState(&bd, &cursor_blend_);
    if (FAILED(hr)) {
        error_out = "CreateBlendState (cursor) failed";
        return false;
    }
    return true;
}

void DxgiCapture::raise_gpu_priority() {
    enum : int { kPriorityHigh = 4, kPriorityRealtime = 5 }; // D3DKMT_SCHEDULINGPRIORITYCLASS
    using SetPrioFn = LONG(APIENTRY*)(HANDLE, int);
    if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll")) {
        auto fn = reinterpret_cast<SetPrioFn>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass"));
        if (fn) {
            if (fn(GetCurrentProcess(), kPriorityRealtime) == 0) {
                gpu_priority_ = "realtime";
            } else if (fn(GetCurrentProcess(), kPriorityHigh) == 0) {
                gpu_priority_ = "high";
            }
        }
    }
    Microsoft::WRL::ComPtr<IDXGIDevice1> dxgi;
    if (SUCCEEDED(device_.As(&dxgi))) {
        if (SUCCEEDED(dxgi->SetGPUThreadPriority(7))) {
            gpu_priority_ += "+thread7";
        }
        dxgi->SetMaximumFrameLatency(1);
    }
    std::cout << std::format("[dxgi] GPU scheduling priority: {}\n", gpu_priority_);
}

bool DxgiCapture::create_duplication(std::string& error_out) {
    duplication_.Reset();
    DXGI_OUTPUT_DESC desc{};
    if (output1_ && SUCCEEDED(output1_->GetDesc(&desc))) {
        origin_x_ = desc.DesktopCoordinates.left;
        origin_y_ = desc.DesktopCoordinates.top;
        const uint16_t new_w = static_cast<uint16_t>(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
        const uint16_t new_h = static_cast<uint16_t>(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
        if (width_ != 0 && height_ != 0 && (new_w != width_ || new_h != height_)) {
            needs_reinit_ = true;
            error_out = std::format("Display resolution changed ({}x{} -> {}x{})", width_, height_, new_w, new_h);
            return false;
        }
    }
    const HRESULT hr = output1_->DuplicateOutput(device_.Get(), &duplication_);
    if (FAILED(hr)) {
        error_out = std::format("DuplicateOutput failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }
    return true;
}

int DxgiCapture::pick_back_slot() const noexcept {
    const int front = front_idx_.load(std::memory_order_acquire);
    const int locked = locked_slot_.load(std::memory_order_acquire);
    for (int step = 1; step <= kFrameSlots; ++step) {
        const int cand = (front + step) % kFrameSlots;
        if (cand != front && cand != locked) {
            return cand;
        }
    }
    return (front + 1) % kFrameSlots;
}

int DxgiCapture::acquire_read_slot(ID3D11Texture2D*& out_tex) noexcept {
    for (;;) {
        const int idx = front_idx_.load(std::memory_order_acquire);
        locked_slot_.store(idx, std::memory_order_seq_cst);
        if (front_idx_.load(std::memory_order_seq_cst) == idx) {
            out_tex = frame_tex_[idx].Get();
            return idx;
        }
    }
}

void DxgiCapture::release_read_slot() noexcept {
    locked_slot_.store(-1, std::memory_order_release);
}

void DxgiCapture::upload_cursor_texture(HCURSOR cursor) {
    cursor_tex_.Reset();
    cursor_srv_.Reset();
    cursor_w_ = 0;
    cursor_h_ = 0;
    if (!cursor) return;

    cached_hot_x_ = 0;
    cached_hot_y_ = 0;
    ICONINFO ii{};
    int w = GetSystemMetrics(SM_CXCURSOR);
    int h = GetSystemMetrics(SM_CYCURSOR);
    if (GetIconInfo(cursor, &ii)) {
        cached_hot_x_ = static_cast<int>(ii.xHotspot);
        cached_hot_y_ = static_cast<int>(ii.yHotspot);
        BITMAP bm{};
        if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm)) {
            w = bm.bmWidth;
            h = bm.bmHeight;
        } else if (ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(bm), &bm)) {
            w = bm.bmWidth;
            h = std::max<int>(1, bm.bmHeight / 2);
        }
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
    }
    if (w <= 0 || h <= 0) return;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screen_dc = GetDC(nullptr);
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    void* bits_black = nullptr;
    void* bits_white = nullptr;
    HBITMAP dib_black = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits_black, nullptr, 0);
    HBITMAP dib_white = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits_white, nullptr, 0);

    if (!dib_black || !dib_white || !bits_black || !bits_white) {
        if (dib_black) DeleteObject(dib_black);
        if (dib_white) DeleteObject(dib_white);
        DeleteDC(mem_dc);
        ReleaseDC(nullptr, screen_dc);
        return;
    }

    const size_t px_count = static_cast<size_t>(w) * static_cast<size_t>(h);
    std::memset(bits_black, 0x00, px_count * 4);
    HGDIOBJ old = SelectObject(mem_dc, dib_black);
    DrawIconEx(mem_dc, 0, 0, cursor, w, h, 0, nullptr, DI_NORMAL);

    std::memset(bits_white, 0xFF, px_count * 4);
    SelectObject(mem_dc, dib_white);
    DrawIconEx(mem_dc, 0, 0, cursor, w, h, 0, nullptr, DI_NORMAL);

    SelectObject(mem_dc, old);

    // Recover exact premultiplied alpha from black vs white background pass
    std::vector<uint8_t> bgra(px_count * 4);
    const auto* pb = static_cast<const uint8_t*>(bits_black);
    const auto* pw = static_cast<const uint8_t*>(bits_white);
    for (size_t i = 0; i < px_count; ++i) {
        const size_t o = i * 4;
        const int diff_b = static_cast<int>(pw[o + 0]) - static_cast<int>(pb[o + 0]);
        const int diff_g = static_cast<int>(pw[o + 1]) - static_cast<int>(pb[o + 1]);
        const int diff_r = static_cast<int>(pw[o + 2]) - static_cast<int>(pb[o + 2]);
        const int diff = std::clamp((diff_b + diff_g + diff_r) / 3, 0, 255);
        const uint8_t alpha = static_cast<uint8_t>(255 - diff);

        // If monochrome XOR inverted white & black (diff < 0), draw dark high-contrast edge so I-beam stays visible on white backgrounds
        if (diff_b < 0 || diff_g < 0 || diff_r < 0) {
            bgra[o + 0] = 24;
            bgra[o + 1] = 24;
            bgra[o + 2] = 24;
            bgra[o + 3] = 255;
        } else {
            bgra[o + 0] = pb[o + 0];
            bgra[o + 1] = pb[o + 1];
            bgra[o + 2] = pb[o + 2];
            bgra[o + 3] = alpha;
        }
    }

    DeleteObject(dib_black);
    DeleteObject(dib_white);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w);
    td.Height = static_cast<UINT>(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init_data{};
    init_data.pSysMem = bgra.data();
    init_data.SysMemPitch = static_cast<UINT>(w * 4);

    if (SUCCEEDED(device_->CreateTexture2D(&td, &init_data, &cursor_tex_)) &&
        SUCCEEDED(device_->CreateShaderResourceView(cursor_tex_.Get(), nullptr, &cursor_srv_))) {
        cursor_w_ = w;
        cursor_h_ = h;
    }
}

bool DxgiCapture::poll_cursor_changed() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    const bool has_cursor = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0 && ci.hCursor != nullptr;

    int32_t local_x = 0;
    int32_t local_y = 0;
    bool now_visible = false;
    if (has_cursor) {
        local_x = ci.ptScreenPos.x - origin_x_;
        local_y = ci.ptScreenPos.y - origin_y_;
        const int margin = std::max(64, std::max(cursor_w_, cursor_h_));
        now_visible = (local_x >= -margin && local_y >= -margin &&
                       local_x < width_ + margin && local_y < height_ + margin);
    }

    bool changed = (now_visible != cursor_visible_);
    if (now_visible) {
        if (ci.hCursor != cached_cursor_) {
            cached_cursor_ = ci.hCursor;
            upload_cursor_texture(ci.hCursor);
            changed = true;
        }
        if (local_x != cursor_x_ || local_y != cursor_y_) {
            changed = true;
        }
    }

    cursor_visible_ = now_visible;
    cursor_x_ = local_x;
    cursor_y_ = local_y;
    return changed;
}

void DxgiCapture::composite_cursor() {
    struct ContextLock {
        ID3D11Multithread* mt = nullptr;
        explicit ContextLock(ID3D11Multithread* m) : mt(m) {
            if (mt) mt->Enter();
        }
        ~ContextLock() {
            if (mt) mt->Leave();
        }
    } ctx_lock(multithread_.Get());

    const int back_idx = pick_back_slot();
    context_->CopyResource(frame_tex_[back_idx].Get(), raw_desktop_tex_.Get());

    if (!cursor_visible_ || !cursor_srv_ || cursor_w_ <= 0 || cursor_h_ <= 0) {
        context_->Flush();
        front_idx_.store(back_idx, std::memory_order_release);
        return;
    }

    const float px = static_cast<float>(cursor_x_ - cached_hot_x_);
    const float py = static_cast<float>(cursor_y_ - cached_hot_y_);
    const float ndc_x = (px / static_cast<float>(width_)) * 2.0f - 1.0f;
    const float ndc_y = 1.0f - (py / static_cast<float>(height_)) * 2.0f;
    const float ndc_w = (static_cast<float>(cursor_w_) / static_cast<float>(width_)) * 2.0f;
    const float ndc_h = (static_cast<float>(cursor_h_) / static_cast<float>(height_)) * 2.0f;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context_->Map(cursor_cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        const float vals[4] = {ndc_x, ndc_y, ndc_w, ndc_h};
        std::memcpy(mapped.pData, vals, sizeof(vals));
        context_->Unmap(cursor_cb_.Get(), 0);
    }

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(width_);
    vp.Height = static_cast<float>(height_);
    vp.MaxDepth = 1.0f;

    ID3D11RenderTargetView* rtv = frame_rtv_[back_idx].Get();
    ID3D11Buffer* cb = cursor_cb_.Get();
    ID3D11ShaderResourceView* srv = cursor_srv_.Get();
    ID3D11SamplerState* samp = cursor_sampler_.Get();
    const float blend_factor[4] = {0, 0, 0, 0};

    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context_->RSSetViewports(1, &vp);
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->OMSetBlendState(cursor_blend_.Get(), blend_factor, 0xFFFFFFFF);
    context_->VSSetShader(cursor_vs_.Get(), nullptr, 0);
    context_->VSSetConstantBuffers(0, 1, &cb);
    context_->PSSetShader(cursor_ps_.Get(), nullptr, 0);
    context_->PSSetShaderResources(0, 1, &srv);
    context_->PSSetSamplers(0, 1, &samp);
    context_->Draw(4, 0);

    ID3D11ShaderResourceView* null_srv = nullptr;
    ID3D11RenderTargetView* null_rtv = nullptr;
    context_->PSSetShaderResources(0, 1, &null_srv);
    context_->OMSetRenderTargets(1, &null_rtv, nullptr);
    context_->OMSetBlendState(nullptr, blend_factor, 0xFFFFFFFF);
    context_->Flush();
    front_idx_.store(back_idx, std::memory_order_release);
}

bool DxgiCapture::acquire_frame(uint32_t timeout_ms, bool& is_new_frame) {
    is_new_frame = false;
    if (!duplication_) {
        std::string err;
        if (!create_duplication(err)) {
            return false;
        }
    }

    DXGI_OUTDUPL_FRAME_INFO frame_info{};
    Microsoft::WRL::ComPtr<IDXGIResource> desktop_res;
    HRESULT hr = duplication_->AcquireNextFrame(timeout_ms, &frame_info, &desktop_res);

    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        if (!has_valid_frame_) {
            return false;
        }
        if (poll_cursor_changed()) {
            if (raw_dirty_) {
                if (multithread_) multithread_->Enter();
                context_->CopyResource(
                    raw_desktop_tex_.Get(),
                    frame_tex_[front_idx_.load(std::memory_order_relaxed)].Get());
                if (multithread_) multithread_->Leave();
                raw_dirty_ = false;
            }
            composite_cursor();
            is_new_frame = true;
        }
        return true;
    }

    // Mover el monitor puede cortar la captura con un cuadro tomado: ahí Windows no dice ACCESS_LOST sino
    // INVALID_CALL, y lo repite para siempre. Con cualquier error se vuelve a abrir.
    if (FAILED(hr)) {
        std::cerr << std::format("[dxgi] Desktop duplication lost (0x{:08X}), recreating...\n", static_cast<uint32_t>(hr));
        std::string err;
        if (!create_duplication(err)) {
            std::cerr << "[dxgi] Recreate failed: " << err << "\n";
            // Placa reiniciada: con este dispositivo ya no se puede, hay que armar la sesión de nuevo.
            if (FAILED(device_->GetDeviceRemovedReason())) needs_reinit_ = true;
            return false;
        }
        if (has_valid_frame_ && poll_cursor_changed()) {
            if (raw_dirty_) {
                if (multithread_) multithread_->Enter();
                context_->CopyResource(
                    raw_desktop_tex_.Get(),
                    frame_tex_[front_idx_.load(std::memory_order_relaxed)].Get());
                if (multithread_) multithread_->Leave();
                raw_dirty_ = false;
            }
            composite_cursor();
            is_new_frame = true;
        }
        return has_valid_frame_;
    }

    bool desktop_updated = (frame_info.LastPresentTime.QuadPart != 0) || !has_valid_frame_;
    if (desktop_updated && has_valid_frame_ && frame_info.TotalMetadataBufferSize > 0) {
        if (meta_buf_.size() < frame_info.TotalMetadataBufferSize) {
            meta_buf_.resize(frame_info.TotalMetadataBufferSize);
        }
        UINT move_bytes = 0;
        UINT dirty_bytes = 0;
        const HRESULT move_hr = duplication_->GetFrameMoveRects(
            static_cast<UINT>(meta_buf_.size()),
            reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(meta_buf_.data()),
            &move_bytes);
        const HRESULT dirty_hr = duplication_->GetFrameDirtyRects(
            static_cast<UINT>(meta_buf_.size()),
            reinterpret_cast<RECT*>(meta_buf_.data()),
            &dirty_bytes);
        if (SUCCEEDED(move_hr) && SUCCEEDED(dirty_hr) && move_bytes == 0 && dirty_bytes == 0) {
            desktop_updated = false;
        }
    }

    const bool cursor_changed = poll_cursor_changed();
    if (desktop_updated && desktop_res) {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> acquired_tex;
        if (SUCCEEDED(desktop_res.As(&acquired_tex))) {
            if (!cursor_visible_) {
                const int back_idx = pick_back_slot();
                if (multithread_) multithread_->Enter();
                context_->CopyResource(frame_tex_[back_idx].Get(), acquired_tex.Get());
                context_->Flush();
                if (multithread_) multithread_->Leave();
                front_idx_.store(back_idx, std::memory_order_release);
                raw_dirty_ = true;
                has_valid_frame_ = true;
                duplication_->ReleaseFrame();
                is_new_frame = true;
                return true;
            }
            if (multithread_) multithread_->Enter();
            context_->CopyResource(raw_desktop_tex_.Get(), acquired_tex.Get());
            if (multithread_) multithread_->Leave();
            raw_dirty_ = false;
            has_valid_frame_ = true;
        }
    }

    duplication_->ReleaseFrame();
    if (has_valid_frame_ && (desktop_updated || cursor_changed)) {
        if (raw_dirty_) {
            if (multithread_) multithread_->Enter();
            context_->CopyResource(
                raw_desktop_tex_.Get(),
                frame_tex_[front_idx_.load(std::memory_order_relaxed)].Get());
            if (multithread_) multithread_->Leave();
            raw_dirty_ = false;
        }
        composite_cursor();
        is_new_frame = true;
    }
    return has_valid_frame_;
}

} // namespace twinscreen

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

struct CursorShape {
    int width = 0;
    int height = 0;
    int hot_x = 0;
    int hot_y = 0;
};

CursorShape cursor_shape(HCURSOR cursor) {
    CursorShape shape{GetSystemMetrics(SM_CXCURSOR), GetSystemMetrics(SM_CYCURSOR)};
    ICONINFO info{};
    if (!GetIconInfo(cursor, &info)) return shape;
    shape.hot_x = static_cast<int>(info.xHotspot);
    shape.hot_y = static_cast<int>(info.yHotspot);
    BITMAP bm{};
    if (info.hbmColor && GetObjectW(info.hbmColor, sizeof(bm), &bm)) {
        shape.width = bm.bmWidth;
        shape.height = bm.bmHeight;
    } else if (info.hbmMask && GetObjectW(info.hbmMask, sizeof(bm), &bm)) {
        shape.width = bm.bmWidth;
        shape.height = std::max<int>(1, bm.bmHeight / 2); // the two masks, one above the other
    }
    if (info.hbmColor) DeleteObject(info.hbmColor);
    if (info.hbmMask) DeleteObject(info.hbmMask);
    return shape;
}

// The cursor as Windows draws it over a plain background. Empty if it could not be drawn.
std::vector<uint8_t> draw_cursor_over(HCURSOR cursor, int w, int h, uint8_t background) {
    std::vector<uint8_t> pixels;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    HDC dc = CreateCompatibleDC(nullptr);
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib && bits) {
        const size_t size = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
        std::memset(bits, background, size);
        HGDIOBJ old = SelectObject(dc, dib);
        DrawIconEx(dc, 0, 0, cursor, w, h, 0, nullptr, DI_NORMAL);
        GdiFlush();
        const auto* px = static_cast<const uint8_t*>(bits);
        pixels.assign(px, px + size);
        SelectObject(dc, old);
    }
    if (dib) DeleteObject(dib);
    DeleteDC(dc);
    return pixels;
}

// Windows does not say how transparent each pixel is: it comes out of how much it changes from black to white.
std::vector<uint8_t> draw_cursor(HCURSOR cursor, int w, int h) {
    if (w <= 0 || h <= 0) return {};
    std::vector<uint8_t> bgra = draw_cursor_over(cursor, w, h, 0x00);
    const std::vector<uint8_t> white = draw_cursor_over(cursor, w, h, 0xFF);
    if (bgra.size() != white.size()) return {};
    for (size_t o = 0; o + 3 < bgra.size(); o += 4) {
        const int b = white[o] - bgra[o];
        const int g = white[o + 1] - bgra[o + 1];
        const int r = white[o + 2] - bgra[o + 2];
        if (b < 0 || g < 0 || r < 0) {
            // It inverts what is below (the text cursor): a dark one is seen over white pages.
            bgra[o] = bgra[o + 1] = bgra[o + 2] = 24;
            bgra[o + 3] = 255;
        } else {
            bgra[o + 3] = static_cast<uint8_t>(255 - std::clamp((b + g + r) / 3, 0, 255));
        }
    }
    return bgra;
}

} // namespace

bool DxgiCapture::init(int output_index, std::string& error_out) {
    const auto adapter = find_output(output_index, error_out);
    return adapter && create_device(adapter.Get(), error_out) && create_textures(error_out) &&
           init_cursor_pipeline(error_out) && create_duplication(error_out);
}

// Keeps the output to capture and returns the graphics card it hangs from.
Microsoft::WRL::ComPtr<IDXGIAdapter1> DxgiCapture::find_output(int output_index, std::string& error_out) {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        error_out = std::format("CreateDXGIFactory1 failed (0x{:08X})", static_cast<uint32_t>(hr));
        return nullptr;
    }
    int index = 0;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(output->GetDesc(&desc)) || !desc.AttachedToDesktop || index++ != output_index) continue;
            const RECT& area = desc.DesktopCoordinates;
            origin_x_ = area.left;
            origin_y_ = area.top;
            width_ = static_cast<uint16_t>(area.right - area.left);
            height_ = static_cast<uint16_t>(area.bottom - area.top);
            hr = output.As(&output1_);
            if (SUCCEEDED(hr)) return adapter;
            error_out = std::format("QueryInterface IDXGIOutput1 failed (0x{:08X})", static_cast<uint32_t>(hr));
            return nullptr;
        }
    }
    error_out = std::format("DXGI output index {} not found", output_index);
    return nullptr;
}

bool DxgiCapture::create_device(IDXGIAdapter1* adapter, std::string& error_out) {
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels,
                                         static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &device_, nullptr, &context_);
    if (FAILED(hr)) {
        error_out = std::format("D3D11CreateDevice failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }
    // Required when sharing ID3D11Device with Media Foundation hardware MFT and converter thread
    if (SUCCEEDED(device_.As(&multithread_))) multithread_->SetMultithreadProtected(TRUE);
    raise_gpu_priority();
    return true;
}

bool DxgiCapture::create_textures(std::string& error_out) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width_;
    desc.Height = height_;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    // The desktop without the cursor, so it leaves no trail when nothing else moves.
    HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &raw_desktop_tex_);
    // The frames to send, with the cursor drawn by the GPU.
    desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
    for (int i = 0; i < kFrameSlots && SUCCEEDED(hr); ++i) {
        hr = device_->CreateTexture2D(&desc, nullptr, &frame_tex_[i]);
        if (SUCCEEDED(hr)) hr = device_->CreateRenderTargetView(frame_tex_[i].Get(), nullptr, &frame_rtv_[i]);
    }
    if (FAILED(hr)) error_out = std::format("Creating the capture textures failed (0x{:08X})", static_cast<uint32_t>(hr));
    return SUCCEEDED(hr);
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
        // Windows entrega la imagen sin girar: copiarla así mandaría un cuadro negro o de costado.
        if (desc.Rotation != DXGI_MODE_ROTATION_IDENTITY && desc.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
            needs_reinit_ = true;
            error_out = kRotatedMonitor;
            return false;
        }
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
    return (front_idx_ + 1) % kFrameSlots;
}

// El escritorio sin cursor, cuando el último cuadro se copió directo al que se transmite.
void DxgiCapture::sync_raw() {
    if (!raw_dirty_) return;
    if (multithread_) multithread_->Enter();
    context_->CopyResource(raw_desktop_tex_.Get(), frame_texture());
    if (multithread_) multithread_->Leave();
    raw_dirty_ = false;
}

void DxgiCapture::upload_cursor_texture(HCURSOR cursor) {
    cursor_tex_.Reset();
    cursor_srv_.Reset();
    cursor_w_ = 0;
    cursor_h_ = 0;
    if (!cursor) return;

    const CursorShape shape = cursor_shape(cursor);
    cached_hot_x_ = shape.hot_x;
    cached_hot_y_ = shape.hot_y;
    const std::vector<uint8_t> bgra = draw_cursor(cursor, shape.width, shape.height);
    if (bgra.empty()) return;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(shape.width);
    td.Height = static_cast<UINT>(shape.height);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init_data{};
    init_data.pSysMem = bgra.data();
    init_data.SysMemPitch = static_cast<UINT>(shape.width * 4);

    if (SUCCEEDED(device_->CreateTexture2D(&td, &init_data, &cursor_tex_)) &&
        SUCCEEDED(device_->CreateShaderResourceView(cursor_tex_.Get(), nullptr, &cursor_srv_))) {
        cursor_w_ = shape.width;
        cursor_h_ = shape.height;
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
        front_idx_ = back_idx;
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
    front_idx_ = back_idx;
}

bool DxgiCapture::acquire_frame(uint32_t timeout_ms, bool& is_new_frame) {
    is_new_frame = false;
    if (!duplication_) {
        std::string err;
        if (!create_duplication(err)) {
            if (FAILED(device_->GetDeviceRemovedReason())) needs_reinit_ = true;
            // PC bloqueada o aviso de administrador: no hay escritorio que capturar por un rato.
            if (!needs_reinit_) Sleep(100);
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
            sync_raw();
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
            sync_raw();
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
                front_idx_ = back_idx;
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
        sync_raw();
        composite_cursor();
        is_new_frame = true;
    }
    return has_valid_frame_;
}

} // namespace twinscreen

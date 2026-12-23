#include "preview_capture.hpp"

#include <unknwn.h>
#include <dxgi.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <vector>

namespace twinscreen {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgdx = winrt::Windows::Graphics::DirectX;
namespace wd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

namespace {
constexpr auto kPixelFormat = wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized;
constexpr int kPoolBuffers = 2;
} // namespace

struct MonitorPreview::Impl {
    ID3D11Device* device = nullptr;
    HMONITOR mon = nullptr;
    wd3d::IDirect3DDevice rt_device{nullptr};
    wgc::GraphicsCaptureItem item{nullptr};
    wgc::Direct3D11CaptureFramePool pool{nullptr};
    wgc::GraphicsCaptureSession session{nullptr};
    winrt::Windows::Graphics::SizeInt32 pool_size{};
    // Never closed (one per process): a late FrameArrived may still signal it after stop().
    HANDLE frame_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* full_view = nullptr;  // all mips, for GenerateMips
    std::vector<ID3D11ShaderResourceView*> level_views; // one view per mip level
    int w = 0;
    int h = 0;

    void release_texture() {
        for (auto* v : level_views) v->Release();
        level_views.clear();
        if (full_view) full_view->Release();
        if (tex) tex->Release();
        full_view = nullptr;
        tex = nullptr;
        w = h = 0;
    }

    bool ensure_texture(int width, int height) {
        if (tex && width == w && height == h) return true;
        release_texture();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(width);
        td.Height = static_cast<UINT>(height);
        td.MipLevels = 0; // full chain
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &tex))) return false;
        tex->GetDesc(&td);
        if (FAILED(device->CreateShaderResourceView(tex, nullptr, &full_view))) {
            release_texture();
            return false;
        }
        for (UINT i = 0; i < td.MipLevels; ++i) {
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            vd.Format = td.Format;
            vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MostDetailedMip = i;
            vd.Texture2D.MipLevels = 1;
            ID3D11ShaderResourceView* v = nullptr;
            if (FAILED(device->CreateShaderResourceView(tex, &vd, &v))) break;
            level_views.push_back(v);
        }
        w = width;
        h = height;
        return !level_views.empty();
    }
};

MonitorPreview::MonitorPreview() : impl_(std::make_unique<Impl>()) {}

MonitorPreview::~MonitorPreview() {
    stop();
}

bool MonitorPreview::supported() {
    try {
        return wgc::GraphicsCaptureSession::IsSupported();
    } catch (...) {
        return false;
    }
}

bool MonitorPreview::start(ID3D11Device* device, HMONITOR monitor, std::string& err) {
    stop();
    if (!device || !monitor) {
        err = "sin dispositivo o monitor";
        return false;
    }
    try {
        impl_->device = device;
        impl_->device->AddRef();
        impl_->mon = monitor;

        winrt::com_ptr<IDXGIDevice> dxgi;
        winrt::check_hresult(device->QueryInterface(IID_PPV_ARGS(dxgi.put())));
        winrt::com_ptr<::IInspectable> inspectable;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), inspectable.put()));
        impl_->rt_device = inspectable.as<wd3d::IDirect3DDevice>();

        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(interop->CreateForMonitor(monitor, winrt::guid_of<wgc::GraphicsCaptureItem>(),
                                                       winrt::put_abi(impl_->item)));
        impl_->pool_size = impl_->item.Size();
        impl_->pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(impl_->rt_device, kPixelFormat,
                                                                          kPoolBuffers, impl_->pool_size);
        // Windows only sends a frame when something on that monitor changed: the window sleeps until then.
        impl_->pool.FrameArrived([event = impl_->frame_event](const auto&, const auto&) { SetEvent(event); });
        impl_->session = impl_->pool.CreateCaptureSession(impl_->item);
        try {
            impl_->session.IsCursorCaptureEnabled(true);
        } catch (...) {
        }
        try {
            // No yellow capture frame on the tablet (Windows 11).
            impl_->session.IsBorderRequired(false);
        } catch (...) {
        }
        try {
            // ~30 fps is plenty for a thumbnail (Windows 11 24H2+).
            impl_->session.MinUpdateInterval(
                std::chrono::duration_cast<winrt::Windows::Foundation::TimeSpan>(std::chrono::milliseconds(33)));
        } catch (...) {
        }
        impl_->session.StartCapture();
        return true;
    } catch (const winrt::hresult_error& e) {
        err = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        err = e.what();
    }
    stop();
    return false;
}

void MonitorPreview::stop() {
    try {
        if (impl_->session) impl_->session.Close();
        if (impl_->pool) impl_->pool.Close();
    } catch (...) {
    }
    impl_->session = nullptr;
    impl_->pool = nullptr;
    impl_->item = nullptr;
    impl_->rt_device = nullptr;
    impl_->release_texture();
    if (impl_->device) impl_->device->Release();
    impl_->device = nullptr;
    impl_->mon = nullptr;
}

HANDLE MonitorPreview::frame_event() const {
    return impl_->frame_event;
}

bool MonitorPreview::running() const {
    return static_cast<bool>(impl_->session);
}

HMONITOR MonitorPreview::monitor() const {
    return impl_->mon;
}

bool MonitorPreview::update(ID3D11DeviceContext* ctx) {
    if (!impl_->pool || !ctx) return false;
    try {
        wgc::Direct3D11CaptureFrame latest{nullptr};
        for (;;) {
            auto f = impl_->pool.TryGetNextFrame();
            if (!f) break;
            latest = f; // older frames go back to the pool
        }
        if (!latest) return false;

        const auto cs = latest.ContentSize();
        if (cs.Width <= 0 || cs.Height <= 0) return false;
        if (cs.Width != impl_->pool_size.Width || cs.Height != impl_->pool_size.Height) {
            impl_->pool_size = cs;
            impl_->pool.Recreate(impl_->rt_device, kPixelFormat, kPoolBuffers, cs);
        }

        auto access = latest.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        winrt::com_ptr<ID3D11Texture2D> src;
        winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(src.put())));
        D3D11_TEXTURE2D_DESC sd{};
        src->GetDesc(&sd);
        const int w = std::min<int>(cs.Width, static_cast<int>(sd.Width));
        const int h = std::min<int>(cs.Height, static_cast<int>(sd.Height));
        if (!impl_->ensure_texture(w, h)) return false;
        const D3D11_BOX box{0, 0, 0, static_cast<UINT>(w), static_cast<UINT>(h), 1};
        ctx->CopySubresourceRegion(impl_->tex, 0, 0, 0, 0, src.get(), 0, &box);
        ctx->GenerateMips(impl_->full_view);
        return true;
    } catch (const winrt::hresult_error& e) {
        std::cout << "[preview] " << winrt::to_string(e.message()) << "\n";
        stop();
        return false;
    }
}

ID3D11ShaderResourceView* MonitorPreview::view_for_width(float display_w) const {
    if (impl_->level_views.empty() || display_w <= 1.0f) return nullptr;
    // Sample the smallest level that is still at least as wide as the drawn picture, so the
    // bilinear filter never shrinks more than 2x (mips already did the averaging).
    const float ratio = static_cast<float>(impl_->w) / display_w;
    int level = ratio > 1.0f ? static_cast<int>(std::floor(std::log2(ratio))) : 0;
    level = std::clamp(level, 0, static_cast<int>(impl_->level_views.size()) - 1);
    return impl_->level_views[static_cast<size_t>(level)];
}

int MonitorPreview::width() const {
    return impl_->w;
}

int MonitorPreview::height() const {
    return impl_->h;
}

HMONITOR monitor_from_device_name(const std::string& device_name) {
    struct Ctx {
        const std::string* name;
        HMONITOR found;
    } ctx{&device_name, nullptr};
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR m, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            MONITORINFOEXA mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoA(m, &mi) && *c->name == mi.szDevice) {
                c->found = m;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

} // namespace twinscreen

#include "gui.hpp"

#include "adb.hpp"
#include "app_paths.hpp"
#include "display_manager.hpp"
#include "host_server.hpp"
#include "log_sink.hpp"
#include "process_util.hpp"
#include "system_setup.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <d3d11.h>

#include "imgui.h"
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace twinscreen {

namespace {

using Clock = std::chrono::steady_clock;
constexpr wchar_t kWindowClass[] = L"TwinScreenHostWindow";

// ---------------------------------------------------------------------------------------------
// Settings (%LOCALAPPDATA%\TwinScreen\settings.ini)
// ---------------------------------------------------------------------------------------------
struct Settings {
    int fps = 60;
    int bitrate_mbps = 20;
    int encoder = 0;     // 0 auto, 1 AMF, 2 Media Foundation
    int display = -1;    // -1 auto (virtual monitor)
    bool keep_hdr = false;
    bool auto_usb = true;  // open the app on the tablet when it is plugged in
    bool autostart = true; // start the server when the window opens
    int theme = 0;         // 0 auto (Windows), 1 dark, 2 light
};

bool system_prefers_dark() {
    DWORD val = 1;
    DWORD sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val == 0;
    }
    return true;
}

std::filesystem::path settings_path() {
    return app_data_dir() / "settings.ini";
}

Settings load_settings() {
    Settings s;
    std::ifstream f(settings_path());
    std::string line;
    while (std::getline(f, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        int v = 0;
        try {
            v = std::stoi(line.substr(eq + 1));
        } catch (...) {
            continue;
        }
        if (k == "fps") s.fps = (v == 30) ? 30 : (v >= 90 ? 90 : 60);
        else if (k == "bitrate_mbps") s.bitrate_mbps = std::clamp(v, 2, 80);
        else if (k == "encoder") s.encoder = std::clamp(v, 0, 2);
        else if (k == "display") s.display = std::max(-1, v);
        else if (k == "keep_hdr") s.keep_hdr = v != 0;
        else if (k == "auto_usb") s.auto_usb = v != 0;
        else if (k == "autostart") s.autostart = v != 0;
        else if (k == "theme") s.theme = std::clamp(v, 0, 2);
    }
    return s;
}

void save_settings(const Settings& s) {
    std::ofstream f(settings_path(), std::ios::trunc);
    f << "fps=" << s.fps << "\nbitrate_mbps=" << s.bitrate_mbps << "\nencoder=" << s.encoder
      << "\ndisplay=" << s.display << "\nkeep_hdr=" << (s.keep_hdr ? 1 : 0)
      << "\nauto_usb=" << (s.auto_usb ? 1 : 0) << "\nautostart=" << (s.autostart ? 1 : 0)
      << "\ntheme=" << s.theme << "\n";
}

HostConfig to_config(const Settings& s) {
    HostConfig c;
    c.fps = static_cast<uint16_t>(s.fps);
    c.bitrate_bps = static_cast<uint32_t>(s.bitrate_mbps) * 1'000'000u;
    c.encoder = s.encoder == 1 ? EncoderBackend::Amf
              : s.encoder == 2 ? EncoderBackend::MediaFoundation
                               : EncoderBackend::Auto;
    if (s.display >= 0) c.requested_display = s.display;
    c.keep_hdr = s.keep_hdr;
    return c;
}

std::vector<std::string> local_ipv4_addresses() {
    std::vector<std::string> out;
    ULONG size = 16 * 1024;
    std::vector<uint8_t> buf(size);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &size) == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    }
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &size) != NO_ERROR) return out;
    for (auto* a = addrs; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK ||
            a->IfType == IF_TYPE_TUNNEL) {
            continue;
        }
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            char ip[INET_ADDRSTRLEN]{};
            const auto* sin = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
            inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
            if (std::string_view(ip).starts_with("169.254.")) continue;
            out.emplace_back(ip);
        }
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Background state shared between the UI thread and the worker threads
// ---------------------------------------------------------------------------------------------
struct Shared {
    std::mutex mtx;
    std::condition_variable cv;
    bool quit = false;
    bool watch_now = false;

    std::optional<std::filesystem::path> adb_path;
    std::vector<AdbDevice> devices;
    std::map<std::string, bool> app_installed;
    std::set<std::string> prepared; // USB devices with tunnel + app launched for this server run
    bool server_running = false;
    bool auto_usb = true;

    VirtualDisplayStatus vdd;
    std::optional<bool> firewall_ok;

    std::string busy;          // label of the running task ("" = idle)
    std::deque<std::function<void()>> tasks;

    std::string notice;
    bool notice_error = false;
    Clock::time_point notice_at{};

    void set_notice(std::string text, bool error) {
        std::lock_guard lock(mtx);
        notice = std::move(text);
        notice_error = error;
        notice_at = Clock::now();
        std::cout << (error ? "[gui] ERROR: " : "[gui] ") << notice << "\n";
    }
};

// Polls adb and the virtual display every ~1.5 s; prepares newly plugged USB tablets.
void watcher_loop(Shared& sh) {
    std::optional<Adb> adb;
    if (auto p = Adb::find()) adb.emplace(*p);
    {
        std::lock_guard lock(sh.mtx);
        sh.adb_path = adb ? std::optional(adb->path()) : std::nullopt;
    }
    const bool fw = firewall_rules_present();
    {
        std::lock_guard lock(sh.mtx);
        sh.firewall_ok = fw;
    }
    for (;;) {
        auto vdd = query_virtual_display();
        std::vector<AdbDevice> devs;
        if (adb) devs = adb->devices();

        bool running = false, auto_usb = false;
        std::map<std::string, bool> installed;
        std::set<std::string> prepared;
        {
            std::lock_guard lock(sh.mtx);
            sh.vdd = std::move(vdd);
            running = sh.server_running;
            auto_usb = sh.auto_usb;
            installed = sh.app_installed;
            // Forget devices that were unplugged so they are prepared again when they come back.
            for (auto it = sh.prepared.begin(); it != sh.prepared.end();) {
                const bool present = std::any_of(devs.begin(), devs.end(), [&](const AdbDevice& d) {
                    return d.serial == *it && d.state == "device";
                });
                it = present ? std::next(it) : sh.prepared.erase(it);
            }
            prepared = sh.prepared;
        }

        for (const auto& d : devs) {
            if (!d.usb || d.state != "device") continue;
            if (!installed.contains(d.serial)) {
                installed[d.serial] = adb->app_installed(d.serial);
                std::lock_guard lock(sh.mtx);
                sh.app_installed[d.serial] = installed[d.serial];
            }
            if (running && auto_usb && !prepared.contains(d.serial) && installed[d.serial]) {
                std::string err;
                const bool ok = adb->reverse(d.serial, kDefaultStreamPort, err) &&
                                adb->launch_app(d.serial, kDefaultStreamPort, err);
                {
                    std::lock_guard lock(sh.mtx);
                    sh.prepared.insert(d.serial); // once per plug-in, even on error (no retry storm)
                }
                sh.set_notice(ok ? std::format("Tablet USB lista ({}): app abierta.", d.model.empty() ? d.serial : d.model)
                                 : "No se pudo abrir la app por USB: " + err,
                              !ok);
            }
        }
        {
            std::lock_guard lock(sh.mtx);
            sh.devices = std::move(devs);
        }

        std::unique_lock lock(sh.mtx);
        sh.cv.wait_for(lock, std::chrono::milliseconds(1500), [&] { return sh.quit || sh.watch_now; });
        if (sh.quit) return;
        sh.watch_now = false;
    }
}

// Runs user-triggered actions (install, UAC setup, resolution change) one at a time.
void task_loop(Shared& sh) {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock lock(sh.mtx);
            sh.cv.wait(lock, [&] { return sh.quit || !sh.tasks.empty(); });
            if (sh.quit) return;
            task = std::move(sh.tasks.front());
            sh.tasks.pop_front();
        }
        try {
            task();
        } catch (const std::exception& ex) {
            sh.set_notice(std::string("Error: ") + ex.what(), true);
        }
        {
            std::lock_guard lock(sh.mtx);
            if (sh.tasks.empty()) sh.busy.clear();
            sh.watch_now = true;
        }
        sh.cv.notify_all();
    }
}

// ---------------------------------------------------------------------------------------------
// Look & feel — Linear Graphite + Cobalt (Dark & Light)
// ---------------------------------------------------------------------------------------------
constexpr ImVec4 rgb(int r, int g, int b, float a = 1.0f) { return ImVec4(r / 255.f, g / 255.f, b / 255.f, a); }

struct Palette {
    bool is_dark;
    ImVec4 canvas;
    ImVec4 surface;
    ImVec4 well;
    ImVec4 surface_hi;
    ImVec4 border;
    ImVec4 text;
    ImVec4 muted;
    ImVec4 accent;
    ImVec4 accent_hi;
    ImVec4 accent_soft;
    ImVec4 on_accent;
    ImVec4 ok;
    ImVec4 ok_soft;
    ImVec4 warn;
    ImVec4 danger;
    ImVec4 danger_dk;
    ImVec4 dot;
    COLORREF caption_ref;
};

constexpr Palette dark_palette() {
    return {
        true,
        rgb(10, 11, 13),          // #0A0B0D canvas
        rgb(20, 21, 24),          // #141518 surface
        rgb(7, 8, 10),            // #07080A well
        rgb(29, 32, 38),          // #1D2026 surface_hi
        rgb(35, 38, 45),          // #23262D border
        rgb(247, 248, 248),       // #F7F8F8 text
        rgb(138, 143, 152),       // #8A8F98 muted
        rgb(96, 165, 250),        // #60A5FA accent
        rgb(147, 197, 253),       // #93C5FD accent_hi
        rgb(96, 165, 250, 0.16f), // accent_soft
        rgb(8, 28, 58),           // #081C3A on_accent
        rgb(74, 222, 128),        // #4ADE80 ok
        rgb(74, 222, 128, 0.15f), // ok_soft
        rgb(251, 191, 36),        // #FBBF24 warn
        rgb(248, 113, 113),       // #F87171 danger
        rgb(220, 38, 38),         // #DC2626 danger_dk
        rgb(138, 143, 152, 0.22f),
        RGB(20, 21, 24),
    };
}

constexpr Palette light_palette() {
    return {
        false,
        rgb(248, 249, 250),       // #F8F9FA canvas
        rgb(255, 255, 255),       // #FFFFFF surface
        rgb(241, 243, 245),       // #F1F3F5 well
        rgb(233, 236, 239),       // #E9ECEF surface_hi
        rgb(222, 226, 230),       // #DEE2E6 border
        rgb(17, 24, 39),          // #111827 text
        rgb(107, 114, 128),       // #6B7280 muted
        rgb(37, 99, 235),         // #2563EB accent
        rgb(59, 130, 246),        // #3B82F6 accent_hi
        rgb(37, 99, 235, 0.12f),  // accent_soft
        rgb(255, 255, 255),       // #FFFFFF on_accent
        rgb(22, 163, 74),         // #16A34A ok
        rgb(22, 163, 74, 0.12f),  // ok_soft
        rgb(217, 119, 6),         // #D97706 warn
        rgb(220, 38, 38),         // #DC2626 danger
        rgb(185, 28, 28),         // #B91C1C danger_dk
        rgb(17, 24, 39, 0.14f),
        RGB(255, 255, 255),
    };
}

Palette resolve_palette(int theme_setting) {
    const bool use_dark = (theme_setting == 1) || (theme_setting == 0 && system_prefers_dark());
    return use_dark ? dark_palette() : light_palette();
}

void apply_window_theme(HWND hwnd, const Palette& p) {
    const BOOL dark = p.is_dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR (Win11) */, &p.caption_ref, sizeof(p.caption_ref));
}

void apply_style(float scale, const Palette& p) {
    ImGuiStyle& s = ImGui::GetStyle();
    s = ImGuiStyle();
    s.WindowPadding = ImVec2(18, 16);
    s.FramePadding = ImVec2(10, 7);
    s.ItemSpacing = ImVec2(10, 9);
    s.ItemInnerSpacing = ImVec2(8, 6);
    s.ChildRounding = 10;
    s.FrameRounding = 7;
    s.GrabRounding = 7;
    s.PopupRounding = 8;
    s.ScrollbarRounding = 8;
    s.ScrollbarSize = 10;
    s.WindowBorderSize = 0;
    s.ChildBorderSize = 1;
    s.FrameBorderSize = 0;
    s.GrabMinSize = 14;
    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg] = p.canvas;
    c[ImGuiCol_ChildBg] = p.surface;
    c[ImGuiCol_PopupBg] = p.surface;
    c[ImGuiCol_Border] = p.border;
    c[ImGuiCol_Text] = p.text;
    c[ImGuiCol_TextDisabled] = p.muted;
    c[ImGuiCol_FrameBg] = p.surface_hi;
    c[ImGuiCol_FrameBgHovered] = p.is_dark ? rgb(38, 42, 50) : rgb(224, 228, 234);
    c[ImGuiCol_FrameBgActive] = p.is_dark ? rgb(46, 51, 61) : rgb(212, 217, 224);
    c[ImGuiCol_Button] = p.surface_hi;
    c[ImGuiCol_ButtonHovered] = p.is_dark ? rgb(40, 45, 54) : rgb(222, 226, 232);
    c[ImGuiCol_ButtonActive] = p.is_dark ? rgb(48, 54, 65) : rgb(208, 214, 222);
    c[ImGuiCol_Header] = p.accent_soft;
    c[ImGuiCol_HeaderHovered] = p.surface_hi;
    c[ImGuiCol_HeaderActive] = p.accent_soft;
    c[ImGuiCol_CheckMark] = p.accent;
    c[ImGuiCol_SliderGrab] = p.accent;
    c[ImGuiCol_SliderGrabActive] = p.accent_hi;
    c[ImGuiCol_PlotLines] = p.accent;
    c[ImGuiCol_PlotLinesHovered] = p.accent_hi;
    c[ImGuiCol_Separator] = p.border;
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = p.border;
    c[ImGuiCol_TextSelectedBg] = p.accent_soft;
    s.ScaleAllSizes(scale);
    s.FontScaleDpi = scale;
}

struct Fonts {
    ImFont* body = nullptr;
    ImFont* bold = nullptr;
};

Fonts load_fonts() {
    ImGuiIO& io = ImGui::GetIO();
    Fonts f;
    std::error_code ec;
    if (std::filesystem::exists(L"C:\\Windows\\Fonts\\segoeui.ttf", ec)) {
        f.body = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 16.0f);
    }
    if (!f.body) f.body = io.Fonts->AddFontDefault();
    if (std::filesystem::exists(L"C:\\Windows\\Fonts\\seguisb.ttf", ec)) {
        f.bold = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\seguisb.ttf", 16.0f);
    }
    if (!f.bold) f.bold = f.body;
    return f;
}

// ---------------------------------------------------------------------------------------------
// D3D11 for the window
// ---------------------------------------------------------------------------------------------
struct Gfx {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* swap = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;

    bool create(HWND hwnd) {
        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount = 2;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = hwnd;
        sd.SampleDesc.Count = 1;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
        D3D_FEATURE_LEVEL got{};
        HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
                                                   D3D11_SDK_VERSION, &sd, &swap, &device, &got, &ctx);
        if (hr == DXGI_ERROR_UNSUPPORTED) {
            hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2,
                                               D3D11_SDK_VERSION, &sd, &swap, &device, &got, &ctx);
        }
        if (FAILED(hr)) return false;
        create_rtv();
        return true;
    }
    void create_rtv() {
        ID3D11Texture2D* back = nullptr;
        if (SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&back)))) {
            device->CreateRenderTargetView(back, nullptr, &rtv);
            back->Release();
        }
    }
    void release_rtv() {
        if (rtv) {
            rtv->Release();
            rtv = nullptr;
        }
    }
    void resize(UINT w, UINT h) {
        if (!swap || w == 0 || h == 0) return;
        release_rtv();
        swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0);
        create_rtv();
    }
    void destroy() {
        release_rtv();
        if (swap) swap->Release();
        if (ctx) ctx->Release();
        if (device) device->Release();
        swap = nullptr;
        ctx = nullptr;
        device = nullptr;
    }
};

Gfx g_gfx;
UINT g_resize_w = 0, g_resize_h = 0;
float g_dpi_scale = 1.0f;
bool g_dpi_changed = false;

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return TRUE;
    switch (msg) {
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                g_resize_w = LOWORD(lp);
                g_resize_h = HIWORD(lp);
            }
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = static_cast<LONG>(420 * g_dpi_scale);
            mmi->ptMinTrackSize.y = static_cast<LONG>(480 * g_dpi_scale);
            return 0;
        }
        case WM_DPICHANGED: {
            g_dpi_scale = HIWORD(wp) / 96.0f;
            g_dpi_changed = true;
            const RECT* r = reinterpret_cast<RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_SYSCOMMAND:
            if ((wp & 0xfff0) == SC_KEYMENU) return 0; // no ALT menu
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------------------------
// The panel
// ---------------------------------------------------------------------------------------------
class Panel {
public:
    Panel(Shared& sh, HostServer& server, Settings& settings, Fonts fonts)
        : sh_(sh), server_(server), settings_(settings), fonts_(fonts), palette_(resolve_palette(settings.theme)) {
        ips_ = local_ipv4_addresses();
        refresh_displays();
    }

    const Palette& palette() const { return palette_; }
    bool consume_theme_dirty() { return std::exchange(theme_dirty_, false); }
    void refresh_palette() { palette_ = resolve_palette(settings_.theme); }

    void start_server() {
        std::string err;
        if (server_.start(to_config(settings_), err)) {
            set_running(true);
        } else {
            sh_.set_notice("No se pudo iniciar: " + err, true);
        }
    }

    void stop_server() {
        server_.stop();
        set_running(false);
        post_task("Cerrando el tunel USB", [this] {
            std::vector<std::string> serials;
            std::optional<std::filesystem::path> adb_path;
            {
                std::lock_guard lock(sh_.mtx);
                serials.assign(sh_.prepared.begin(), sh_.prepared.end());
                sh_.prepared.clear();
                adb_path = sh_.adb_path;
            }
            if (!adb_path) return;
            Adb adb(*adb_path);
            for (const auto& s : serials) adb.remove_reverse(s, kDefaultStreamPort);
        });
    }

    void restart_server() {
        server_.stop();
        set_running(false);
        start_server();
    }

    void draw() {
        poll_log();
        const LiveStats st = server_.stats();
        if (st.sample_id != last_sample_ && st.state == LiveStats::State::Streaming) {
            last_sample_ = st.sample_id;
            fps_hist_[hist_pos_] = static_cast<float>(st.fps);
            mbps_hist_[hist_pos_] = static_cast<float>(st.mbps);
            hist_pos_ = (hist_pos_ + 1) % kHist;
        }

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("##root", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus);
        draw_topbar(st);
        draw_hero_canvas(st);
        draw_notice();
        draw_segmented_tabs();
        ImGui::Spacing();
        switch (active_tab_) {
            case 0: draw_tab_screens(st); break;
            case 1: draw_tab_devices(st); break;
            case 2: draw_tab_perf(st); break;
            case 3: draw_tab_quality(st); break;
            case 4: draw_tab_system(); break;
        }
        ImGui::End();
    }

private:
    static constexpr int kHist = 90;

    void set_running(bool r) {
        {
            std::lock_guard lock(sh_.mtx);
            sh_.server_running = r;
            sh_.auto_usb = settings_.auto_usb;
            sh_.watch_now = true;
            if (r) sh_.prepared.clear();
        }
        sh_.cv.notify_all();
        fps_hist_.fill(0);
        mbps_hist_.fill(0);
    }

    void post_task(std::string label, std::function<void()> fn) {
        {
            std::lock_guard lock(sh_.mtx);
            if (sh_.busy.empty()) sh_.busy = label;
            sh_.tasks.push_back([this, label, fn = std::move(fn)] {
                {
                    std::lock_guard l(sh_.mtx);
                    sh_.busy = label;
                }
                fn();
            });
        }
        sh_.cv.notify_all();
    }

    void settings_changed() {
        save_settings(settings_);
        server_.update_config(to_config(settings_));
        std::lock_guard lock(sh_.mtx);
        sh_.auto_usb = settings_.auto_usb;
    }

    void refresh_displays() {
        displays_ = enumerate_displays();
    }

    void poll_log() {
        std::vector<std::string> fresh;
        log_seq_ = LogSink::instance().copy_since(log_seq_, fresh);
        for (auto& l : fresh) {
            log_.push_back(std::move(l));
        }
        while (log_.size() > 1500) log_.pop_front();
    }

    // --- widgets -----------------------------------------------------------------------------
    void section_title(const char* text) {
        ImGui::PushFont(fonts_.bold, 0.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopFont();
    }

    void dim_text(const std::string& text) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette_.muted);
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopStyleColor();
    }

    void status_dot(const ImVec4& color) {
        const float r = ImGui::GetFontSize() * 0.28f;
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = ImGui::GetTextLineHeight();
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + r, p.y + h * 0.5f), r,
                                                    ImGui::ColorConvertFloat4ToU32(color));
        ImGui::Dummy(ImVec2(r * 2, h));
        ImGui::SameLine();
    }

    bool colored_button(const char* label, const ImVec4& base, const ImVec4& hover, const ImVec4& active,
                        const ImVec2& size, const ImVec4& text) {
        ImGui::PushStyleColor(ImGuiCol_Button, base);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, active);
        ImGui::PushStyleColor(ImGuiCol_Text, text);
        const bool r = ImGui::Button(label, size);
        ImGui::PopStyleColor(4);
        return r;
    }

    bool begin_card(const char* id) {
        return ImGui::BeginChild(id, ImVec2(0, 0),
                                 ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY |
                                     ImGuiChildFlags_AlwaysUseWindowPadding);
    }
    void end_card() { ImGui::EndChild(); }

    bool busy() {
        std::lock_guard lock(sh_.mtx);
        return !sh_.busy.empty();
    }

    void draw_logo_mark(float size) {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        auto* dl = ImGui::GetWindowDrawList();
        const ImU32 c_left = ImGui::ColorConvertFloat4ToU32(palette_.muted);
        const ImU32 c_right = ImGui::ColorConvertFloat4ToU32(palette_.text);
        const ImU32 c_acc = ImGui::ColorConvertFloat4ToU32(palette_.accent);
        const float s = size;
        const float t = std::max(1.6f, s * 0.085f);
        dl->AddRect(ImVec2(p.x + s * 0.06f, p.y + s * 0.24f), ImVec2(p.x + s * 0.56f, p.y + s * 0.68f), c_left,
                    s * 0.10f, 0, t);
        dl->AddRect(ImVec2(p.x + s * 0.62f, p.y + s * 0.14f), ImVec2(p.x + s * 0.94f, p.y + s * 0.84f), c_right,
                    s * 0.10f, 0, t);
        const float cy = p.y + s * 0.48f;
        const float x0 = p.x + s * 0.36f;
        const float x1 = p.x + s * 0.72f;
        const float aw = s * 0.14f;
        dl->AddLine(ImVec2(x0, cy), ImVec2(x1, cy), c_acc, t * 1.15f);
        dl->AddLine(ImVec2(x1, cy), ImVec2(x1 - aw, cy - aw), c_acc, t * 1.15f);
        dl->AddLine(ImVec2(x1, cy), ImVec2(x1 - aw, cy + aw), c_acc, t * 1.15f);
        ImGui::Dummy(ImVec2(s, s));
    }

    // --- Topbar ------------------------------------------------------------------------------
    void draw_topbar(const LiveStats& st) {
        const float icon_sz = ImGui::GetFrameHeight() * 0.88f;
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFrameHeight() - icon_sz) * 0.5f);
        draw_logo_mark(icon_sz);
        ImGui::SameLine(0, 10);
        ImGui::PushFont(fonts_.bold, ImGui::GetStyle().FontSizeBase * 1.32f);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Sideglass");
        ImGui::PopFont();
        ImGui::SameLine(0, 12);

        std::string pill = "Detenido";
        ImVec4 p_col = palette_.muted;
        ImVec4 p_bg = palette_.surface_hi;
        if (st.state == LiveStats::State::Waiting) {
            pill = "Esperando tablet";
            p_col = palette_.warn;
        } else if (st.state == LiveStats::State::Streaming) {
            pill = std::format("En vivo · {:.0f} fps", st.fps);
            p_col = palette_.ok;
            p_bg = palette_.ok_soft;
        }
        const ImVec2 ts = ImGui::CalcTextSize(pill.c_str());
        const float dot = ImGui::GetFontSize() * 0.48f;
        const float pad_x = ImGui::GetStyle().FramePadding.x;
        const float pad_y = ImGui::GetStyle().FramePadding.y * 0.65f;
        const float pill_w = ts.x + dot + pad_x * 2.6f;
        const float pill_h = ts.y + pad_y * 2.0f;
        const ImVec2 pp = ImGui::GetCursorScreenPos();
        auto* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(pp, ImVec2(pp.x + pill_w, pp.y + pill_h), ImGui::ColorConvertFloat4ToU32(p_bg),
                          pill_h * 0.5f);
        dl->AddCircleFilled(ImVec2(pp.x + pad_x + dot * 0.5f, pp.y + pill_h * 0.5f), dot * 0.5f,
                            ImGui::ColorConvertFloat4ToU32(p_col));
        dl->AddText(ImVec2(pp.x + pad_x * 1.8f + dot, pp.y + pad_y), ImGui::ColorConvertFloat4ToU32(p_col),
                    pill.c_str());
        ImGui::Dummy(ImVec2(pill_w, pill_h));

        const float btn_w = ImGui::CalcTextSize("Detener").x + pad_x * 3.2f;
        const float theme_w = ImGui::CalcTextSize("Oscuro").x + pad_x * 2.2f;
        const float right = ImGui::GetWindowContentRegionMax().x;
        ImGui::SameLine();
        ImGui::SetCursorPosX(right - btn_w - theme_w - ImGui::GetStyle().ItemSpacing.x);
        if (ImGui::Button(palette_.is_dark ? "Claro" : "Oscuro", ImVec2(theme_w, 0))) {
            settings_.theme = palette_.is_dark ? 2 : 1;
            palette_ = resolve_palette(settings_.theme);
            theme_dirty_ = true;
            settings_changed();
        }
        ImGui::SameLine();
        if (st.state == LiveStats::State::Stopped) {
            if (colored_button("Iniciar", palette_.accent, palette_.accent_hi, palette_.accent, ImVec2(btn_w, 0),
                               palette_.on_accent)) {
                start_server();
            }
        } else if (colored_button("Detener", palette_.danger_dk, palette_.danger, palette_.danger_dk,
                                  ImVec2(btn_w, 0), rgb(255, 255, 255))) {
            stop_server();
        }
    }

    // --- Hero Canvas (Opción B) --------------------------------------------------------------
    void draw_hero_canvas(const LiveStats& st) {
        VirtualDisplayStatus vdd;
        std::vector<AdbDevice> devs;
        {
            std::lock_guard lock(sh_.mtx);
            vdd = sh_.vdd;
            devs = sh_.devices;
        }
        const AdbDevice* usb = nullptr;
        for (const auto& d : devs) {
            if (d.usb && d.state == "device") {
                usb = &d;
                break;
            }
        }

        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_ChildBg, palette_.well);
        if (ImGui::BeginChild("hero_canvas", ImVec2(0, ImGui::GetFrameHeight() * 6.0f), ImGuiChildFlags_Borders)) {
            const ImVec2 p0 = ImGui::GetWindowPos();
            const ImVec2 sz = ImGui::GetWindowSize();
            auto* dl = ImGui::GetWindowDrawList();
            const ImU32 dot_col = ImGui::ColorConvertFloat4ToU32(palette_.dot);
            const float step = 16.0f * g_dpi_scale;
            for (float gx = p0.x + step * 0.6f; gx < p0.x + sz.x - 4.0f; gx += step) {
                for (float gy = p0.y + step * 0.6f; gy < p0.y + sz.y - 4.0f; gy += step) {
                    dl->AddCircleFilled(ImVec2(gx, gy), 1.1f * g_dpi_scale, dot_col);
                }
            }

            if (ImGui::BeginTable("hero_split", 2, ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("diag", ImGuiTableColumnFlags_WidthStretch, 1.38f);
                ImGui::TableSetupColumn("info", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableNextColumn();

                // Schematic Monitor 1 <-> Sideglass respecting vdd.position
                const ImVec2 cp = ImGui::GetCursorScreenPos();
                const float col_w = ImGui::GetContentRegionAvail().x;
                const float btn_h = ImGui::GetFrameHeight();
                const float diag_h = std::max(72.0f * g_dpi_scale, ImGui::GetContentRegionAvail().y - btn_h - 8.0f * g_dpi_scale);

                const bool vert = (vdd.position == DisplayPosition::Top || vdd.position == DisplayPosition::Bottom);
                const float m1_w = (vert ? 104.0f : 110.0f) * g_dpi_scale;
                const float m1_h = (vert ? 44.0f : 64.0f) * g_dpi_scale;
                const float sg_w = (vert ? 90.0f : 92.0f) * g_dpi_scale;
                const float sg_h = (vert ? 38.0f : 56.0f) * g_dpi_scale;
                const float gap = (vert ? 12.0f : 20.0f) * g_dpi_scale;

                float x1 = cp.x, y1 = cp.y, x2 = cp.x, y2 = cp.y;
                if (vdd.position == DisplayPosition::Right) {
                    const float total_w = m1_w + gap + sg_w;
                    x1 = cp.x + std::max(0.0f, (col_w - total_w) * 0.5f);
                    y1 = cp.y + std::max(0.0f, (diag_h - m1_h) * 0.5f);
                    x2 = x1 + m1_w + gap;
                    y2 = y1 + (m1_h - sg_h) * 0.5f;
                } else if (vdd.position == DisplayPosition::Left) {
                    const float total_w = sg_w + gap + m1_w;
                    x2 = cp.x + std::max(0.0f, (col_w - total_w) * 0.5f);
                    y1 = cp.y + std::max(0.0f, (diag_h - m1_h) * 0.5f);
                    x1 = x2 + sg_w + gap;
                    y2 = y1 + (m1_h - sg_h) * 0.5f;
                } else if (vdd.position == DisplayPosition::Top) {
                    const float total_h = sg_h + gap + m1_h;
                    y2 = cp.y + std::max(0.0f, (diag_h - total_h) * 0.5f);
                    y1 = y2 + sg_h + gap;
                    x1 = cp.x + std::max(0.0f, (col_w - m1_w) * 0.5f);
                    x2 = x1 + (m1_w - sg_w) * 0.5f;
                } else {
                    const float total_h = m1_h + gap + sg_h;
                    y1 = cp.y + std::max(0.0f, (diag_h - total_h) * 0.5f);
                    y2 = y1 + m1_h + gap;
                    x1 = cp.x + std::max(0.0f, (col_w - m1_w) * 0.5f);
                    x2 = x1 + (m1_w - sg_w) * 0.5f;
                }

                // Link line between facing centers
                const ImVec2 c1(x1 + m1_w * 0.5f, y1 + m1_h * 0.5f);
                const ImVec2 c2(x2 + sg_w * 0.5f, y2 + sg_h * 0.5f);
                dl->AddLine(c1, c2, ImGui::ColorConvertFloat4ToU32(vdd.active ? palette_.accent : palette_.muted), 2.0f);

                // Monitor 1
                dl->AddRectFilled(ImVec2(x1, y1), ImVec2(x1 + m1_w, y1 + m1_h),
                                  ImGui::ColorConvertFloat4ToU32(palette_.surface), 8.0f * g_dpi_scale);
                dl->AddRect(ImVec2(x1, y1), ImVec2(x1 + m1_w, y1 + m1_h),
                            ImGui::ColorConvertFloat4ToU32(palette_.border), 8.0f * g_dpi_scale, 0, 1.2f);
                std::string m1_res = "Principal";
                for (const auto& d : displays_) {
                    if (d.is_primary) {
                        m1_res = std::format("{}x{}", d.width, d.height);
                        break;
                    }
                }
                if (vert) {
                    dl->AddText(ImVec2(x1 + 10.0f * g_dpi_scale, y1 + 6.0f * g_dpi_scale),
                                ImGui::ColorConvertFloat4ToU32(palette_.text), "Monitor 1");
                    dl->AddText(ImVec2(x1 + 10.0f * g_dpi_scale, y1 + 22.0f * g_dpi_scale),
                                ImGui::ColorConvertFloat4ToU32(palette_.muted), m1_res.c_str());
                } else {
                    dl->AddText(ImVec2(x1 + 12.0f * g_dpi_scale, y1 + 14.0f * g_dpi_scale),
                                ImGui::ColorConvertFloat4ToU32(palette_.text), "Monitor 1");
                    dl->AddText(ImVec2(x1 + 12.0f * g_dpi_scale, y1 + 34.0f * g_dpi_scale),
                                ImGui::ColorConvertFloat4ToU32(palette_.muted), m1_res.c_str());
                }

                // Sideglass virtual monitor
                const ImVec4 sg_fill = vdd.active ? palette_.accent_soft : palette_.surface;
                const ImVec4 sg_bdr = vdd.active ? palette_.accent : palette_.warn;
                dl->AddRectFilled(ImVec2(x2, y2), ImVec2(x2 + sg_w, y2 + sg_h),
                                  ImGui::ColorConvertFloat4ToU32(sg_fill), 8.0f * g_dpi_scale);
                dl->AddRect(ImVec2(x2, y2), ImVec2(x2 + sg_w, y2 + sg_h),
                            ImGui::ColorConvertFloat4ToU32(sg_bdr), 8.0f * g_dpi_scale, 0, 1.8f);
                const std::string sg_res = vdd.active
                    ? std::format("{}x{}", vdd.current.width, vdd.current.height)
                    : (vdd.driver_present ? "Apagado" : "Sin driver");
                if (vert) {
                    dl->AddText(ImVec2(x2 + 10.0f * g_dpi_scale, y2 + 4.0f * g_dpi_scale),
                                ImGui::ColorConvertFloat4ToU32(vdd.active ? palette_.accent : palette_.warn),
                                "Sideglass");
                    dl->AddText(ImVec2(x2 + 10.0f * g_dpi_scale, y2 + 19.0f * g_dpi_scale),
                                ImGui::ColorConvertFloat4ToU32(palette_.text), sg_res.c_str());
                } else {
                    dl->AddText(ImVec2(x2 + 10.0f * g_dpi_scale, y2 + 10.0f * g_dpi_scale),
                                ImGui::ColorConvertFloat4ToU32(vdd.active ? palette_.accent : palette_.warn),
                                "Sideglass");
                    dl->AddText(ImVec2(x2 + 10.0f * g_dpi_scale, y2 + 30.0f * g_dpi_scale),
                                ImGui::ColorConvertFloat4ToU32(palette_.text), sg_res.c_str());
                }

                ImGui::Dummy(ImVec2(col_w, diag_h));
                ImGui::Spacing();

                // Position buttons row
                struct PosBtn { DisplayPosition pos; const char* label; };
                static constexpr std::array<PosBtn, 4> kPos = {{
                    {DisplayPosition::Left, "Izquierda"},
                    {DisplayPosition::Right, "Derecha"},
                    {DisplayPosition::Top, "Arriba"},
                    {DisplayPosition::Bottom, "Abajo"},
                }};
                const bool pos_disabled = !vdd.active || busy();
                const float pos_gap = 6.0f * g_dpi_scale;
                const float pos_w = (col_w - pos_gap * 3.0f) / 4.0f;
                ImGui::BeginDisabled(pos_disabled);
                for (int i = 0; i < 4; ++i) {
                    if (i > 0) ImGui::SameLine(0, pos_gap);
                    const bool cur = vdd.active && vdd.position == kPos[i].pos;
                    if (colored_button(kPos[i].label, cur ? palette_.accent_soft : palette_.surface,
                                       palette_.surface_hi, palette_.accent_soft, ImVec2(pos_w, 0),
                                       cur ? palette_.accent : palette_.muted)) {
                        if (!cur) {
                            const std::wstring dev = vdd.device;
                            const DisplayPosition want = kPos[i].pos;
                            const char* lbl = kPos[i].label;
                            post_task("Moviendo pantalla virtual", [this, dev, want, lbl] {
                                std::string err;
                                const bool ok = set_display_position(dev, want, err);
                                sh_.set_notice(ok ? std::format("Pantalla movida a: {}.", lbl) : err, !ok);
                            });
                        }
                    }
                }
                ImGui::EndDisabled();

                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_ChildBg, palette_.surface);
                if (ImGui::BeginChild("hero_info", ImVec2(0, ImGui::GetContentRegionAvail().y),
                                      ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding)) {
                    if (st.state == LiveStats::State::Streaming) {
                        status_dot(palette_.ok);
                        ImGui::PushFont(fonts_.bold, 0.0f);
                        ImGui::Text("%s", st.udp ? "Wi-Fi (UDP)" : "USB (TCP)");
                        ImGui::PopFont();
                        ImGui::Text("%.0f fps  ·  %.1f Mbps", st.fps, st.mbps);
                        dim_text(std::format("Encode {:.1f} ms  ·  {}x{}", st.enc_ms, st.width, st.height));
                    } else if (usb) {
                        status_dot(palette_.ok);
                        ImGui::PushFont(fonts_.bold, 0.0f);
                        ImGui::Text("%s", usb->model.empty() ? "Tablet USB" : usb->model.c_str());
                        ImGui::PopFont();
                        dim_text("Cable USB listo.");
                    } else {
                        status_dot(palette_.muted);
                        ImGui::PushFont(fonts_.bold, 0.0f);
                        ImGui::TextUnformatted("Sin tablet USB");
                        ImGui::PopFont();
                        dim_text("Conectá por cable o abrí la app en Wi-Fi.");
                    }
                }
                ImGui::EndChild();
                ImGui::PopStyleColor();
                ImGui::EndTable();
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    void draw_notice() {
        std::string text, busy_label;
        bool error = false;
        Clock::time_point at{};
        {
            std::lock_guard lock(sh_.mtx);
            text = sh_.notice;
            error = sh_.notice_error;
            at = sh_.notice_at;
            busy_label = sh_.busy;
        }
        if (!busy_label.empty()) {
            const float t = static_cast<float>(ImGui::GetTime());
            const int dots = static_cast<int>(t * 3) % 4;
            ImGui::PushStyleColor(ImGuiCol_Text, palette_.accent);
            ImGui::TextWrapped("%s%.*s", busy_label.c_str(), dots, "...");
            ImGui::PopStyleColor();
        } else if (!text.empty() && Clock::now() - at < std::chrono::seconds(error ? 20 : 8)) {
            ImGui::PushStyleColor(ImGuiCol_Text, error ? palette_.danger : palette_.ok);
            ImGui::TextWrapped("%s", text.c_str());
            ImGui::PopStyleColor();
        }
    }

    void draw_segmented_tabs() {
        static constexpr std::array<const char*, 5> kTabs = {
            "Pantallas", "Dispositivos", "Rendimiento", "Calidad", "Sistema"};
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_ChildBg, palette_.surface);
        if (ImGui::BeginChild("seg_tabs", ImVec2(0, ImGui::GetFrameHeight() + 10.0f * g_dpi_scale),
                              ImGuiChildFlags_Borders)) {
            const float pad = 4.0f * g_dpi_scale;
            ImGui::SetCursorPos(ImVec2(pad, pad));
            const float avail = ImGui::GetContentRegionAvail().x - pad;
            const float gap = ImGui::GetStyle().ItemSpacing.x * 0.5f;
            const float tab_w = (avail - gap * 4.0f) / 5.0f;
            for (int i = 0; i < 5; ++i) {
                if (i > 0) ImGui::SameLine(0, gap);
                const bool active = (active_tab_ == i);
                if (colored_button(kTabs[i], active ? palette_.accent_soft : ImVec4(0, 0, 0, 0),
                                   palette_.surface_hi, palette_.accent_soft, ImVec2(tab_w, 0),
                                   active ? palette_.accent : palette_.muted)) {
                    active_tab_ = i;
                }
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    void metric(const char* label, const std::string& value, const char* unit) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette_.muted);
        ImGui::TextUnformatted(label);
        ImGui::PopStyleColor();
        ImGui::PushFont(fonts_.bold, ImGui::GetStyle().FontSizeBase * 1.55f);
        ImGui::TextUnformatted(value.c_str());
        ImGui::PopFont();
        ImGui::SameLine(0, 4);
        ImGui::PushStyleColor(ImGuiCol_Text, palette_.muted);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + ImGui::GetFontSize() * 0.42f);
        ImGui::TextUnformatted(unit);
        ImGui::PopStyleColor();
    }

    void draw_tab_perf(const LiveStats& st) {
        if (!begin_card("perf")) {
            end_card();
            return;
        }
        section_title("Rendimiento en vivo");
        if (st.state == LiveStats::State::Stopped) {
            dim_text("Tocá Iniciar arriba. Por USB la app se abre sola en la tablet; por Wi-Fi abrí Sideglass y elegí esta PC.");
        } else if (st.state == LiveStats::State::Waiting) {
            dim_text("Esperando que la tablet se conecte (USB o Wi-Fi)...");
            if (!st.display.empty()) dim_text("Pantalla a transmitir: " + st.display);
        } else {
            if (ImGui::BeginTable("metrics", 4, ImGuiTableFlags_SizingStretchSame)) {
                ImGui::TableNextColumn();
                metric("Cuadros", std::format("{:.0f}", st.fps), "fps");
                ImGui::TableNextColumn();
                metric("Datos", std::format("{:.1f}", st.mbps), "Mbps");
                ImGui::TableNextColumn();
                metric("Codificación", std::format("{:.1f}", st.enc_ms), "ms");
                ImGui::TableNextColumn();
                metric("Captura->envío", std::format("{:.1f}", st.latency_ms), "ms");
                ImGui::EndTable();
            }
            const float plot_h = ImGui::GetFrameHeight() * 1.8f;
            std::array<float, kHist> ordered{};
            for (int i = 0; i < kHist; ++i) ordered[i] = fps_hist_[(hist_pos_ + i) % kHist];
            ImGui::PlotLines("##fps", ordered.data(), kHist, 0, nullptr, 0.0f,
                             static_cast<float>(std::max(30, settings_.fps)) * 1.05f, ImVec2(-FLT_MIN, plot_h));
            std::string detail = std::format("{} · {}x{} · {} · {}", st.client_ip, st.width, st.height,
                                             st.udp ? "Wi-Fi (UDP)" : "USB/cable (TCP)", st.encoder);
            if (st.udp) {
                detail += std::format(" · bitrate {:.1f} Mbps · cola de red {} ms", st.target_bps / 1e6,
                                      st.net_queue_ms);
            }
            dim_text(detail);
        }
        end_card();
    }

    void draw_tab_devices(const LiveStats& st) {
        std::optional<std::filesystem::path> adb_path;
        std::vector<AdbDevice> devices;
        std::map<std::string, bool> installed;
        {
            std::lock_guard lock(sh_.mtx);
            adb_path = sh_.adb_path;
            devices = sh_.devices;
            installed = sh_.app_installed;
        }
        const AdbDevice* usb = nullptr;
        const AdbDevice* pending = nullptr;
        for (const auto& d : devices) {
            if (!d.usb) continue;
            if (d.state == "device" && !usb) usb = &d;
            else if (!pending) pending = &d;
        }

        if (ImGui::BeginTable("dev_cols", 2, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextColumn();
            if (begin_card("dev_usb")) {
                section_title("USB (Plug & Play)");
                if (!adb_path) {
                    status_dot(palette_.muted);
                    dim_text("No encontré adb. Instalalo o copialo junto al exe en adb\\adb.exe.");
                } else if (usb) {
                    status_dot(palette_.ok);
                    ImGui::Text("%s · %s", usb->model.empty() ? "Tablet" : usb->model.c_str(), usb->serial.c_str());
                    const bool has_app = installed.contains(usb->serial) && installed[usb->serial];
                    if (!has_app && installed.contains(usb->serial)) {
                        ImGui::PushStyleColor(ImGuiCol_Text, palette_.warn);
                        ImGui::TextWrapped("La app Sideglass no está instalada en la tablet.");
                        ImGui::PopStyleColor();
                    }
                    const bool is_busy = busy();
                    ImGui::BeginDisabled(is_busy || st.state == LiveStats::State::Stopped || !has_app);
                    if (colored_button("Abrir app", palette_.accent, palette_.accent_hi, palette_.accent, ImVec2(0, 0),
                                       palette_.on_accent)) {
                        const std::string serial = usb->serial;
                        const auto path = *adb_path;
                        post_task("Abriendo la app por USB", [this, serial, path] {
                            Adb adb(path);
                            std::string err;
                            const bool ok = adb.reverse(serial, kDefaultStreamPort, err) &&
                                            adb.launch_app(serial, kDefaultStreamPort, err);
                            sh_.set_notice(ok ? "App abierta en la tablet." : "No se pudo abrir la app: " + err, !ok);
                        });
                    }
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    ImGui::BeginDisabled(is_busy || !apk_available());
                    if (ImGui::Button(has_app ? "Actualizar APK" : "Instalar APK")) {
                        install_apk(usb->serial, *adb_path);
                    }
                    ImGui::EndDisabled();
                    if (!apk_available() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                        ImGui::SetTooltip("Este exe no trae la app embebida y no hay un .apk al lado.");
                    }
                    if (ImGui::Checkbox("Abrir sola al conectar USB", &settings_.auto_usb)) settings_changed();
                } else if (pending && pending->state == "unauthorized") {
                    status_dot(palette_.warn);
                    ImGui::TextWrapped("Aceptá \"Permitir depuración USB\" en la pantalla de la tablet.");
                } else if (pending) {
                    status_dot(palette_.warn);
                    ImGui::TextWrapped("Tablet detectada (%s). Reconectá el cable si no avanza.",
                                       pending->state.c_str());
                } else {
                    status_dot(palette_.muted);
                    dim_text("Conectá la tablet por cable con la Depuración USB activada.");
                }
            }
            end_card();

            ImGui::TableNextColumn();
            if (begin_card("dev_wifi")) {
                section_title("Wi-Fi (Red local)");
                status_dot(st.state != LiveStats::State::Stopped ? palette_.ok : palette_.muted);
                std::string ips;
                for (const auto& ip : ips_) ips += (ips.empty() ? "" : ", ") + ip;
                ImGui::TextUnformatted(ips.empty() ? "Sin IP local" : ips.c_str());
                dim_text("Puerto TCP :55101 · Descubrimiento UDP :55100.");
                if (!ips_.empty() && ImGui::Button("Copiar IP")) {
                    ImGui::SetClipboardText(ips_.front().c_str());
                    sh_.set_notice("IP copiada: " + ips_.front(), false);
                }
            }
            end_card();
            ImGui::EndTable();
        }
    }

    bool apk_available() {
        if (!apk_checked_) {
            apk_checked_ = true;
            std::error_code ec;
            const auto dir = exe_path().parent_path();
            if (has_resource(kResApk)) {
                apk_source_ = "embedded";
            } else if (std::filesystem::exists(dir / "TwinScreen.apk", ec)) {
                apk_source_ = (dir / "TwinScreen.apk").string();
            }
        }
        return !apk_source_.empty();
    }

    void install_apk(const std::string& serial, const std::filesystem::path& adb_path) {
        const std::string source = apk_source_;
        post_task("Instalando la app (si la tablet pregunta, tocá Instalar)", [this, serial, adb_path, source] {
            std::filesystem::path apk = source;
            if (source == "embedded") {
                const auto data = load_resource(kResApk);
                if (!data) {
                    sh_.set_notice("No se pudo leer la app embebida.", true);
                    return;
                }
                apk = app_data_dir() / "TwinScreen.apk";
                std::ofstream f(apk, std::ios::binary | std::ios::trunc);
                f.write(reinterpret_cast<const char*>(data->data()), static_cast<std::streamsize>(data->size()));
            }
            Adb adb(adb_path);
            std::string out;
            const bool ok = adb.install(serial, apk, out);
            {
                std::lock_guard lock(sh_.mtx);
                sh_.app_installed.erase(serial); // re-check on the next poll
                sh_.prepared.erase(serial);      // and open it if the server is running
            }
            if (ok) {
                sh_.set_notice("App instalada en la tablet.", false);
            } else if (out.find("USER_RESTRICTED") != std::string::npos) {
                sh_.set_notice("La tablet bloqueó la instalación: confirmá en la tablet (o activá "
                               "\"Instalar vía USB\" en Opciones de desarrollador) y probá de nuevo.", true);
            } else {
                sh_.set_notice("La instalación falló: " + out, true);
            }
        });
    }

    void draw_tab_screens(const LiveStats& st) {
        if (!begin_card("screens")) {
            end_card();
            return;
        }
        section_title("Monitor virtual y resolución");
        VirtualDisplayStatus vdd;
        {
            std::lock_guard lock(sh_.mtx);
            vdd = sh_.vdd;
        }
        const bool is_busy = busy();
        if (!vdd.driver_present) {
            status_dot(palette_.warn);
            ImGui::TextWrapped("No hay monitor virtual: sin él, la tablet muestra una copia de tu pantalla. Instalalo en la pestaña Sistema.");
        } else if (!vdd.active) {
            status_dot(palette_.warn);
            ImGui::TextWrapped("El monitor virtual está instalado pero apagado.");
            ImGui::BeginDisabled(is_busy);
            if (colored_button("Extender el escritorio a la tablet", palette_.accent, palette_.accent_hi,
                               palette_.accent, ImVec2(0, 0), palette_.on_accent)) {
                post_task("Extendiendo el escritorio", [this] {
                    std::string err;
                    const bool ok = extend_displays(err);
                    sh_.set_notice(ok ? "Escritorio extendido." : err, !ok);
                });
            }
            ImGui::EndDisabled();
        } else {
            status_dot(palette_.ok);
            ImGui::Text("Activo: %ux%u @ %u Hz", vdd.current.width, vdd.current.height, vdd.current.hz);
            if (!vdd.modes.empty()) {
                if (mode_sel_ < 0 || mode_sel_ >= static_cast<int>(vdd.modes.size())) {
                    mode_sel_ = 0;
                    for (int i = 0; i < static_cast<int>(vdd.modes.size()); ++i) {
                        if (vdd.modes[i].width == vdd.current.width &&
                            vdd.modes[i].height == vdd.current.height &&
                            vdd.modes[i].hz == vdd.current.hz) {
                            mode_sel_ = i;
                        }
                    }
                }
                auto mode_label = [](const DisplayMode& m) {
                    std::string s = std::format("{} x {} @ {} Hz", m.width, m.height, m.hz);
                    if (m.width == 1728 && m.height == 1080) s += "  (recomendada: sin escalado)";
                    return s;
                };
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.65f);
                if (ImGui::BeginCombo("##mode", mode_label(vdd.modes[mode_sel_]).c_str())) {
                    for (int i = 0; i < static_cast<int>(vdd.modes.size()); ++i) {
                        if (ImGui::Selectable(mode_label(vdd.modes[i]).c_str(), i == mode_sel_)) mode_sel_ = i;
                    }
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
                const DisplayMode want = vdd.modes[mode_sel_];
                const bool same = want.width == vdd.current.width && want.height == vdd.current.height &&
                                  want.hz == vdd.current.hz;
                ImGui::BeginDisabled(is_busy || same);
                if (ImGui::Button("Aplicar")) {
                    const std::wstring dev = vdd.device;
                    const bool restart = st.state == LiveStats::State::Streaming;
                    post_task("Cambiando la resolución", [this, dev, want, restart] {
                        std::string err;
                        const bool ok = set_display_mode(dev, want, err);
                        sh_.set_notice(ok ? std::format("Resolución {}x{} aplicada.", want.width, want.height) : err,
                                       !ok);
                        if (ok && restart) restart_pending_ = true;
                    });
                }
                ImGui::EndDisabled();
                const bool has_1728 = std::any_of(vdd.modes.begin(), vdd.modes.end(), [](const DisplayMode& m) {
                    return m.width == 1728 && m.height == 1080;
                });
                if (!has_1728) {
                    dim_text("Falta la resolución recomendada 1728x1080: usá \"Configurar Windows\" en Sistema.");
                } else if (vdd.current.width > 1920 || vdd.current.height > 1088) {
                    dim_text("La tablet decodifica hasta 1920x1088: esta resolución se escala antes de enviarla.");
                }
            }
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Pantalla a capturar");
        ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.35f);
        ImGui::SetNextItemWidth(-FLT_MIN);
        std::string current = "Automática (monitor virtual)";
        for (const auto& d : displays_) {
            if (d.index == settings_.display) {
                current = std::format("{}: {}x{}{}", d.index, d.width, d.height, d.is_virtual ? " (virtual)" : "");
            }
        }
        if (ImGui::BeginCombo("##disp", current.c_str())) {
            if (ImGui::Selectable("Automática (monitor virtual)", settings_.display < 0)) {
                settings_.display = -1;
                settings_changed();
            }
            for (const auto& d : displays_) {
                const std::string l = std::format("{}: {} {}x{}{}{}", d.index, d.device_name, d.width, d.height,
                                                  d.is_virtual ? " (virtual)" : "",
                                                  d.is_primary ? " (principal)" : "");
                if (ImGui::Selectable(l.c_str(), settings_.display == d.index)) {
                    settings_.display = d.index;
                    settings_changed();
                }
            }
            ImGui::EndCombo();
        } else if (ImGui::IsItemClicked()) {
            refresh_displays();
        }
        end_card();
    }

    void draw_tab_quality(const LiveStats& st) {
        if (!begin_card("quality")) {
            end_card();
            return;
        }
        section_title("Calidad de transmisión");
        bool changed = false;
        const float label_w = ImGui::GetContentRegionAvail().x * 0.36f;
        auto row = [&](const char* label) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(label);
            ImGui::SameLine(label_w);
            ImGui::SetNextItemWidth(-FLT_MIN);
        };
        row("Cuadros por segundo");
        int fps_idx = settings_.fps == 30 ? 0 : (settings_.fps >= 90 ? 2 : 1);
        if (ImGui::Combo("##fps", &fps_idx, "30 fps\0" "60 fps\0" "90 fps\0")) {
            settings_.fps = fps_idx == 0 ? 30 : (fps_idx == 2 ? 90 : 60);
            changed = true;
        }
        row("Bitrate máximo");
        changed |= ImGui::SliderInt("##br", &settings_.bitrate_mbps, 4, 50, "%d Mbps");
        row("Codificador");
        changed |= ImGui::Combo("##enc", &settings_.encoder,
                                "Automático (AMD AMF)\0" "AMD AMF\0" "Media Foundation (otras GPU)\0");
        changed |= ImGui::Checkbox("Mantener HDR en el monitor virtual (colores lavados)", &settings_.keep_hdr);
        if (changed) settings_changed();
        if (st.state == LiveStats::State::Streaming) {
            dim_text("Los cambios se aplican en la próxima conexión.");
            if (ImGui::Button("Reconectar ahora")) restart_pending_ = true;
        }
        end_card();
    }

    void draw_tab_system() {
        VirtualDisplayStatus vdd;
        std::optional<bool> fw;
        {
            std::lock_guard lock(sh_.mtx);
            vdd = sh_.vdd;
            fw = sh_.firewall_ok;
        }
        const bool is_busy = busy();
        if (begin_card("sys_opts")) {
            section_title("Apariencia y Windows");
            const float label_w = ImGui::GetContentRegionAvail().x * 0.36f;
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Tema");
            ImGui::SameLine(label_w);
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::Combo("##theme", &settings_.theme, "Automático (Windows)\0" "Oscuro\0" "Claro\0")) {
                palette_ = resolve_palette(settings_.theme);
                theme_dirty_ = true;
                settings_changed();
            }
            if (ImGui::Checkbox("Iniciar transmisión al abrir Sideglass", &settings_.autostart)) settings_changed();
            ImGui::Spacing();
            if (fw.has_value()) {
                status_dot(*fw ? palette_.ok : palette_.warn);
                ImGui::TextUnformatted(*fw ? "Firewall: puertos de Sideglass abiertos (red privada)."
                                           : "Firewall: faltan las reglas para Wi-Fi.");
            }
            const bool needs_setup = !vdd.driver_present || (fw.has_value() && !*fw) ||
                                     std::none_of(vdd.modes.begin(), vdd.modes.end(), [](const DisplayMode& m) {
                                         return m.width == 1728 && m.height == 1080;
                                     });
            ImGui::BeginDisabled(is_busy);
            const bool clicked = needs_setup
                ? colored_button("Configurar Windows (administrador)", palette_.accent, palette_.accent_hi,
                                 palette_.accent, ImVec2(0, 0), palette_.on_accent)
                : ImGui::Button("Reparar configuración de Windows (administrador)");
            ImGui::EndDisabled();
            if (clicked) {
                post_task("Configurando Windows (aceptá el aviso de administrador)", [this] {
                    std::error_code ec;
                    std::filesystem::remove(setup_log_path(), ec);
                    const int code = run_elevated_setup();
                    std::ifstream f(setup_log_path());
                    std::string line;
                    while (std::getline(f, line)) {
                        if (!line.empty()) std::cout << "[setup] " << line << "\n";
                    }
                    const bool fw_ok = firewall_rules_present();
                    {
                        std::lock_guard lock(sh_.mtx);
                        sh_.firewall_ok = fw_ok;
                    }
                    if (code == -1) sh_.set_notice("Configuración cancelada.", true);
                    else if (code == 0) sh_.set_notice("Windows configurado.", false);
                    else sh_.set_notice("La configuración terminó con errores (ver Registro).", true);
                });
            }
        }
        end_card();

        ImGui::Spacing();
        if (begin_card("sys_log")) {
            section_title("Registro");
            const float h = ImGui::GetTextLineHeightWithSpacing() * 7.5f;
            ImGui::PushStyleColor(ImGuiCol_ChildBg, palette_.well);
            if (ImGui::BeginChild("loglines", ImVec2(0, h), ImGuiChildFlags_Borders,
                                  ImGuiWindowFlags_HorizontalScrollbar)) {
                for (const auto& l : log_) {
                    const bool err = l.find(" ! ") != std::string::npos || l.find("ERROR") != std::string::npos;
                    if (err) ImGui::PushStyleColor(ImGuiCol_Text, palette_.danger);
                    ImGui::TextUnformatted(l.c_str());
                    if (err) ImGui::PopStyleColor();
                }
                if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4) ImGui::SetScrollHereY(1.0f);
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
            if (ImGui::Button("Abrir carpeta de registros")) {
                ShellExecuteW(nullptr, L"open", app_data_dir().wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }
        end_card();
    }

public:
    // Deferred restart requested from a worker (resolution change) or a button.
    void tick() {
        if (restart_pending_.exchange(false) && server_.running()) restart_server();
    }

private:
    Shared& sh_;
    HostServer& server_;
    Settings& settings_;
    Fonts fonts_;
    std::vector<std::string> ips_;
    std::vector<DisplayInfo> displays_;
    std::deque<std::string> log_;
    uint64_t log_seq_ = 0;
    std::array<float, kHist> fps_hist_{};
    std::array<float, kHist> mbps_hist_{};
    int hist_pos_ = 0;
    uint64_t last_sample_ = 0;
    int mode_sel_ = -1;
    bool apk_checked_ = false;
    std::string apk_source_;
    int active_tab_ = 0;
    Palette palette_;
    bool theme_dirty_ = false;
    std::atomic<bool> restart_pending_{false};
};

} // namespace

int run_gui() {
    // One instance only: a second launch brings the existing window to the front.
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\TwinScreenHost");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(kWindowClass, nullptr)) {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }

    LogSink::instance().install(false);
    std::cout << "[gui] TwinScreen " << "0.4.0" << " - datos en " << app_data_dir().string() << "\n";

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);

    // Size the window for the DPI of the monitor it opens on.
    POINT pt{};
    GetCursorPos(&pt);
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    UINT dpi_x = 96, dpi_y = 96;
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
        if (auto fn = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"))) {
            fn(mon, 0, &dpi_x, &dpi_y);
        }
    }
    g_dpi_scale = dpi_x / 96.0f;
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    Settings settings = load_settings();
    const Palette init_pal = resolve_palette(settings.theme);

    const int w = static_cast<int>(680 * g_dpi_scale);
    const int h = std::min<int>(static_cast<int>(700 * g_dpi_scale), (mi.rcWork.bottom - mi.rcWork.top) - 40);
    const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
    const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;

    HWND hwnd = CreateWindowExW(0, kWindowClass, L"Sideglass", WS_OVERLAPPEDWINDOW, x, y, w, h, nullptr, nullptr,
                                inst, nullptr);
    apply_window_theme(hwnd, init_pal);

    if (!g_gfx.create(hwnd)) {
        MessageBoxW(nullptr, L"No se pudo iniciar Direct3D 11.", L"Sideglass", MB_ICONERROR);
        return 1;
    }
    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    const Fonts fonts = load_fonts();
    apply_style(g_dpi_scale, init_pal);
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_gfx.device, g_gfx.ctx);

    Shared shared;
    shared.auto_usb = settings.auto_usb;
    HostServer server;
    Panel panel(shared, server, settings, fonts);
    std::jthread watcher([&] { watcher_loop(shared); });
    std::jthread tasks([&] { task_loop(shared); });
    struct SharedQuitGuard {
        Shared& sh;
        ~SharedQuitGuard() {
            {
                std::lock_guard lock(sh.mtx);
                sh.quit = true;
            }
            sh.cv.notify_all();
        }
    } quit_guard{shared};

    if (settings.autostart) panel.start_server();

    bool done = false;
    while (!done) {
        // Redraw on input, otherwise ~8 times per second for the live numbers (cheap on the GPU).
        MsgWaitForMultipleObjects(0, nullptr, FALSE, IsIconic(hwnd) ? 500 : 120, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;
        panel.tick();
        if (IsIconic(hwnd)) continue;
        if (g_resize_w && g_resize_h) {
            g_gfx.resize(g_resize_w, g_resize_h);
            g_resize_w = g_resize_h = 0;
        }
        if (g_dpi_changed) {
            g_dpi_changed = false;
            apply_style(g_dpi_scale, panel.palette());
        }
        if (panel.consume_theme_dirty()) {
            apply_style(g_dpi_scale, panel.palette());
            apply_window_theme(hwnd, panel.palette());
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        panel.draw();
        ImGui::Render();
        const ImVec4 bg = panel.palette().canvas;
        const float clear[4] = {bg.x, bg.y, bg.z, 1.0f};
        g_gfx.ctx->OMSetRenderTargets(1, &g_gfx.rtv, nullptr);
        g_gfx.ctx->ClearRenderTargetView(g_gfx.rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_gfx.swap->Present(1, 0);
    }

    ShowWindow(hwnd, SW_HIDE);
    server.stop();
    {
        std::lock_guard lock(shared.mtx);
        shared.quit = true;
    }
    shared.cv.notify_all();
    watcher.join();
    tasks.join(); // a running install/setup finishes first (bounded by its own timeout)

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_gfx.destroy();
    DestroyWindow(hwnd);
    UnregisterClassW(kWindowClass, inst);
    if (single) CloseHandle(single);
    return 0;
}

} // namespace twinscreen

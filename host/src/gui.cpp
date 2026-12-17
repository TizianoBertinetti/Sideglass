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
};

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
    }
    return s;
}

void save_settings(const Settings& s) {
    std::ofstream f(settings_path(), std::ios::trunc);
    f << "fps=" << s.fps << "\nbitrate_mbps=" << s.bitrate_mbps << "\nencoder=" << s.encoder
      << "\ndisplay=" << s.display << "\nkeep_hdr=" << (s.keep_hdr ? 1 : 0)
      << "\nauto_usb=" << (s.auto_usb ? 1 : 0) << "\nautostart=" << (s.autostart ? 1 : 0) << "\n";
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
// Look & feel
// ---------------------------------------------------------------------------------------------
namespace col {
constexpr ImVec4 rgb(int r, int g, int b, float a = 1.0f) { return ImVec4(r / 255.f, g / 255.f, b / 255.f, a); }
constexpr ImVec4 bg = rgb(14, 16, 21);
constexpr ImVec4 card = rgb(22, 25, 32);
constexpr ImVec4 card_hi = rgb(30, 34, 44);
constexpr ImVec4 border = rgb(38, 43, 54);
constexpr ImVec4 text = rgb(229, 232, 238);
constexpr ImVec4 dim = rgb(139, 147, 161);
constexpr ImVec4 accent = rgb(45, 212, 191);   // teal
constexpr ImVec4 accent_hi = rgb(94, 234, 212);
constexpr ImVec4 accent_dk = rgb(20, 150, 135);
constexpr ImVec4 danger = rgb(248, 113, 113);
constexpr ImVec4 danger_dk = rgb(185, 60, 60);
constexpr ImVec4 ok = rgb(52, 211, 153);
constexpr ImVec4 warn = rgb(251, 191, 36);
} // namespace col

void apply_style(float scale) {
    ImGuiStyle& s = ImGui::GetStyle();
    s = ImGuiStyle();
    s.WindowPadding = ImVec2(20, 18);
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
    c[ImGuiCol_WindowBg] = col::bg;
    c[ImGuiCol_ChildBg] = col::card;
    c[ImGuiCol_PopupBg] = col::card_hi;
    c[ImGuiCol_Border] = col::border;
    c[ImGuiCol_Text] = col::text;
    c[ImGuiCol_TextDisabled] = col::dim;
    c[ImGuiCol_FrameBg] = col::card_hi;
    c[ImGuiCol_FrameBgHovered] = col::rgb(40, 45, 58);
    c[ImGuiCol_FrameBgActive] = col::rgb(46, 52, 66);
    c[ImGuiCol_Button] = col::card_hi;
    c[ImGuiCol_ButtonHovered] = col::rgb(42, 48, 62);
    c[ImGuiCol_ButtonActive] = col::rgb(50, 57, 73);
    c[ImGuiCol_Header] = col::rgb(34, 39, 50);
    c[ImGuiCol_HeaderHovered] = col::rgb(42, 48, 62);
    c[ImGuiCol_HeaderActive] = col::rgb(50, 57, 73);
    c[ImGuiCol_CheckMark] = col::accent;
    c[ImGuiCol_SliderGrab] = col::accent;
    c[ImGuiCol_SliderGrabActive] = col::accent_hi;
    c[ImGuiCol_PlotLines] = col::accent;
    c[ImGuiCol_PlotLinesHovered] = col::accent_hi;
    c[ImGuiCol_Separator] = col::border;
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = col::border;
    c[ImGuiCol_TextSelectedBg] = col::rgb(45, 212, 191, 0.35f);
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
        : sh_(sh), server_(server), settings_(settings), fonts_(fonts) {
        ips_ = local_ipv4_addresses();
        refresh_displays();
    }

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
        draw_header(st);
        draw_main_button(st);
        draw_notice();
        draw_stream_card(st);
        draw_tablet_card(st);
        draw_display_card(st);
        draw_settings_card(st);
        draw_log_card();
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
        ImGui::PushStyleColor(ImGuiCol_Text, col::dim);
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
                        const ImVec2& size, const ImVec4& text = col::bg) {
        ImGui::PushStyleColor(ImGuiCol_Button, base);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, active);
        ImGui::PushStyleColor(ImGuiCol_Text, text);
        const bool r = ImGui::Button(label, size);
        ImGui::PopStyleColor(4);
        return r;
    }

    bool begin_card(const char* id) {
        ImGui::Spacing();
        return ImGui::BeginChild(id, ImVec2(0, 0),
                                 ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY |
                                     ImGuiChildFlags_AlwaysUseWindowPadding);
    }
    void end_card() { ImGui::EndChild(); }

    bool busy() {
        std::lock_guard lock(sh_.mtx);
        return !sh_.busy.empty();
    }

    // --- sections ----------------------------------------------------------------------------
    void draw_header(const LiveStats& st) {
        ImGui::PushFont(fonts_.bold, ImGui::GetStyle().FontSizeBase * 1.65f);
        ImGui::TextUnformatted("TwinScreen");
        ImGui::PopFont();
        ImGui::SameLine();

        const char* label = "Detenido";
        ImVec4 color = col::dim;
        if (st.state == LiveStats::State::Waiting) {
            label = "Esperando la tablet";
            color = col::warn;
        } else if (st.state == LiveStats::State::Streaming) {
            label = "Transmitiendo";
            color = col::ok;
        }
        // Status pill aligned to the right edge.
        const ImVec2 ts = ImGui::CalcTextSize(label);
        const float dot = ImGui::GetFontSize() * 0.56f;
        const float pad = ImGui::GetStyle().FramePadding.x;
        const float pill_w = ts.x + dot + pad * 3;
        const float right = ImGui::GetWindowContentRegionMax().x;
        ImGui::SetCursorPosX(right - pill_w);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + ImGui::GetStyle().FramePadding.y * 0.6f);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = ts.y + ImGui::GetStyle().FramePadding.y * 2;
        auto* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p, ImVec2(p.x + pill_w, p.y + h), ImGui::ColorConvertFloat4ToU32(col::card_hi), h * 0.5f);
        dl->AddCircleFilled(ImVec2(p.x + pad + dot * 0.5f, p.y + h * 0.5f), dot * 0.5f,
                            ImGui::ColorConvertFloat4ToU32(color));
        dl->AddText(ImVec2(p.x + pad * 2 + dot, p.y + ImGui::GetStyle().FramePadding.y),
                    ImGui::ColorConvertFloat4ToU32(col::text), label);
        ImGui::Dummy(ImVec2(pill_w, h));
        dim_text("Tu tablet como segundo monitor, por USB o Wi-Fi.");
    }

    void draw_main_button(const LiveStats& st) {
        ImGui::Spacing();
        const float h = ImGui::GetFrameHeight() * 1.6f;
        ImGui::PushFont(fonts_.bold, ImGui::GetStyle().FontSizeBase * 1.15f);
        if (st.state == LiveStats::State::Stopped) {
            if (colored_button("Iniciar", col::accent, col::accent_hi, col::accent_dk, ImVec2(-FLT_MIN, h))) {
                start_server();
            }
        } else if (colored_button("Detener", col::danger_dk, col::danger, col::danger_dk, ImVec2(-FLT_MIN, h),
                                  col::text)) {
            stop_server();
        }
        ImGui::PopFont();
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
            ImGui::PushStyleColor(ImGuiCol_Text, col::accent);
            ImGui::TextWrapped("%s%.*s", busy_label.c_str(), dots, "...");
            ImGui::PopStyleColor();
        } else if (!text.empty() && Clock::now() - at < std::chrono::seconds(error ? 20 : 8)) {
            ImGui::PushStyleColor(ImGuiCol_Text, error ? col::danger : col::ok);
            ImGui::TextWrapped("%s", text.c_str());
            ImGui::PopStyleColor();
        }
    }

    void metric(const char* label, const std::string& value, const char* unit) {
        ImGui::PushStyleColor(ImGuiCol_Text, col::dim);
        ImGui::TextUnformatted(label);
        ImGui::PopStyleColor();
        ImGui::PushFont(fonts_.bold, ImGui::GetStyle().FontSizeBase * 1.6f);
        ImGui::TextUnformatted(value.c_str());
        ImGui::PopFont();
        ImGui::SameLine(0, 4);
        ImGui::PushStyleColor(ImGuiCol_Text, col::dim);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + ImGui::GetFontSize() * 0.45f);
        ImGui::TextUnformatted(unit);
        ImGui::PopStyleColor();
    }

    void draw_stream_card(const LiveStats& st) {
        if (!begin_card("stream")) {
            end_card();
            return;
        }
        section_title("Transmisión");
        if (st.state == LiveStats::State::Stopped) {
            dim_text("Tocá Iniciar. Por USB la app se abre sola en la tablet; por Wi-Fi abrí la app y elegí esta PC.");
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
                metric("Captura→envío", std::format("{:.1f}", st.latency_ms), "ms");
                ImGui::EndTable();
            }
            const float plot_h = ImGui::GetFrameHeight() * 1.6f;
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

    void draw_tablet_card(const LiveStats& st) {
        if (!begin_card("tablet")) {
            end_card();
            return;
        }
        section_title("Tablet");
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

        ImGui::TextUnformatted("USB");
        ImGui::SameLine();
        if (!adb_path) {
            status_dot(col::dim);
            dim_text("No encontré adb (Android Platform-Tools). Instalalo o copialo junto al exe en adb\\adb.exe.");
        } else if (usb) {
            status_dot(col::ok);
            ImGui::Text("%s  ·  %s", usb->model.empty() ? "Tablet" : usb->model.c_str(), usb->serial.c_str());
            const bool has_app = installed.contains(usb->serial) && installed[usb->serial];
            if (!has_app && installed.contains(usb->serial)) {
                ImGui::PushStyleColor(ImGuiCol_Text, col::warn);
                ImGui::TextWrapped("La app TwinScreen no está instalada en la tablet.");
                ImGui::PopStyleColor();
            }
            const bool is_busy = busy();
            ImGui::BeginDisabled(is_busy || st.state == LiveStats::State::Stopped || !has_app);
            if (ImGui::Button("Abrir app en la tablet")) {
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
            if (ImGui::Button(has_app ? "Actualizar app" : "Instalar app")) {
                install_apk(usb->serial, *adb_path);
            }
            ImGui::EndDisabled();
            if (!apk_available() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("Este exe no trae la app embebida y no hay un .apk al lado.");
            }
            if (ImGui::Checkbox("Abrir la app sola al conectar por USB", &settings_.auto_usb)) settings_changed();
        } else if (pending && pending->state == "unauthorized") {
            status_dot(col::warn);
            ImGui::TextWrapped("Tablet detectada: aceptá \"Permitir depuración USB\" en la pantalla de la tablet.");
        } else if (pending) {
            status_dot(col::warn);
            ImGui::TextWrapped("Tablet detectada (%s). Reconectá el cable si no avanza.", pending->state.c_str());
        } else {
            status_dot(col::dim);
            dim_text("Conectá la tablet por cable con la Depuración USB activada (Opciones de desarrollador).");
        }

        ImGui::Spacing();
        ImGui::TextUnformatted("Wi-Fi");
        ImGui::SameLine();
        status_dot(st.state != LiveStats::State::Stopped ? col::ok : col::dim);
        std::string ips;
        for (const auto& ip : ips_) ips += (ips.empty() ? "" : ", ") + ip;
        ImGui::TextWrapped("La app encuentra esta PC sola en la misma red%s%s.", ips.empty() ? "" : ": ",
                           ips.c_str());
        end_card();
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

    void draw_display_card(const LiveStats& st) {
        if (!begin_card("display")) {
            end_card();
            return;
        }
        section_title("Monitor virtual");
        VirtualDisplayStatus vdd;
        std::optional<bool> fw;
        {
            std::lock_guard lock(sh_.mtx);
            vdd = sh_.vdd;
            fw = sh_.firewall_ok;
        }
        const bool is_busy = busy();
        if (!vdd.driver_present) {
            status_dot(col::warn);
            ImGui::TextWrapped("No hay monitor virtual: sin él, la tablet muestra una copia de tu pantalla.");
        } else if (!vdd.active) {
            status_dot(col::warn);
            ImGui::TextWrapped("El monitor virtual está instalado pero apagado.");
            ImGui::BeginDisabled(is_busy);
            if (ImGui::Button("Extender el escritorio a la tablet")) {
                post_task("Extendiendo el escritorio", [this] {
                    std::string err;
                    const bool ok = extend_displays(err);
                    sh_.set_notice(ok ? "Escritorio extendido." : err, !ok);
                });
            }
            ImGui::EndDisabled();
        } else {
            status_dot(col::ok);
            ImGui::Text("Activo: %ux%u @ %u Hz", vdd.current.width, vdd.current.height, vdd.current.hz);

            // Resolution picker. 1728x1080 is the largest 16:10 size the tablet decodes without
            // the host having to scale (Snapdragon 680 max 1920x1088).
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
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.62f);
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
                if (ImGui::Button("Aplicar resolución")) {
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
                    dim_text("Falta la resolución recomendada 1728x1080: usá \"Configurar Windows\".");
                } else if (vdd.current.width > 1920 || vdd.current.height > 1088) {
                    dim_text("La tablet decodifica hasta 1920x1088: esta resolución se escala antes de enviarla.");
                }
            }
        }

        ImGui::Spacing();
        if (fw.has_value()) {
            status_dot(*fw ? col::ok : col::warn);
            ImGui::TextUnformatted(*fw ? "Firewall: puertos de TwinScreen abiertos (red privada)."
                                       : "Firewall: faltan las reglas para Wi-Fi.");
        }
        const bool needs_setup = !vdd.driver_present || (fw.has_value() && !*fw) ||
                                 std::none_of(vdd.modes.begin(), vdd.modes.end(), [](const DisplayMode& m) {
                                     return m.width == 1728 && m.height == 1080;
                                 });
        ImGui::BeginDisabled(is_busy);
        const bool clicked = needs_setup
            ? colored_button("Configurar Windows (pide permiso de administrador)", col::accent, col::accent_hi,
                             col::accent_dk, ImVec2(0, 0))
            : ImGui::Button("Reparar configuración de Windows (administrador)");
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Instala el monitor virtual si falta, agrega las resoluciones para la tablet\n"
                              "(1728x1080, 1920x1200...) y abre los puertos 55100/55101 del firewall.");
        }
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
        end_card();
    }

    void draw_settings_card(const LiveStats& st) {
        if (!begin_card("settings")) {
            end_card();
            return;
        }
        if (ImGui::TreeNodeEx("Calidad y opciones", ImGuiTreeNodeFlags_SpanAvailWidth)) {
            bool changed = false;
            const float label_w = ImGui::GetContentRegionAvail().x * 0.38f;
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
            row("Pantalla");
            std::string current = "Automática (monitor virtual)";
            for (const auto& d : displays_) {
                if (d.index == settings_.display) {
                    current = std::format("{}: {}x{}{}", d.index, d.width, d.height, d.is_virtual ? " (virtual)" : "");
                }
            }
            if (ImGui::BeginCombo("##disp", current.c_str())) {
                if (ImGui::Selectable("Automática (monitor virtual)", settings_.display < 0)) {
                    settings_.display = -1;
                    changed = true;
                }
                for (const auto& d : displays_) {
                    const std::string l = std::format("{}: {} {}x{}{}{}", d.index, d.device_name, d.width, d.height,
                                                      d.is_virtual ? " (virtual)" : "",
                                                      d.is_primary ? " (principal)" : "");
                    if (ImGui::Selectable(l.c_str(), settings_.display == d.index)) {
                        settings_.display = d.index;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            } else if (ImGui::IsItemClicked()) {
                refresh_displays();
            }
            changed |= ImGui::Checkbox("Mantener HDR en el monitor virtual (colores lavados)", &settings_.keep_hdr);
            changed |= ImGui::Checkbox("Iniciar la transmisión al abrir TwinScreen", &settings_.autostart);
            if (changed) settings_changed();
            if (st.state == LiveStats::State::Streaming) {
                dim_text("Los cambios se aplican en la próxima conexión.");
                if (ImGui::Button("Reconectar ahora")) restart_pending_ = true;
            }
            ImGui::TreePop();
        }
        end_card();
    }

    void draw_log_card() {
        if (!begin_card("log")) {
            end_card();
            return;
        }
        if (ImGui::TreeNodeEx("Registro", ImGuiTreeNodeFlags_SpanAvailWidth)) {
            const float h = ImGui::GetTextLineHeightWithSpacing() * 12;
            ImGui::PushStyleColor(ImGuiCol_ChildBg, col::bg);
            if (ImGui::BeginChild("loglines", ImVec2(0, h), ImGuiChildFlags_Borders,
                                  ImGuiWindowFlags_HorizontalScrollbar)) {
                for (const auto& l : log_) {
                    const bool err = l.find(" ! ") != std::string::npos || l.find("ERROR") != std::string::npos;
                    if (err) ImGui::PushStyleColor(ImGuiCol_Text, col::danger);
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
            ImGui::TreePop();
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
    const int w = static_cast<int>(560 * g_dpi_scale);
    const int h = std::min<int>(static_cast<int>(820 * g_dpi_scale), (mi.rcWork.bottom - mi.rcWork.top) - 40);
    const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
    const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;

    HWND hwnd = CreateWindowExW(0, kWindowClass, L"TwinScreen", WS_OVERLAPPEDWINDOW, x, y, w, h, nullptr, nullptr,
                                inst, nullptr);
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    const COLORREF caption = RGB(14, 16, 21);
    DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR (Win11) */, &caption, sizeof(caption));

    if (!g_gfx.create(hwnd)) {
        MessageBoxW(nullptr, L"No se pudo iniciar Direct3D 11.", L"TwinScreen", MB_ICONERROR);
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
    apply_style(g_dpi_scale);
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_gfx.device, g_gfx.ctx);

    Settings settings = load_settings();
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
            apply_style(g_dpi_scale);
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        panel.draw();
        ImGui::Render();
        const float clear[4] = {col::bg.x, col::bg.y, col::bg.z, 1.0f};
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

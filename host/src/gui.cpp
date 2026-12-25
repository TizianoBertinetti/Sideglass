#include "gui.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include "gui_panel.hpp"

#include "app_paths.hpp"
#include "log_sink.hpp"
#include "net_raii.hpp"
#include "process_util.hpp"
#include "system_setup.hpp"
#include "update_check.hpp"
#include "updater.hpp"

#include <shellapi.h>
#include <dwmapi.h>

#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <climits>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <utility>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace twinscreen::gui_internal {

Gfx g_gfx;
float g_dpi_scale = 1.0f;

namespace {

UINT g_resize_w = 0, g_resize_h = 0;
bool g_dpi_changed = false;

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

std::filesystem::path settings_path() { return app_data_dir() / "settings.ini"; }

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

struct WatcherSyncState {
    bool running = false;
    bool auto_usb = false;
    std::string pair_uri;
    std::map<std::string, bool> installed;
    std::set<std::string> prepared;
};

void watcher_refresh_network(Shared& sh) {
    const bool is_public = public_network_warning();
    auto ips = local_ipv4_addresses();
    std::lock_guard lock(sh.mtx);
    sh.ips = std::move(ips);
    sh.public_network = is_public;
}

WatcherSyncState watcher_sync_devices(Shared& sh, VirtualDisplayStatus&& vdd, std::vector<DisplayInfo>&& displays,
                                      const std::vector<AdbDevice>& devs) {
    WatcherSyncState state;
    std::lock_guard lock(sh.mtx);
    sh.vdd = std::move(vdd);
    sh.displays = std::move(displays);
    state.running = sh.server_running;
    state.auto_usb = sh.auto_usb;
    state.pair_uri = sh.pair_uri;
    // Al desenchufarla también se olvida si tenía la app: puede haberla instalado mientras tanto.
    std::erase_if(sh.app_installed, [&](const auto& known) {
        return std::none_of(devs.begin(), devs.end(), [&](const AdbDevice& d) { return d.serial == known.first; });
    });
    state.installed = sh.app_installed;
    // Forget devices that were unplugged so they are prepared again when they come back.
    for (auto it = sh.prepared.begin(); it != sh.prepared.end();) {
        const bool present = std::any_of(devs.begin(), devs.end(), [&](const AdbDevice& d) {
            return d.serial == *it && d.state == "device";
        });
        it = present ? std::next(it) : sh.prepared.erase(it);
    }
    state.prepared = sh.prepared;
    return state;
}

// ¿Tiene la app? Vale también sin cable: la visita guiada instala por depuración inalámbrica.
bool watcher_app_known(Shared& sh, Adb& adb, const AdbDevice& d, WatcherSyncState& state) {
    if (state.installed.contains(d.serial)) return true;
    const auto found = adb.app_installed(d.serial);
    if (!found) return false; // se vuelve a preguntar en la próxima vuelta
    state.installed[d.serial] = *found;
    std::lock_guard lock(sh.mtx);
    sh.app_installed[d.serial] = *found;
    return true;
}

void watcher_prepare_usb_device(Shared& sh, Adb& adb, const AdbDevice& d, WatcherSyncState& state) {
    if (!state.running || !state.auto_usb || state.prepared.contains(d.serial) || !state.installed[d.serial]) return;

    std::string err;
    const auto version = adb.app_version(d.serial);
    if (version == SIDEGLASS_VERSION) { // already on the tablet: the copy on the PC is not needed
        std::error_code ec;
        std::filesystem::remove(local_apk(), ec);
    }
    const bool paired = adb.pair(d.serial, state.pair_uri);
    const bool ok = adb.reverse(d.serial, kDefaultStreamPort, err) &&
                    adb.launch_app(d.serial, kDefaultStreamPort, err);
    {
        std::lock_guard lock(sh.mtx);
        sh.prepared.insert(d.serial); // once per plug-in, even on error (no retry storm)
    }
    if (!version.empty() && version != SIDEGLASS_VERSION) {
        sh.set_notice(std::format("La app de la tablet es {} y este programa {}: tocá Actualizar app "
                                  "en la sección Tablet.",
                                  version, SIDEGLASS_VERSION),
                      true);
    } else if (ok && !paired) {
        sh.set_notice("No se pudo emparejar por USB: emparejá con el QR (sección Tablet).", true);
    } else {
        sh.set_notice(ok ? std::format("Tablet USB lista ({}): app abierta.", d.model.empty() ? d.serial : d.model)
                         : "No se pudo abrir la app por USB: " + err,
                      !ok);
    }
}

// Polls adb and the displays every ~1.5 s; prepares newly plugged USB tablets.
void watcher_loop(Shared& sh) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::optional<Adb> adb;
    const bool fw = firewall_rules_present();
    {
        std::lock_guard lock(sh.mtx);
        sh.firewall_ok = fw;
    }
    for (unsigned tick = 0;; ++tick) {
        // adb may be installed while the window is open: look again every ~15 s until found.
        bool find_now = false;
        std::optional<WirelessPair> code;
        {
            std::lock_guard lock(sh.mtx);
            find_now = std::exchange(sh.find_adb, false);
            code = sh.wireless_pair;
        }
        if (!adb && (find_now || tick % 10 == 0)) {
            if (auto p = Adb::find()) adb.emplace(*p);
            std::lock_guard lock(sh.mtx);
            sh.adb_path = adb ? std::optional(adb->path()) : std::nullopt;
        }
        if (tick % 10 == 0) watcher_refresh_network(sh);

        auto vdd = query_virtual_display();
        auto displays = enumerate_displays();
        if (vdd.parked) std::erase_if(displays, [](const DisplayInfo& d) { return d.is_virtual; }); // waiting for a tablet
        std::vector<AdbDevice> devs;
        if (adb && code) adb->pair_wireless(*code);
        if (adb) devs = adb->devices();

        WatcherSyncState state = watcher_sync_devices(sh, std::move(vdd), std::move(displays), devs);
        for (const auto& d : devs) {
            if (d.state != "device" || !watcher_app_known(sh, *adb, d, state)) continue;
            if (d.usb) watcher_prepare_usb_device(sh, *adb, d, state);
        }
        {
            std::lock_guard lock(sh.mtx);
            sh.devices = std::move(devs);
        }

        std::unique_lock lock(sh.mtx);
        sh.cv.wait_for(lock, std::chrono::milliseconds(1500), [&] { return sh.quit || sh.watch_now; });
        if (sh.quit) break;
        sh.watch_now = false;
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

// False if the window is minimized or completely covered by others: nothing to draw then.
bool window_on_screen(HWND hwnd) {
    if (IsIconic(hwnd) || !IsWindowVisible(hwnd)) return false;
    RECT r{};
    if (!GetWindowRect(hwnd, &r)) return true;
    constexpr int kSteps = 6;
    for (int y = 0; y <= kSteps; ++y) {
        for (int x = 0; x <= kSteps; ++x) {
            const POINT p{r.left + 12 + (r.right - r.left - 24) * x / kSteps,
                          r.top + 12 + (r.bottom - r.top - 24) * y / kSteps};
            const HWND at = WindowFromPoint(p);
            if (at && GetAncestor(at, GA_ROOT) == hwnd) return true;
        }
    }
    return false;
}

std::vector<uint8_t> capture_gdi_thumbnail(RECT src, int tw, int th) {
    std::vector<uint8_t> px;
    HDC screen = GetDC(nullptr);
    if (!screen) return px;
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = tw;
    bi.bmiHeader.biHeight = -th; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = mem ? CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (bmp && bits) {
        HGDIOBJ old = SelectObject(mem, bmp);
        SetStretchBltMode(mem, HALFTONE);
        SetBrushOrgEx(mem, 0, 0, nullptr);
        if (StretchBlt(mem, 0, 0, tw, th, screen, src.left, src.top, src.right - src.left, src.bottom - src.top,
                       SRCCOPY)) {
            GdiFlush();
            px.resize(static_cast<size_t>(tw) * th * 4);
            std::memcpy(px.data(), bits, px.size());
            for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
        }
        SelectObject(mem, old);
    }
    if (bmp) DeleteObject(bmp);
    if (mem) DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return px;
}

// Twice a second, while the window is drawing the stage, takes a small GDI picture of the virtual
// monitor. It never touches the Desktop Duplication + encoder device.
void preview_loop(Shared& sh) {
    constexpr int kThumbW = 480;
    for (;;) {
        RECT src{};
        bool want = false;
        {
            std::unique_lock lock(sh.mtx);
            sh.cv.wait_for(lock, std::chrono::milliseconds(500), [&] { return sh.quit; });
            if (sh.quit) return;
            want = Clock::now() - sh.preview_wanted < std::chrono::seconds(1);
            for (const auto& d : sh.displays) {
                if (d.is_virtual) {
                    src = RECT{d.left, d.top, d.left + d.width, d.top + d.height};
                    break;
                }
            }
        }
        const int sw = src.right - src.left;
        const int shh = src.bottom - src.top;
        if (!want || sw <= 0 || shh <= 0) continue;
        const int tw = kThumbW;
        const int th = std::max(1, tw * shh / sw);

        std::vector<uint8_t> px = capture_gdi_thumbnail(src, tw, th);
        if (px.empty()) continue;

        std::lock_guard lock(sh.mtx);
        sh.preview_px = std::move(px);
        sh.preview_w = tw;
        sh.preview_h = th;
        ++sh.preview_seq;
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

constexpr Palette dark_palette() {
    return {
        true,
        rgb(11, 13, 16),          // #0B0D10 canvas
        rgb(18, 21, 26),          // #12151A surface
        rgb(7, 9, 11),            // #07090B well
        rgb(26, 30, 37),          // #1A1E25 surface_hi
        rgb(37, 42, 51),          // #252A33 border
        rgb(238, 241, 244),       // #EEF1F4 text
        rgb(125, 134, 147),       // #7D8693 muted
        rgb(111, 216, 242),       // #6FD8F2 accent (crystal cyan)
        rgb(166, 235, 250),       // #A6EBFA accent_hi
        rgb(111, 216, 242, 0.14f),
        rgb(4, 33, 42),           // #04212A on_accent
        rgb(91, 228, 155),        // #5BE49B ok
        rgb(245, 185, 74),        // #F5B94A warn
        rgb(255, 107, 107),       // #FF6B6B danger
        rgb(214, 69, 69),         // #D64545 danger_dk
        RGB(11, 13, 16),
    };
}

constexpr Palette light_palette() {
    return {
        false,
        rgb(243, 245, 247),       // #F3F5F7 canvas
        rgb(255, 255, 255),       // #FFFFFF surface
        rgb(233, 237, 241),       // #E9EDF1 well
        rgb(227, 232, 237),       // #E3E8ED surface_hi
        rgb(203, 211, 219),       // #CBD3DB border
        rgb(14, 19, 24),          // #0E1318 text
        rgb(91, 102, 114),        // #5B6672 muted
        rgb(10, 126, 164),        // #0A7EA4 accent
        rgb(11, 147, 191),        // #0B93BF accent_hi
        rgb(10, 126, 164, 0.12f),
        rgb(255, 255, 255),       // #FFFFFF on_accent
        rgb(21, 128, 61),         // #15803D ok
        rgb(180, 83, 9),          // #B45309 warn
        rgb(220, 38, 38),         // #DC2626 danger
        rgb(185, 28, 28),         // #B91C1C danger_dk
        RGB(243, 245, 247),
    };
}

void apply_window_theme(HWND hwnd, const Palette& p) {
    const BOOL dark = p.is_dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR (Win11) */, &p.caption_ref, sizeof(p.caption_ref));
}

void apply_style(float scale, const Palette& p) {
    ImGuiStyle& s = ImGui::GetStyle();
    s = ImGuiStyle();
    s.FontSizeBase = 16.0f;
    s.WindowPadding = ImVec2(22, 18);
    s.FramePadding = ImVec2(10, 7);
    s.ItemSpacing = ImVec2(10, 9);
    s.ItemInnerSpacing = ImVec2(8, 6);
    s.ChildRounding = 8;
    s.FrameRounding = 5;
    s.GrabRounding = 4;
    s.PopupRounding = 6;
    s.ScrollbarRounding = 6;
    s.ScrollbarSize = 8;
    s.WindowBorderSize = 0;
    s.ChildBorderSize = 1;
    s.PopupBorderSize = 1;
    s.FrameBorderSize = 0;
    s.GrabMinSize = 12;
    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg] = p.canvas;
    c[ImGuiCol_ChildBg] = p.well;
    c[ImGuiCol_PopupBg] = p.surface;
    c[ImGuiCol_Border] = p.border;
    c[ImGuiCol_Text] = p.text;
    c[ImGuiCol_TextDisabled] = p.muted;
    c[ImGuiCol_FrameBg] = p.surface_hi;
    c[ImGuiCol_FrameBgHovered] = p.is_dark ? rgb(36, 41, 50) : rgb(216, 222, 229);
    c[ImGuiCol_FrameBgActive] = p.is_dark ? rgb(44, 50, 61) : rgb(205, 212, 220);
    c[ImGuiCol_Button] = p.surface_hi;
    c[ImGuiCol_ButtonHovered] = p.is_dark ? rgb(36, 41, 50) : rgb(216, 222, 229);
    c[ImGuiCol_ButtonActive] = p.is_dark ? rgb(44, 50, 61) : rgb(205, 212, 220);
    c[ImGuiCol_Header] = p.accent_soft;
    c[ImGuiCol_HeaderHovered] = p.surface_hi;
    c[ImGuiCol_HeaderActive] = p.accent_soft;
    c[ImGuiCol_CheckMark] = p.accent;
    c[ImGuiCol_SliderGrab] = p.accent;
    c[ImGuiCol_SliderGrabActive] = p.accent_hi;
    c[ImGuiCol_Separator] = p.border;
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = p.border;
    c[ImGuiCol_ScrollbarGrabHovered] = p.muted;
    c[ImGuiCol_TextSelectedBg] = p.accent_soft;
    c[ImGuiCol_NavCursor] = p.accent;
    s.ScaleAllSizes(scale);
    s.FontScaleDpi = scale;
}

Fonts load_fonts() {
    ImGuiIO& io = ImGui::GetIO();
    Fonts f;
    auto load = [&](const wchar_t* wpath, const char* path) -> ImFont* {
        std::error_code ec;
        return std::filesystem::exists(wpath, ec) ? io.Fonts->AddFontFromFileTTF(path, 16.0f) : nullptr;
    };
    f.body = load(L"C:\\Windows\\Fonts\\segoeui.ttf", "C:\\Windows\\Fonts\\segoeui.ttf");
    if (!f.body) f.body = io.Fonts->AddFontDefault();
    f.bold = load(L"C:\\Windows\\Fonts\\seguisb.ttf", "C:\\Windows\\Fonts\\seguisb.ttf");
    if (!f.bold) f.bold = f.body;
    f.din = load(L"C:\\Windows\\Fonts\\bahnschrift.ttf", "C:\\Windows\\Fonts\\bahnschrift.ttf");
    if (!f.din) f.din = f.bold;
    f.mono = load(L"C:\\Windows\\Fonts\\CascadiaMono.ttf", "C:\\Windows\\Fonts\\CascadiaMono.ttf");
    if (!f.mono) f.mono = load(L"C:\\Windows\\Fonts\\consola.ttf", "C:\\Windows\\Fonts\\consola.ttf");
    if (!f.mono) f.mono = f.body;
    return f;
}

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
            mmi->ptMinTrackSize.x = static_cast<LONG>(520 * g_dpi_scale);
            mmi->ptMinTrackSize.y = static_cast<LONG>(560 * g_dpi_scale);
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
        case WM_ENDSESSION: // Windows se apaga con SideGlass abierto: que no arranque con el monitor prendido
            if (wp && load_settings().auto_display) {
                std::string err;
                turn_off_virtual_display(err);
            }
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// One instance only: a second launch brings the existing window to the front.
bool acquire_single_instance(HANDLE& single) {
    single = CreateMutexW(nullptr, TRUE, L"Local\\SideGlassHost");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(kWindowClass, nullptr)) {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        } else {
            MessageBoxW(nullptr, L"SideGlass todavía está terminando una tarea. Probá de nuevo en un momento.",
                        L"SideGlass", MB_ICONINFORMATION);
        }
        return false;
    }
    return true;
}

HWND create_gui_window(HINSTANCE inst, const Palette& init_pal) {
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

    const int w = static_cast<int>(720 * g_dpi_scale);
    const int h = std::min<int>(static_cast<int>(800 * g_dpi_scale), (mi.rcWork.bottom - mi.rcWork.top) - 40);
    const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
    const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;

    HWND hwnd = CreateWindowExW(0, kWindowClass, L"SideGlass", WS_OVERLAPPEDWINDOW, x, y, w, h, nullptr, nullptr, inst,
                                nullptr);
    apply_window_theme(hwnd, init_pal);
    return hwnd;
}

Fonts init_imgui_context(HWND hwnd, const Palette& init_pal) {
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
    return fonts;
}

bool render_gui_frame(HWND hwnd, Panel& panel) {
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
    if (FAILED(g_gfx.device->GetDeviceRemovedReason())) { // la placa se reinició: se abre de nuevo
        std::cout << "[gui] La placa de video se reinició: vuelvo a abrir SideGlass.\n";
        return false;
    }
    if (!g_gfx.rtv) {
        Sleep(100);
        return true;
    }
    g_gfx.ctx->OMSetRenderTargets(1, &g_gfx.rtv, nullptr);
    g_gfx.ctx->ClearRenderTargetView(g_gfx.rtv, clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    g_gfx.swap->Present(1, 0);
    return true;
}

// Returns true if the GPU device was lost and the window should reopen.
bool run_gui_loop(HWND hwnd, Panel& panel) {
    bool done = false;
    bool hidden = false;
    auto active_until = Clock::now() + std::chrono::seconds(1);
    Clock::time_point last_draw{};
    while (!done) {
        // Drawing the window costs more than streaming: only when something changes. ~60 fps right after
        // input (ImGui needs a few frames to settle) or while the stage animates, when the live picture
        // brings a new one, and otherwise 4 times per second for the numbers.
        const auto loop_start = Clock::now();
        const bool busy = panel.animating() || loop_start < active_until;
        const DWORD wait_ms = hidden ? 500 : (busy ? 15 : 240);
        const HANDLE new_frame = panel.preview_event();
        MsgWaitForMultipleObjects(1, &new_frame, FALSE, wait_ms, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            active_until = Clock::now() + std::chrono::milliseconds(300);
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done || panel.restart_updated()) break;
        panel.tick();
        hidden = !window_on_screen(hwnd);
        if (hidden) {
            panel.pause_preview();
            continue;
        }
        const bool new_picture = panel.poll_preview();
        if (!new_picture && !panel.animating() && Clock::now() >= active_until &&
            Clock::now() - last_draw < std::chrono::milliseconds(230)) {
            continue;
        }
        last_draw = Clock::now();
        if (!render_gui_frame(hwnd, panel)) return true;
    }
    return false;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Shared helpers declared in gui_panel.hpp
// ---------------------------------------------------------------------------------------------

// Decoder limits of the last tablet; until one connects, 1080p (every Android decodes it).
ClientHello tablet_limits(const Settings& s) {
    ClientHello limits{};
    limits.max_width = static_cast<uint16_t>(s.tablet_max_w > 0 ? s.tablet_max_w : 1920);
    limits.max_height = static_cast<uint16_t>(s.tablet_max_h > 0 ? s.tablet_max_h : 1088);
    limits.max_blocks_per_frame = static_cast<uint32_t>(s.tablet_max_w > 0 ? s.tablet_max_blocks : 8160);
    return limits;
}

Settings load_settings() {
    Settings s;
    std::ifstream f(settings_path());
    std::string line;
    while (std::getline(f, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        if (k == "display_id") {
            s.display_id = line.substr(eq + 1);
            continue;
        }
        int v = 0;
        try {
            v = std::stoi(line.substr(eq + 1));
        } catch (...) {
            continue;
        }
        if (k == "fps") s.fps = (v == 30) ? 30 : (v >= 90 ? 90 : 60);
        else if (k == "bitrate_mbps") s.bitrate_mbps = std::clamp(v, 4, 50);
        else if (k == "encoder") s.encoder = std::clamp(v, 0, 3);
        else if (k == "keep_hdr") s.keep_hdr = v != 0;
        else if (k == "auto_display") s.auto_display = v != 0;
        else if (k == "auto_usb") s.auto_usb = v != 0;
        else if (k == "autostart") s.autostart = v != 0;
        else if (k == "theme") s.theme = std::clamp(v, 0, 2);
        else if (k == "tablet_w_mm") s.tablet_w_mm = std::clamp(v, 0, 1000);
        else if (k == "tablet_h_mm") s.tablet_h_mm = std::clamp(v, 0, 1000);
        else if (k == "tablet_max_w") s.tablet_max_w = std::clamp(v, 0, 16384);
        else if (k == "tablet_max_h") s.tablet_max_h = std::clamp(v, 0, 16384);
        else if (k == "tablet_max_blocks") s.tablet_max_blocks = std::clamp(v, 0, 1'000'000);
        else if (k == "check_updates") s.check_updates = v != 0;
        else if (k == "tour_done") s.tour_done = v != 0;
    }
    if (s.tablet_w_mm > 0) s.tour_done = true; // a tablet already connected once: no need
    return s;
}

void save_settings(const Settings& s) {
    std::ofstream f(settings_path(), std::ios::trunc);
    f << "fps=" << s.fps << "\nbitrate_mbps=" << s.bitrate_mbps << "\nencoder=" << s.encoder
      << "\ndisplay_id=" << s.display_id << "\nkeep_hdr=" << (s.keep_hdr ? 1 : 0)
      << "\nauto_display=" << (s.auto_display ? 1 : 0) << "\nauto_usb=" << (s.auto_usb ? 1 : 0)
      << "\nautostart=" << (s.autostart ? 1 : 0) << "\ntheme=" << s.theme << "\ntablet_w_mm=" << s.tablet_w_mm
      << "\ntablet_h_mm=" << s.tablet_h_mm << "\ntablet_max_w=" << s.tablet_max_w
      << "\ntablet_max_h=" << s.tablet_max_h << "\ntablet_max_blocks=" << s.tablet_max_blocks
      << "\ncheck_updates=" << (s.check_updates ? 1 : 0) << "\ntour_done=" << (s.tour_done ? 1 : 0) << "\n";
}

HostConfig to_config(const Settings& s) {
    HostConfig c;
    c.fps = static_cast<uint16_t>(s.fps);
    c.bitrate_bps = static_cast<uint32_t>(s.bitrate_mbps) * 1'000'000u;
    c.encoder = s.encoder == 1   ? EncoderBackend::Amf
                : s.encoder == 2 ? EncoderBackend::MediaFoundation
                : s.encoder == 3 ? EncoderBackend::Nvenc
                                 : EncoderBackend::Auto;
    c.requested_display_id = s.display_id;
    c.keep_hdr = s.keep_hdr;
    c.auto_display = s.auto_display;
    c.key = s.key;
    return c;
}

std::string upper_ascii(std::string s) {
    for (auto& c : s) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return s;
}

Palette resolve_palette(int theme_setting) {
    const bool use_dark = (theme_setting == 1) || (theme_setting == 0 && system_prefers_dark());
    return use_dark ? dark_palette() : light_palette();
}

// Copia un secreto pidiéndole a Windows que no lo guarde en el historial (Win+V) ni lo sincronice.
// Si no se pueden marcar esas exclusiones, no se copia.
bool copy_secret(HWND owner, const std::string& text) {
    if (!OpenClipboard(owner)) return false;
    auto put = [](UINT format, const void* data, size_t size) {
        HGLOBAL mem = format ? GlobalAlloc(GMEM_MOVEABLE, size) : nullptr;
        if (!mem) return false;
        void* dst = GlobalLock(mem);
        if (dst) {
            std::memcpy(dst, data, size);
            GlobalUnlock(mem);
            if (SetClipboardData(format, mem)) return true; // desde acá la memoria es de Windows
        }
        GlobalFree(mem);
        return false;
    };
    const DWORD no = 0;
    const std::wstring wide = widen(text);
    const bool ok = EmptyClipboard() &&
                    put(RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing"), &no, sizeof(no)) &&
                    put(RegisterClipboardFormatW(L"CanIncludeInClipboardHistory"), &no, sizeof(no)) &&
                    put(RegisterClipboardFormatW(L"CanUploadToCloudClipboard"), &no, sizeof(no)) &&
                    put(CF_UNICODETEXT, wide.c_str(), (wide.size() + 1) * sizeof(wchar_t));
    CloseClipboard();
    return ok;
}

void Shared::set_notice(std::string text, bool error) {
    std::lock_guard lock(mtx);
    notice = std::move(text);
    notice_error = error;
    notice_at = Clock::now();
    std::cout << (error ? "[gui] ERROR: " : "[gui] ") << notice << "\n";
}

bool Gfx::create(HWND hwnd) {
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
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd,
                                           &swap, &device, &got, &ctx);
    }
    if (FAILED(hr)) return false;
    create_rtv();
    return true;
}

void Gfx::create_rtv() {
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&back)))) {
        device->CreateRenderTargetView(back, nullptr, &rtv);
        back->Release();
    }
}

void Gfx::release_rtv() {
    if (rtv) {
        rtv->Release();
        rtv = nullptr;
    }
}

void Gfx::resize(UINT w, UINT h) {
    if (!swap || w == 0 || h == 0) return;
    release_rtv();
    swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0);
    create_rtv();
}

void Gfx::destroy() {
    release_rtv();
    if (swap) swap->Release();
    if (ctx) ctx->Release();
    if (device) device->Release();
    swap = nullptr;
    ctx = nullptr;
    device = nullptr;
}

// ---------------------------------------------------------------------------------------------
// Panel core methods
// ---------------------------------------------------------------------------------------------
Panel::Panel(Shared& sh, HostServer& server, Settings& settings, Fonts fonts)
    : sh_(sh), server_(server), settings_(settings), fonts_(fonts), palette_(resolve_palette(settings.theme)) {
    if (!settings_.tour_done) tour_ = TourStep::Ask;
}

void Panel::release_gpu() {
    preview_.stop();
    if (preview_srv_) preview_srv_->Release();
    if (preview_tex_) preview_tex_->Release();
    preview_srv_ = nullptr;
    preview_tex_ = nullptr;
    tex_w_ = tex_h_ = 0;
}

void Panel::start_server() {
    std::string err;
    if (server_.start(to_config(settings_), err)) {
        set_running(true);
    } else {
        sh_.set_notice("No se pudo iniciar: " + err, true);
    }
}

void Panel::stop_server() {
    server_.stop();
    set_running(false);
    post_task("Cerrando el túnel USB", [this] {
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
        for (const auto& s : serials) {
            if (server_.running()) return; // ya se volvió a iniciar: ese túnel es el nuevo
            adb.remove_reverse(s, kDefaultStreamPort);
        }
    });
    if (waits_off()) {
        post_task("Apagando el monitor virtual", [this] {
            if (server_.running()) return;
            std::string err;
            if (!turn_off_virtual_display(err)) std::cout << "[gui] " << err << "\n";
        });
    }
}

// The virtual monitor is off on purpose while there is no tablet.
bool Panel::waits_off() const { return to_config(settings_).manages_display(); }

void Panel::restart_server() {
    server_.stop();
    set_running(false);
    start_server();
}

void Panel::sync_live_stats(const LiveStats& st) {
    if (st.alert_id != last_alert_ && !st.alert.empty()) sh_.set_notice(st.alert, true);
    last_alert_ = st.alert_id;
    if (st.state == LiveStats::State::Streaming && st.decoder_max_w > 0 &&
        (settings_.tablet_max_w != st.decoder_max_w || settings_.tablet_max_h != st.decoder_max_h)) {
        settings_.tablet_max_w = st.decoder_max_w;
        settings_.tablet_max_h = st.decoder_max_h;
        settings_.tablet_max_blocks = static_cast<int>(st.decoder_max_blocks);
        save_settings(settings_);
    }
    if (st.state == LiveStats::State::Streaming && st.screen_w_mm > 0 && st.screen_h_mm > 0 &&
        (settings_.tablet_w_mm != st.screen_w_mm || settings_.tablet_h_mm != st.screen_h_mm)) {
        settings_.tablet_w_mm = st.screen_w_mm;
        settings_.tablet_h_mm = st.screen_h_mm;
        save_settings(settings_); // only the file: the stream config did not change
    }
    if (st.sample_id != last_sample_ && st.state == LiveStats::State::Streaming) {
        last_sample_ = st.sample_id;
        fps_hist_[hist_pos_] = static_cast<float>(st.fps);
        hist_pos_ = (hist_pos_ + 1) % kHist;
        if (hist_count_ < kHist) ++hist_count_;
    }
}

void Panel::draw() {
    poll_log();
    const Snap s = snapshot();
    update_live_preview(s);
    update_preview_texture();
    const LiveStats st = server_.stats();
    sync_live_stats(st);

    update_tour(st, s);
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("##root", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PushFont(fonts_.body, 0.0f);
    draw_topbar(st);
    ImGui::Dummy(ImVec2(0, dp(6)));
    const float avail_w = ImGui::GetContentRegionAvail().x;
    if (avail_w >= dp(1080)) {
        // Wide window: the stage takes the left and the full height; the rest is a column.
        const float side_w = std::clamp(avail_w * 0.34f, dp(420), dp(560));
        const float gap = dp(28);
        const float h = std::max(dp(320), ImGui::GetContentRegionAvail().y - dp(2));
        draw_stage(st, s, avail_w - side_w - gap, h);
        ImGui::SameLine(0, gap);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        if (ImGui::BeginChild("##side", ImVec2(side_w, h))) {
            draw_notice(s);
            draw_telemetry(st, s);
            ImGui::Dummy(ImVec2(0, dp(8)));
            draw_sections(st, s);
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    } else {
        // Height follows the shape of the arrangement (taller when the tablet is above/below).
        const float fit_h = (avail_w - dp(160)) * layout_aspect_ + dp(122);
        draw_stage(st, s, avail_w, std::clamp(fit_h, dp(260), dp(520)));
        draw_notice(s);
        draw_telemetry(st, s);
        ImGui::Dummy(ImVec2(0, dp(8)));
        draw_sections(st, s);
    }
    ImGui::PopFont();
    ImGui::End();
    draw_tour(st, s);
}

// Deferred restart requested from a worker (resolution change) or a button.
void Panel::tick() {
    if (restart_pending_.exchange(false) && server_.running()) restart_server();
}

const AdbDevice* Panel::Snap::usb() const {
    for (const auto& d : devices) {
        if (d.usb && d.state == "device") return &d;
    }
    return nullptr;
}

const AdbDevice* Panel::Snap::pending_usb() const {
    for (const auto& d : devices) {
        if (d.usb && d.state != "device") return &d;
    }
    return nullptr;
}

bool Panel::Snap::needs_setup() const {
    return !vdd.driver_present || (firewall_ok.has_value() && !*firewall_ok);
}

Panel::Snap Panel::snapshot() {
    Snap s;
    std::lock_guard lock(sh_.mtx);
    s.vdd = sh_.vdd;
    s.displays = sh_.displays;
    s.devices = sh_.devices;
    s.installed = sh_.app_installed;
    s.adb_path = sh_.adb_path;
    s.firewall_ok = sh_.firewall_ok;
    s.public_network = sh_.public_network;
    s.ips = sh_.ips;
    s.update_version = sh_.update_version;
    s.busy = sh_.busy;
    s.notice = sh_.notice;
    s.notice_error = sh_.notice_error;
    s.notice_at = sh_.notice_at;
    return s;
}

void Panel::set_running(bool r) {
    {
        std::lock_guard lock(sh_.mtx);
        sh_.server_running = r;
        sh_.auto_usb = settings_.auto_usb;
        sh_.watch_now = true;
        if (r) sh_.prepared.clear();
    }
    sh_.cv.notify_all();
    fps_hist_.fill(0);
    hist_count_ = 0;
}

void Panel::post_task(std::string label, std::function<void()> fn) {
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

void Panel::settings_changed() {
    save_settings(settings_);
    server_.update_config(to_config(settings_));
    std::lock_guard lock(sh_.mtx);
    sh_.auto_usb = settings_.auto_usb;
}

void Panel::poll_log() {
    std::vector<std::string> fresh;
    log_seq_ = LogSink::instance().copy_since(log_seq_, fresh);
    for (auto& l : fresh) {
        log_.push_back(std::move(l));
    }
    while (log_.size() > 1500) log_.pop_front();
}

// Live picture of the virtual monitor with Windows.Graphics.Capture (GPU). Falls back to the
// GDI thread if the API is not available.
void Panel::update_live_preview(const Snap& s) {
    const DisplayInfo* glass = nullptr;
    for (const auto& d : s.displays) {
        if (d.is_virtual) glass = &d;
    }
    // Not capturing if the last drawing did not show it (another section, scrolled away).
    if (!glass || use_gdi_ || !std::exchange(glass_seen_, false)) {
        if (preview_.running()) preview_.stop();
        return;
    }
    if (!preview_.running() || preview_device_ != glass->device_name) {
        preview_device_ = glass->device_name;
        HMONITOR mon = monitor_from_device_name(glass->device_name);
        std::string err;
        if (!mon) return;
        if (!MonitorPreview::supported() || !preview_.start(g_gfx.device, mon, err)) {
            std::cout << "[preview] Windows Graphics Capture no disponible (" << err << "); uso GDI.\n";
            use_gdi_ = true;
            return;
        }
    }
}

// Copies the newest GDI picture of the virtual monitor into a D3D11 texture.
void Panel::update_preview_texture() {
    std::vector<uint8_t> px;
    int w = 0, h = 0;
    {
        std::lock_guard lock(sh_.mtx);
        if (sh_.preview_seq == preview_seen_ || sh_.preview_px.empty()) return;
        preview_seen_ = sh_.preview_seq;
        px = sh_.preview_px;
        w = sh_.preview_w;
        h = sh_.preview_h;
    }
    if (!g_gfx.device) return;
    if (w != tex_w_ || h != tex_h_ || !preview_tex_) {
        release_gpu();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(w);
        td.Height = static_cast<UINT>(h);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_gfx.device->CreateTexture2D(&td, nullptr, &preview_tex_))) return;
        if (FAILED(g_gfx.device->CreateShaderResourceView(preview_tex_, nullptr, &preview_srv_))) {
            release_gpu();
            return;
        }
        tex_w_ = w;
        tex_h_ = h;
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(g_gfx.ctx->Map(preview_tex_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        const size_t row = static_cast<size_t>(w) * 4;
        for (int y = 0; y < h; ++y) {
            std::memcpy(static_cast<uint8_t*>(m.pData) + y * m.RowPitch, px.data() + y * row, row);
        }
        g_gfx.ctx->Unmap(preview_tex_, 0);
    }
}

void Panel::sh_preview_wanted() {
    std::lock_guard lock(sh_.mtx);
    sh_.preview_wanted = Clock::now();
}

// --- drawing helpers ---------------------------------------------------------------------
ImU32 Panel::u32(const ImVec4& c, float alpha) const {
    ImVec4 x = c;
    x.w *= alpha;
    return ImGui::ColorConvertFloat4ToU32(x);
}

float Panel::text_w(ImFont* f, float size_px, std::string_view t) {
    return f->CalcTextSizeA(size_px, FLT_MAX, 0.0f, t.data(), t.data() + t.size()).x;
}

// Draws text with extra letter spacing (dl == nullptr only measures). Returns the width.
float Panel::tracked(ImDrawList* dl, ImFont* font, float size_px, ImVec2 pos, ImU32 color, std::string_view text,
                     float tracking_px) {
    float x = pos.x;
    size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        size_t n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        n = std::min(n, text.size() - i);
        const char* b = text.data() + i;
        if (dl) dl->AddText(font, size_px, ImVec2(x, pos.y), color, b, b + n);
        x += font->CalcTextSizeA(size_px, FLT_MAX, 0.0f, b, b + n).x + tracking_px;
        i += n;
    }
    return text.empty() ? 0.0f : x - pos.x - tracking_px;
}

// Small uppercase label (Bahnschrift, tracked, muted by default).
float Panel::label(ImDrawList* dl, ImVec2 pos, std::string_view text, ImU32 color) {
    return tracked(dl, fonts_.din, dp(10.5f), pos, color, text, dp(1.3f));
}

float Panel::label_w(std::string_view text) { return tracked(nullptr, fonts_.din, dp(10.5f), {}, 0, text, dp(1.3f)); }

void Panel::dashed_line(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 c, float dash, float th) {
    const float len = std::hypot(b.x - a.x, b.y - a.y);
    if (len <= 0.0f) return;
    const float dx = (b.x - a.x) / len, dy = (b.y - a.y) / len;
    for (float t = 0.0f; t < len; t += dash * 2.0f) {
        const float t2 = std::min(len, t + dash);
        dl->AddLine(ImVec2(a.x + dx * t, a.y + dy * t), ImVec2(a.x + dx * t2, a.y + dy * t2), c, th);
    }
}

void Panel::dashed_rect(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 c, float dash, float th) {
    dashed_line(dl, a, ImVec2(b.x, a.y), c, dash, th);
    dashed_line(dl, ImVec2(b.x, a.y), b, c, dash, th);
    dashed_line(dl, b, ImVec2(a.x, b.y), c, dash, th);
    dashed_line(dl, ImVec2(a.x, b.y), a, c, dash, th);
}

// L-shaped corner marks just outside a rectangle, like a camera viewfinder.
void Panel::viewfinder(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 c, float off, float len, float th) {
    const float l = a.x - off, t = a.y - off, r = b.x + off, bt = b.y + off;
    dl->AddLine(ImVec2(l, t), ImVec2(l + len, t), c, th);
    dl->AddLine(ImVec2(l, t), ImVec2(l, t + len), c, th);
    dl->AddLine(ImVec2(r, t), ImVec2(r - len, t), c, th);
    dl->AddLine(ImVec2(r, t), ImVec2(r, t + len), c, th);
    dl->AddLine(ImVec2(l, bt), ImVec2(l + len, bt), c, th);
    dl->AddLine(ImVec2(l, bt), ImVec2(l, bt - len), c, th);
    dl->AddLine(ImVec2(r, bt), ImVec2(r - len, bt), c, th);
    dl->AddLine(ImVec2(r, bt), ImVec2(r, bt - len), c, th);
}

// Dimension line with end ticks. Horizontal: text centred on the line. Vertical: the text sits
// beside the line on the outer side (side < 0 left, > 0 right), one value per row.
void Panel::dimension(ImDrawList* dl, ImVec2 a, ImVec2 b, const std::string& text, int side) {
    const ImU32 c = u32(palette_.muted, 0.9f);
    const bool horiz = std::abs(b.y - a.y) < 0.5f;
    const float tick = dp(4);
    dl->AddLine(a, b, c, 1.0f);
    if (horiz) {
        dl->AddLine(ImVec2(a.x, a.y - tick), ImVec2(a.x, a.y + tick), c, 1.0f);
        dl->AddLine(ImVec2(b.x, b.y - tick), ImVec2(b.x, b.y + tick), c, 1.0f);
    } else {
        dl->AddLine(ImVec2(a.x - tick, a.y), ImVec2(a.x + tick, a.y), c, 1.0f);
        dl->AddLine(ImVec2(b.x - tick, b.y), ImVec2(b.x + tick, b.y), c, 1.0f);
    }
    const float fs = dp(11);
    const ImVec2 mid((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
    if (!horiz && side != 0) {
        std::vector<std::string> rows;
        for (size_t start = 0;;) {
            const size_t dot = text.find(" · ", start);
            rows.push_back(text.substr(start, dot == std::string::npos ? std::string::npos : dot - start));
            if (dot == std::string::npos) break;
            start = dot + std::strlen(" · ");
        }
        const float lh = fs + dp(3);
        float y = mid.y - lh * static_cast<float>(rows.size()) * 0.5f;
        for (const auto& r : rows) {
            const float rw = text_w(fonts_.din, fs, r);
            const float x = side > 0 ? a.x + dp(6) : a.x - dp(6) - rw;
            dl->AddText(fonts_.din, fs, ImVec2(x, y), c, r.c_str());
            y += lh;
        }
        return;
    }
    const float tw = text_w(fonts_.din, fs, text);
    dl->AddRectFilled(ImVec2(mid.x - tw * 0.5f - dp(4), mid.y - fs * 0.5f - dp(1)),
                      ImVec2(mid.x + tw * 0.5f + dp(4), mid.y + fs * 0.5f + dp(1)), u32(palette_.well));
    dl->AddText(fonts_.din, fs, ImVec2(mid.x - tw * 0.5f, mid.y - fs * 0.55f), c, text.c_str());
}

// El monitor y, delante, la tablet: la franja de color es el pedazo de escritorio que muestra.
void Panel::draw_logo_mark(ImDrawList* dl, ImVec2 p, float s) {
    const ImU32 line = u32(palette_.text);
    const float t = std::max(1.6f, s * 0.085f);
    const auto at = [&](float x, float y) { return ImVec2(p.x + s * x, p.y + s * y); };
    dl->AddRect(at(0.04f, 0.12f), at(0.74f, 0.62f), line, s * 0.04f, 0, t);
    dl->AddRectFilled(at(0.20f, 0.76f), at(0.47f, 0.85f), line);
    dl->AddRectFilled(at(0.56f, 0.36f), at(0.96f, 0.88f), u32(palette_.canvas), s * 0.04f);
    dl->AddRectFilled(at(0.60f, 0.40f), at(0.78f, 0.66f), u32(palette_.accent));
    dl->AddRect(at(0.56f, 0.36f), at(0.96f, 0.88f), line, s * 0.04f, 0, t);
}

void Panel::dim_text(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette_.muted);
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
}

void Panel::status_line(const ImVec4& dot, const std::string& text, const ImVec4* text_color) {
    const float r = dp(3.5f);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetTextLineHeight();
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + r, p.y + h * 0.5f), r, u32(dot));
    ImGui::Dummy(ImVec2(r * 2, h));
    ImGui::SameLine(0, dp(8));
    if (text_color) ImGui::PushStyleColor(ImGuiCol_Text, *text_color);
    ImGui::TextWrapped("%s", text.c_str());
    if (text_color) ImGui::PopStyleColor();
}

bool Panel::colored_button(const char* lbl, const ImVec4& base, const ImVec4& hover, const ImVec4& active,
                           const ImVec2& size, const ImVec4& text) {
    ImGui::PushStyleColor(ImGuiCol_Button, base);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, active);
    ImGui::PushStyleColor(ImGuiCol_Text, text);
    const bool r = ImGui::Button(lbl, size);
    ImGui::PopStyleColor(4);
    return r;
}

bool Panel::primary_button(const char* lbl) {
    return colored_button(lbl, palette_.accent, palette_.accent_hi, palette_.accent, ImVec2(0, 0), palette_.on_accent);
}

// Uppercase label on its own line inside a section (e.g. "USB", "WI-FI").
void Panel::sub_label(std::string_view text) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = label(ImGui::GetWindowDrawList(), p, text, u32(palette_.muted));
    ImGui::Dummy(ImVec2(w, dp(14)));
}

// Always black on white with a quiet zone, in both themes, so the camera reads it.
void Panel::draw_qr(const std::string& text, float max_side) {
    // Building the code is slow and the text rarely changes: it is kept between frames.
    if (text != qr_text_) {
        qr_code_ = qr::encode(text);
        qr_text_ = text;
    }
    const auto& code = qr_code_;
    if (!code) return;
    const float cell = std::floor(std::max(2.0f, max_side / static_cast<float>(code->size + 8)));
    const float side = cell * static_cast<float>(code->size + 8);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    auto* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + side, p.y + side), IM_COL32_WHITE);
    for (int y = 0; y < code->size; ++y) {
        for (int x = 0; x < code->size; ++x) {
            if (!code->dark(x, y)) continue;
            const ImVec2 a(p.x + (x + 4) * cell, p.y + (y + 4) * cell);
            dl->AddRectFilled(a, ImVec2(a.x + cell, a.y + cell), IM_COL32_BLACK);
        }
    }
    ImGui::Dummy(ImVec2(side, side));
}

// --- Top bar -----------------------------------------------------------------------------
void Panel::draw_topbar(const LiveStats& st) {
    auto* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    const float h = dp(36);

    const float logo = dp(24);
    draw_logo_mark(dl, ImVec2(p.x, p.y + (h - logo) * 0.5f), logo);
    const float wm = dp(17);
    float x = p.x + logo + dp(12);
    x += tracked(dl, fonts_.din, wm, ImVec2(x, p.y + (h - wm) * 0.5f - dp(1)), u32(palette_.text), "SIDEGLASS",
                 dp(3.4f));
    tracked(dl, fonts_.din, dp(11), ImVec2(x + dp(10), p.y + (h - dp(11)) * 0.5f), u32(palette_.muted), kVersionLabel,
            dp(0.5f));

    // Single action: INICIAR (filled cyan) / DETENER (red outline).
    const bool stopped = st.state == LiveStats::State::Stopped;
    const char* act = stopped ? "INICIAR" : "DETENER";
    const float afs = dp(12.5f);
    const float atw = tracked(nullptr, fonts_.din, afs, {}, 0, act, dp(1.8f));
    const float icon = dp(8);
    const float bw = atw + icon + dp(42);
    const ImVec2 b0(p.x + w - bw, p.y + dp(2));
    const ImVec2 b1(p.x + w, p.y + h - dp(2));
    ImGui::SetCursorScreenPos(b0);
    const bool clicked = ImGui::InvisibleButton("##primary", ImVec2(b1.x - b0.x, b1.y - b0.y));
    tour_mark(TourStep::Start);
    const bool hov = ImGui::IsItemHovered();
    if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    const ImVec4 fg = stopped ? palette_.on_accent : palette_.danger;
    if (stopped) {
        dl->AddRectFilled(b0, b1, u32(hov ? palette_.accent_hi : palette_.accent), dp(4));
    } else {
        dl->AddRectFilled(b0, b1, u32(palette_.danger, hov ? 0.16f : 0.06f), dp(4));
        dl->AddRect(b0, b1, u32(palette_.danger, 0.85f), dp(4), 0, dp(1.2f));
    }
    const float ix = b0.x + dp(16);
    const float cy = (b0.y + b1.y) * 0.5f;
    if (stopped) {
        dl->AddTriangleFilled(ImVec2(ix, cy - icon * 0.6f), ImVec2(ix, cy + icon * 0.6f), ImVec2(ix + icon, cy),
                              u32(fg));
    } else {
        dl->AddRectFilled(ImVec2(ix, cy - icon * 0.5f), ImVec2(ix + icon, cy + icon * 0.5f), u32(fg), dp(1));
    }
    tracked(dl, fonts_.din, afs, ImVec2(ix + icon + dp(10), cy - afs * 0.55f), u32(fg), act, dp(1.8f));
    if (clicked) {
        if (stopped) start_server();
        else stop_server();
    }

    // Status, to the left of the action.
    std::string status = "DETENIDO";
    ImVec4 sc = palette_.muted;
    if (st.state == LiveStats::State::Waiting) {
        status = "ESPERANDO TABLET";
        sc = palette_.warn;
    } else if (st.state == LiveStats::State::Streaming) {
        status = st.udp ? "EN VIVO · WI-FI" : "EN VIVO · USB";
        sc = palette_.ok;
    }
    const float sfs = dp(11.5f);
    const float sw = tracked(nullptr, fonts_.din, sfs, {}, 0, status, dp(1.5f));
    const float sx = b0.x - dp(22) - sw;
    float dot_a = 1.0f;
    if (st.state == LiveStats::State::Streaming) {
        dot_a = 0.55f + 0.45f * std::sin(static_cast<float>(ImGui::GetTime()) * 4.0f);
    }
    dl->AddCircleFilled(ImVec2(sx - dp(10), cy), dp(3.5f), u32(sc, dot_a));
    tracked(dl, fonts_.din, sfs, ImVec2(sx, cy - sfs * 0.55f), u32(sc), status, dp(1.5f));

    ImGui::SetCursorScreenPos(p);
    ImGui::Dummy(ImVec2(w, h));
}

void Panel::draw_notice(const Snap& s) {
    // Always takes one line so the layout does not jump.
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float lh = ImGui::GetTextLineHeight();
    ImGui::Dummy(ImVec2(0, dp(4)));
    std::string text;
    ImVec4 col = palette_.muted;
    if (!s.busy.empty()) {
        const int dots = static_cast<int>(ImGui::GetTime() * 3) % 4;
        text = s.busy + std::string(static_cast<size_t>(dots), '.');
        col = palette_.accent;
    } else if (!s.notice.empty() && Clock::now() - s.notice_at < std::chrono::seconds(s.notice_error ? 20 : 8)) {
        text = s.notice;
        col = s.notice_error ? palette_.danger : palette_.ok;
    }
    if (text.empty()) {
        ImGui::Dummy(ImVec2(0, lh));
    } else {
        auto* dl = ImGui::GetWindowDrawList();
        const float ty = p.y + dp(4) + ImGui::GetStyle().ItemSpacing.y;
        dl->AddLine(ImVec2(p.x, ty), ImVec2(p.x, ty + lh), u32(col), dp(2));
        ImGui::SetCursorScreenPos(ImVec2(p.x + dp(10), p.y + dp(4) + ImGui::GetStyle().ItemSpacing.y));
        ImGui::PushStyleColor(ImGuiCol_Text, col);
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopStyleColor();
    }
}

} // namespace twinscreen::gui_internal

namespace twinscreen {

int run_gui() {
    using namespace gui_internal;

    HANDLE single = nullptr;
    if (!acquire_single_instance(single)) return 0;

    LogSink::instance().install(false, "sideglass.log");
    // Sin expandir: la ruta real lleva el nombre de usuario y el registro se comparte al pedir soporte.
    std::cout << "[gui] SideGlass " SIDEGLASS_VERSION " - datos en %LOCALAPPDATA%\\SideGlass\n";

    Settings settings = load_settings();
    {
        std::string key_error;
        const auto key = load_or_create_key(app_data_dir() / "pairing.key", key_error);
        if (key) settings.key = *key;
        else std::cerr << "[gui] " << key_error << "\n"; // the server refuses to start without a key
    }
    const Palette init_pal = resolve_palette(settings.theme);

    HINSTANCE inst = GetModuleHandleW(nullptr);
    HWND hwnd = create_gui_window(inst, init_pal);
    if (!g_gfx.create(hwnd)) {
        MessageBoxW(nullptr, L"No se pudo iniciar Direct3D 11.", L"SideGlass", MB_ICONERROR);
        return 1;
    }
    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    const Fonts fonts = init_imgui_context(hwnd, init_pal);

    Shared shared;
    shared.auto_usb = settings.auto_usb;
    shared.pair_uri = pairing_uri(settings.key, get_local_hostname());
    HostServer server;
    Panel panel(shared, server, settings, fonts);
    std::jthread watcher([&] { watcher_loop(shared); });
    std::jthread tasks([&] { task_loop(shared); });
    std::jthread preview([&] { preview_loop(shared); });
    std::jthread cleanup(clean_update_leftovers);
    std::jthread updates;
    if (settings.check_updates) {
        updates = std::jthread([&] {
            if (const auto version = check_for_update()) {
                std::lock_guard lock(shared.mtx);
                shared.update_version = *version;
            }
        });
    }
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

    const bool device_lost = run_gui_loop(hwnd, panel);

    ShowWindow(hwnd, SW_HIDE);
    server.stop();
    const bool reopen = panel.restart_updated() || device_lost;
    if (!reopen && panel.waits_off()) {
        std::string off_err;
        turn_off_virtual_display(off_err);
    }
    {
        std::lock_guard lock(shared.mtx);
        shared.quit = true;
    }
    shared.cv.notify_all();
    watcher.join();
    preview.join();
    tasks.join(); // a running install/setup finishes first (bounded by its own timeout)
    if (updates.joinable()) updates.join(); // bounded by the request timeouts

    panel.release_gpu();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_gfx.destroy();
    DestroyWindow(hwnd);
    UnregisterClassW(kWindowClass, inst);
    if (single) CloseHandle(single);
    if (reopen) { // ya sin el mutex de instancia única
        ShellExecuteW(nullptr, L"open", exe_path().wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    return 0;
}

} // namespace twinscreen

#include "gui.hpp"

#include "adb.hpp"
#include "net_raii.hpp"
#include "app_paths.hpp"
#include "display_manager.hpp"
#include "host_server.hpp"
#include "log_sink.hpp"
#include "logic.hpp"
#include "preview_capture.hpp"
#include "process_util.hpp"
#include "qr.hpp"
#include "system_setup.hpp"
#include "tour.hpp"
#include "update_check.hpp"
#include "updater.hpp"
#include "version.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <d3d11.h>

#include "imgui.h"
#include "imgui_internal.h" // BringWindowToDisplayFront
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstring>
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
#include <string_view>
#include <thread>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace twinscreen {

namespace {

using Clock = std::chrono::steady_clock;
constexpr wchar_t kWindowClass[] = L"SideGlassHostWindow";
constexpr const char* kVersionLabel = "v" SIDEGLASS_VERSION;

// ---------------------------------------------------------------------------------------------
// Settings (%LOCALAPPDATA%\SideGlass\settings.ini)
// ---------------------------------------------------------------------------------------------
struct Settings {
    int fps = 60;
    int bitrate_mbps = 20;
    int encoder = 0;     // 0 auto, 1 AMF, 2 Media Foundation, 3 NVENC
    std::string display_id; // vacío = automática (monitor virtual)
    bool keep_hdr = false;
    bool auto_display = true; // virtual monitor on only while a tablet is connected
    bool auto_usb = true;  // open the app on the tablet when it is plugged in
    bool autostart = true; // start the server when the window opens
    int theme = 0;         // 0 auto (Windows), 1 dark, 2 light
    int tablet_w_mm = 0;   // last physical screen size the tablet reported (0 = never)
    int tablet_h_mm = 0;
    int tablet_max_w = 0; // decoder limits of the last tablet (0 = never)
    int tablet_max_h = 0;
    int tablet_max_blocks = 0;
    bool check_updates = true;
    bool tour_done = false; // the guided tour opens by itself until it is finished or closed
    Key key{};            // pairing key: lives in pairing.key (DPAPI), never in settings.ini
};

// Decoder limits of the last tablet; until one connects, 1080p (every Android decodes it).
ClientHello tablet_limits(const Settings& s) {
    ClientHello limits{};
    limits.max_width = static_cast<uint16_t>(s.tablet_max_w > 0 ? s.tablet_max_w : 1920);
    limits.max_height = static_cast<uint16_t>(s.tablet_max_h > 0 ? s.tablet_max_h : 1088);
    limits.max_blocks_per_frame = static_cast<uint32_t>(s.tablet_max_w > 0 ? s.tablet_max_blocks : 8160);
    return limits;
}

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
      << "\nauto_display=" << (s.auto_display ? 1 : 0)
      << "\nauto_usb=" << (s.auto_usb ? 1 : 0) << "\nautostart=" << (s.autostart ? 1 : 0)
      << "\ntheme=" << s.theme << "\ntablet_w_mm=" << s.tablet_w_mm << "\ntablet_h_mm=" << s.tablet_h_mm
      << "\ntablet_max_w=" << s.tablet_max_w << "\ntablet_max_h=" << s.tablet_max_h
      << "\ntablet_max_blocks=" << s.tablet_max_blocks << "\ncheck_updates=" << (s.check_updates ? 1 : 0)
      << "\ntour_done=" << (s.tour_done ? 1 : 0) << "\n";
}

HostConfig to_config(const Settings& s) {
    HostConfig c;
    c.fps = static_cast<uint16_t>(s.fps);
    c.bitrate_bps = static_cast<uint32_t>(s.bitrate_mbps) * 1'000'000u;
    c.encoder = s.encoder == 1 ? EncoderBackend::Amf
              : s.encoder == 2 ? EncoderBackend::MediaFoundation
              : s.encoder == 3 ? EncoderBackend::Nvenc
                               : EncoderBackend::Auto;
    c.requested_display_id = s.display_id;
    c.keep_hdr = s.keep_hdr;
    c.auto_display = s.auto_display;
    c.key = s.key;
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

std::string upper_ascii(std::string s) {
    for (auto& c : s) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return s;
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
    bool find_adb = false;                    // just downloaded: look now
    std::optional<WirelessPair> wireless_pair; // QR on screen, waiting for a tablet to read it
    std::vector<AdbDevice> devices;
    std::map<std::string, bool> app_installed;
    std::set<std::string> prepared; // USB devices with tunnel + app launched for this server run
    bool server_running = false;
    bool auto_usb = true;
    std::string pair_uri;                // handed to USB tablets through adb
    bool public_network = false;
    std::vector<std::string> ips;        // direcciones de esta PC en la red
    std::string update_version;          // newer release on GitHub ("" = none known)

    VirtualDisplayStatus vdd;
    std::vector<DisplayInfo> displays; // active Windows displays with desktop coordinates
    std::optional<bool> firewall_ok;

    // Small picture of the virtual monitor for the window (filled by preview_loop with GDI,
    // outside the capture/encode path). BGRA, top-down.
    std::vector<uint8_t> preview_px;
    int preview_w = 0;
    int preview_h = 0;
    uint64_t preview_seq = 0;
    Clock::time_point preview_wanted{}; // the UI asks for pictures while it is drawing them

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
        if (tick % 10 == 0) {
            const bool is_public = public_network_warning();
            auto ips = local_ipv4_addresses();
            std::lock_guard lock(sh.mtx);
            sh.ips = std::move(ips);
            sh.public_network = is_public;
        }
        auto vdd = query_virtual_display();
        auto displays = enumerate_displays();
        if (vdd.parked) std::erase_if(displays, [](const DisplayInfo& d) { return d.is_virtual; }); // waiting for a tablet
        std::vector<AdbDevice> devs;
        if (adb && code) adb->pair_wireless(*code);
        if (adb) devs = adb->devices();

        bool running = false, auto_usb = false;
        std::string pair_uri;
        std::map<std::string, bool> installed;
        std::set<std::string> prepared;
        {
            std::lock_guard lock(sh.mtx);
            sh.vdd = std::move(vdd);
            sh.displays = std::move(displays);
            running = sh.server_running;
            auto_usb = sh.auto_usb;
            pair_uri = sh.pair_uri;
            // Al desenchufarla también se olvida si tenía la app: puede haberla instalado mientras tanto.
            std::erase_if(sh.app_installed, [&](const auto& known) {
                return std::none_of(devs.begin(), devs.end(), [&](const AdbDevice& d) { return d.serial == known.first; });
            });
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
                const auto found = adb->app_installed(d.serial);
                if (!found) continue; // se vuelve a preguntar en la próxima vuelta
                installed[d.serial] = *found;
                std::lock_guard lock(sh.mtx);
                sh.app_installed[d.serial] = *found;
            }
            if (running && auto_usb && !prepared.contains(d.serial) && installed[d.serial]) {
                std::string err;
                const auto version = adb->app_version(d.serial);
                if (version == SIDEGLASS_VERSION) { // already on the tablet: the copy on the PC is not needed
                    std::error_code ec;
                    std::filesystem::remove(local_apk(), ec);
                }
                const bool paired = adb->pair(d.serial, pair_uri);
                const bool ok = adb->reverse(d.serial, kDefaultStreamPort, err) &&
                                adb->launch_app(d.serial, kDefaultStreamPort, err);
                {
                    std::lock_guard lock(sh.mtx);
                    sh.prepared.insert(d.serial); // once per plug-in, even on error (no retry storm)
                }
                if (!version.empty() && version != SIDEGLASS_VERSION) {
                    sh.set_notice(std::format("La app de la tablet es {} y este programa {}: tocá Actualizar app "
                                              "en la sección Tablet.", version, SIDEGLASS_VERSION), true);
                } else if (ok && !paired) {
                    sh.set_notice("No se pudo emparejar por USB: emparejá con el QR (sección Tablet).", true);
                } else {
                    sh.set_notice(ok ? std::format("Tablet USB lista ({}): app abierta.",
                                                   d.model.empty() ? d.serial : d.model)
                                     : "No se pudo abrir la app por USB: " + err,
                                  !ok);
                }
            }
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
            const POINT p{r.left + 12 + (r.right - r.left - 24) * x / kSteps, r.top + 12 + (r.bottom - r.top - 24) * y / kSteps};
            const HWND at = WindowFromPoint(p);
            if (at && GetAncestor(at, GA_ROOT) == hwnd) return true;
        }
    }
    return false;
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

        std::vector<uint8_t> px;
        HDC screen = GetDC(nullptr);
        if (!screen) continue;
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
            if (StretchBlt(mem, 0, 0, tw, th, screen, src.left, src.top, sw, shh, SRCCOPY)) {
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

// ---------------------------------------------------------------------------------------------
// Look & feel — optical instrument: graphite + crystal cyan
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
    ImVec4 warn;
    ImVec4 danger;
    ImVec4 danger_dk;
    COLORREF caption_ref;
};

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

struct Fonts {
    ImFont* body = nullptr; // Segoe UI: running text
    ImFont* bold = nullptr; // Segoe UI Semibold
    ImFont* din = nullptr;  // Bahnschrift: wordmark, labels and readouts
    ImFont* mono = nullptr; // Cascadia Mono: log
};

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

float dp(float v) { return v * g_dpi_scale; }

// ---------------------------------------------------------------------------------------------
// The panel
// ---------------------------------------------------------------------------------------------
class Panel {
public:
    bool restart_updated() const { return restart_updated_; }
    Panel(Shared& sh, HostServer& server, Settings& settings, Fonts fonts)
        : sh_(sh), server_(server), settings_(settings), fonts_(fonts), palette_(resolve_palette(settings.theme)) {
        if (!settings_.tour_done) tour_ = TourStep::Ask;
    }

    const Palette& palette() const { return palette_; }
    bool consume_theme_dirty() { return std::exchange(theme_dirty_, false); }
    void refresh_palette() { palette_ = resolve_palette(settings_.theme); }

    void release_gpu() {
        preview_.stop();
        if (preview_srv_) preview_srv_->Release();
        if (preview_tex_) preview_tex_->Release();
        preview_srv_ = nullptr;
        preview_tex_ = nullptr;
        tex_w_ = tex_h_ = 0;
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
    bool waits_off() const { return to_config(settings_).manages_display(); }

    void restart_server() {
        server_.stop();
        set_running(false);
        start_server();
    }

    // Redraw often while the live picture runs or the stage is animating.
    bool animating() const { return animating_; }
    // Takes the newest picture of the virtual monitor. True if there is something new to draw.
    bool poll_preview() { return preview_.update(g_gfx.ctx); }
    HANDLE preview_event() const { return preview_.frame_event(); }
    void pause_preview() { preview_.stop(); }

    void draw() {
        poll_log();
        const Snap s = snapshot();
        update_live_preview(s);
        update_preview_texture();
        const LiveStats st = server_.stats();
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
    void tick() {
        if (restart_pending_.exchange(false) && server_.running()) restart_server();
    }

private:
    static constexpr int kHist = 90;

    struct Snap {
        VirtualDisplayStatus vdd;
        std::vector<DisplayInfo> displays;
        std::vector<AdbDevice> devices;
        std::map<std::string, bool> installed;
        std::optional<std::filesystem::path> adb_path;
        std::optional<bool> firewall_ok;
        bool public_network = false;
        std::vector<std::string> ips;
        std::string update_version;
        std::string busy;
        std::string notice;
        bool notice_error = false;
        Clock::time_point notice_at{};
        const AdbDevice* usb() const {
            for (const auto& d : devices) {
                if (d.usb && d.state == "device") return &d;
            }
            return nullptr;
        }
        const AdbDevice* pending_usb() const {
            for (const auto& d : devices) {
                if (d.usb && d.state != "device") return &d;
            }
            return nullptr;
        }
        bool needs_setup() const {
            return !vdd.driver_present || (firewall_ok.has_value() && !*firewall_ok);
        }
    };

    Snap snapshot() {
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
        hist_count_ = 0;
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

    void poll_log() {
        std::vector<std::string> fresh;
        log_seq_ = LogSink::instance().copy_since(log_seq_, fresh);
        for (auto& l : fresh) {
            log_.push_back(std::move(l));
        }
        while (log_.size() > 1500) log_.pop_front();
    }

    // Live picture of the virtual monitor with Windows.Graphics.Capture (GPU). Falls back to the
    // GDI thread if the API is not available.
    void update_live_preview(const Snap& s) {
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
    void update_preview_texture() {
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

    // --- drawing helpers ---------------------------------------------------------------------
    ImU32 u32(const ImVec4& c, float alpha = 1.0f) const {
        ImVec4 x = c;
        x.w *= alpha;
        return ImGui::ColorConvertFloat4ToU32(x);
    }

    static float text_w(ImFont* f, float size_px, std::string_view t) {
        return f->CalcTextSizeA(size_px, FLT_MAX, 0.0f, t.data(), t.data() + t.size()).x;
    }

    // Draws text with extra letter spacing (dl == nullptr only measures). Returns the width.
    static float tracked(ImDrawList* dl, ImFont* font, float size_px, ImVec2 pos, ImU32 color, std::string_view text,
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
    float label(ImDrawList* dl, ImVec2 pos, std::string_view text, ImU32 color) {
        return tracked(dl, fonts_.din, dp(10.5f), pos, color, text, dp(1.3f));
    }
    float label_w(std::string_view text) { return tracked(nullptr, fonts_.din, dp(10.5f), {}, 0, text, dp(1.3f)); }

    static void dashed_line(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 c, float dash, float th) {
        const float len = std::hypot(b.x - a.x, b.y - a.y);
        if (len <= 0.0f) return;
        const float dx = (b.x - a.x) / len, dy = (b.y - a.y) / len;
        for (float t = 0.0f; t < len; t += dash * 2.0f) {
            const float t2 = std::min(len, t + dash);
            dl->AddLine(ImVec2(a.x + dx * t, a.y + dy * t), ImVec2(a.x + dx * t2, a.y + dy * t2), c, th);
        }
    }

    static void dashed_rect(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 c, float dash, float th) {
        dashed_line(dl, a, ImVec2(b.x, a.y), c, dash, th);
        dashed_line(dl, ImVec2(b.x, a.y), b, c, dash, th);
        dashed_line(dl, b, ImVec2(a.x, b.y), c, dash, th);
        dashed_line(dl, ImVec2(a.x, b.y), a, c, dash, th);
    }

    // L-shaped corner marks just outside a rectangle, like a camera viewfinder.
    static void viewfinder(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 c, float off, float len, float th) {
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

    // Technical-drawing dimension: line with end ticks and the value in the middle.
    // Dimension line with end ticks. Horizontal: text centred on the line. Vertical: the text sits
    // beside the line on the outer side (side < 0 left, > 0 right), one value per row.
    void dimension(ImDrawList* dl, ImVec2 a, ImVec2 b, const std::string& text, int side = 0) {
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
    void draw_logo_mark(ImDrawList* dl, ImVec2 p, float s) {
        const ImU32 line = u32(palette_.text);
        const float t = std::max(1.6f, s * 0.085f);
        const auto at = [&](float x, float y) { return ImVec2(p.x + s * x, p.y + s * y); };
        dl->AddRect(at(0.04f, 0.12f), at(0.74f, 0.62f), line, s * 0.04f, 0, t);
        dl->AddRectFilled(at(0.20f, 0.76f), at(0.47f, 0.85f), line);
        dl->AddRectFilled(at(0.56f, 0.36f), at(0.96f, 0.88f), u32(palette_.canvas), s * 0.04f);
        dl->AddRectFilled(at(0.60f, 0.40f), at(0.78f, 0.66f), u32(palette_.accent));
        dl->AddRect(at(0.56f, 0.36f), at(0.96f, 0.88f), line, s * 0.04f, 0, t);
    }

    void dim_text(const std::string& text) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette_.muted);
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopStyleColor();
    }

    void status_line(const ImVec4& dot, const std::string& text, const ImVec4* text_color = nullptr) {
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

    bool colored_button(const char* lbl, const ImVec4& base, const ImVec4& hover, const ImVec4& active,
                        const ImVec2& size, const ImVec4& text) {
        ImGui::PushStyleColor(ImGuiCol_Button, base);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, active);
        ImGui::PushStyleColor(ImGuiCol_Text, text);
        const bool r = ImGui::Button(lbl, size);
        ImGui::PopStyleColor(4);
        return r;
    }

    bool primary_button(const char* lbl) {
        return colored_button(lbl, palette_.accent, palette_.accent_hi, palette_.accent, ImVec2(0, 0),
                              palette_.on_accent);
    }

    // Uppercase label on its own line inside a section (e.g. "USB", "WI-FI").
    void sub_label(std::string_view text) {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = label(ImGui::GetWindowDrawList(), p, text, u32(palette_.muted));
        ImGui::Dummy(ImVec2(w, dp(14)));
    }

    // --- Top bar -----------------------------------------------------------------------------
    void draw_topbar(const LiveStats& st) {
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
        tracked(dl, fonts_.din, dp(11), ImVec2(x + dp(10), p.y + (h - dp(11)) * 0.5f), u32(palette_.muted),
                kVersionLabel, dp(0.5f));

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
            dl->AddTriangleFilled(ImVec2(ix, cy - icon * 0.6f), ImVec2(ix, cy + icon * 0.6f),
                                  ImVec2(ix + icon, cy), u32(fg));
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

    // --- Stage: the displays to scale, the virtual one is the "glass" ------------------------
    struct StageBox {
        std::string key;
        float x = 0, y = 0, w = 0, h = 0; // desktop coordinates (animated)
        int real_w = 0, real_h = 0;       // pixels, for the dimension labels
        float mm_w = 0, mm_h = 0;         // physical size (0 = unknown)
        bool glass = false;
        bool primary = false;
        bool phantom = false; // virtual monitor off: dashed placeholder
        int number = 0;
    };

    // Same placement rule as set_display_position() so the drawing does not jump when Windows
    // reports the new arrangement.
    static void place_glass(StageBox& g, const StageBox& prim, DisplayPosition pos) {
        switch (pos) {
            case DisplayPosition::Right:
                g.x = prim.x + prim.w;
                g.y = prim.y + std::trunc((prim.h - g.h) / 2);
                break;
            case DisplayPosition::Left:
                g.x = prim.x - g.w;
                g.y = prim.y + std::trunc((prim.h - g.h) / 2);
                break;
            case DisplayPosition::Top:
                g.x = prim.x + std::trunc((prim.w - g.w) / 2);
                g.y = prim.y - g.h;
                break;
            case DisplayPosition::Bottom:
                g.x = prim.x + std::trunc((prim.w - g.w) / 2);
                g.y = prim.y + prim.h;
                break;
        }
    }

    // "53,1 cm · 1920 px" when the physical size is known, "1920 px" otherwise.
    static std::string measure(float mm, int px) {
        if (mm <= 0) return std::format("{} px", px);
        std::string cm = std::format("{:.1f}", mm / 10.0f);
        std::replace(cm.begin(), cm.end(), '.', ',');
        return std::format("{} cm · {} px", cm, px);
    }
    // Diagonal in inches, e.g. " · 23,8\"" (empty when unknown).
    static std::string diagonal(float mm_w, float mm_h) {
        if (mm_w <= 0 || mm_h <= 0) return {};
        std::string in = std::format("{:.1f}", std::hypot(mm_w, mm_h) / 25.4f);
        if (in.ends_with(".0")) in.resize(in.size() - 2);
        std::replace(in.begin(), in.end(), '.', ',');
        return " · " + in + "\"";
    }

    std::vector<StageBox> target_layout(const Snap& s, std::optional<DisplayPosition> pos) {
        std::vector<StageBox> v;
        int n = 0;
        for (const auto& d : s.displays) {
            StageBox b;
            b.key = d.is_virtual ? "glass" : d.device_name;
            b.x = static_cast<float>(d.left);
            b.y = static_cast<float>(d.top);
            b.w = static_cast<float>(d.width);
            b.h = static_cast<float>(d.height);
            b.real_w = d.width;
            b.real_h = d.height;
            b.mm_w = d.width_mm;
            b.mm_h = d.height_mm;
            b.glass = d.is_virtual;
            b.primary = d.is_primary;
            b.number = d.is_virtual ? 0 : ++n;
            v.push_back(std::move(b));
        }
        int prim = -1, glass = -1;
        for (int i = 0; i < static_cast<int>(v.size()); ++i) {
            if (v[i].glass) glass = i;
            else if (v[i].primary || prim < 0) prim = v[i].primary ? i : (prim < 0 ? i : prim);
        }
        if (prim < 0) return v;
        // Tablet screen size, as the app last reported it (in the same orientation as the glass).
        float tw = static_cast<float>(settings_.tablet_w_mm), th = static_cast<float>(settings_.tablet_h_mm);
        if (glass >= 0 && tw > 0 && th > 0 && (v[static_cast<size_t>(glass)].real_w > v[static_cast<size_t>(glass)].real_h) != (tw > th)) {
            std::swap(tw, th);
        }
        if (glass < 0) {
            StageBox g;
            g.key = "glass";
            g.real_w = s.vdd.current.width ? s.vdd.current.width : 1728;
            g.real_h = s.vdd.current.height ? s.vdd.current.height : 1080;
            g.w = static_cast<float>(g.real_w);
            g.h = static_cast<float>(g.real_h);
            g.glass = true;
            g.phantom = true;
            v.push_back(std::move(g));
            glass = static_cast<int>(v.size()) - 1;
            if (tw > 0 && th > 0 && (v.back().real_w > v.back().real_h) != (tw > th)) std::swap(tw, th);
            pos = s.vdd.position;
        }
        StageBox& g = v[static_cast<size_t>(glass)];
        const StageBox& p = v[static_cast<size_t>(prim)];
        g.mm_w = tw;
        g.mm_h = th;
        // Physical scale: with both sizes known, the glass is drawn at its real size relative to
        // the main monitor (an 11" tablet looks small next to a 27" monitor), glued to its side.
        const bool physical = p.mm_w > 0 && p.w > 0 && tw > 0 && th > 0;
        if (physical) {
            const float mm_per_px = p.mm_w / p.w;
            g.w = tw / mm_per_px;
            g.h = th / mm_per_px;
            if (!pos) pos = s.vdd.position;
        }
        if (pos) {
            place_glass(g, p, *pos);
            // At physical scale a side-by-side tablet "stands on the desk": bottoms aligned.
            if (physical && (*pos == DisplayPosition::Left || *pos == DisplayPosition::Right)) g.y = p.y + p.h - g.h;
        }
        return v;
    }

    // Eases every box toward its target (desktop coordinates), so moving the tablet and the
    // re-fitting of the stage are animated instead of jumping.
    void animate(std::vector<StageBox>& boxes) {
        const float dt = std::min(ImGui::GetIO().DeltaTime, 1.0f / 30.0f);
        const float k = 1.0f - std::exp(-dt * 13.0f);
        animating_ = false;
        std::set<std::string> keys;
        for (auto& b : boxes) {
            keys.insert(b.key);
            auto it = anim_.find(b.key);
            if (it == anim_.end()) {
                anim_[b.key] = ImVec4(b.x, b.y, b.w, b.h);
                continue;
            }
            ImVec4& a = it->second;
            a.x += (b.x - a.x) * k;
            a.y += (b.y - a.y) * k;
            a.z += (b.w - a.z) * k;
            a.w += (b.h - a.w) * k;
            const float diff = std::max({std::abs(b.x - a.x), std::abs(b.y - a.y), std::abs(b.w - a.z), std::abs(b.h - a.w)});
            if (diff > 2.0f) {
                animating_ = true;
            } else {
                a = ImVec4(b.x, b.y, b.w, b.h);
            }
            b.x = a.x;
            b.y = a.y;
            b.w = a.z;
            b.h = a.w;
        }
        for (auto it = anim_.begin(); it != anim_.end();) {
            it = keys.contains(it->first) ? std::next(it) : anim_.erase(it);
        }
    }

    // Glass contents: the live picture of the virtual monitor, the cyan frame and the label chip.
    void draw_glass(ImDrawList* dl, ImVec2 a, ImVec2 c, bool streaming, const std::string& name) {
        dl->AddRectFilled(a, c, u32(palette_.canvas));
        glass_seen_ = ImGui::IsRectVisible(a, c);
        ID3D11ShaderResourceView* v = preview_.running() ? preview_.view_for_width(c.x - a.x) : nullptr;
        if (use_gdi_) {
            sh_preview_wanted();
            if (!v) v = preview_srv_;
        }
        if (v) {
            dl->AddImage(ImTextureRef(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(v))), ImVec2(a.x + 1, a.y + 1),
                         ImVec2(c.x - 1, c.y - 1), ImVec2(0, 0), ImVec2(1, 1),
                         IM_COL32(255, 255, 255, streaming ? 255 : 175));
        } else {
            dl->PushClipRect(a, c, true);
            for (float t = -(c.y - a.y); t < c.x - a.x; t += dp(9)) {
                dl->AddLine(ImVec2(a.x + t, c.y), ImVec2(a.x + t + (c.y - a.y), a.y), u32(palette_.border), 1.0f);
            }
            dl->PopClipRect();
        }
        dl->AddRect(a, c, u32(palette_.accent), 0.0f, 0, dp(1.5f));
        viewfinder(dl, a, c, u32(palette_.accent), dp(5), dp(12), dp(2));
        const float tw = label_w(name);
        if (c.x - a.x > tw + dp(30) && c.y - a.y > dp(40)) {
            const ImVec2 q0(a.x + dp(7), a.y + dp(7));
            const ImVec2 q1(q0.x + tw + dp(14), q0.y + dp(19));
            dl->AddRectFilled(q0, q1, u32(palette_.canvas, 0.88f), dp(3));
            label(dl, ImVec2(q0.x + dp(7), q0.y + dp(4)), name, u32(palette_.accent));
        }
    }

    void draw_stage(const LiveStats& st, const Snap& s, float w, float h) {
        auto* dl = ImGui::GetWindowDrawList();
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + w, p0.y + h);
        dl->AddRectFilled(p0, p1, u32(palette_.well), dp(8));
        dl->AddRect(p0, p1, u32(palette_.border), dp(8), 0, 1.0f);

        // Registration crosses in the corners.
        const ImU32 reg = u32(palette_.muted, 0.45f);
        const float ro = dp(12), rl = dp(4);
        for (const ImVec2 cr : {ImVec2(p0.x + ro, p0.y + ro), ImVec2(p1.x - ro, p0.y + ro), ImVec2(p0.x + ro, p1.y - ro),
                                ImVec2(p1.x - ro, p1.y - ro)}) {
            dl->AddLine(ImVec2(cr.x - rl, cr.y), ImVec2(cr.x + rl + 1, cr.y), reg, 1.0f);
            dl->AddLine(ImVec2(cr.x, cr.y - rl), ImVec2(cr.x, cr.y + rl + 1), reg, 1.0f);
        }
        if (tour_ == TourStep::Place) tour_hole_ = TourBox{p0.x - dp(3), p0.y - dp(3), w + dp(6), h + dp(6)};
        label(dl, ImVec2(p0.x + dp(26), p0.y + dp(8)), "DISPOSICIÓN DE PANTALLAS", u32(palette_.muted));

        const bool glass_live = std::any_of(s.displays.begin(), s.displays.end(), [](const DisplayInfo& d) { return d.is_virtual; });
        const bool can_drag = glass_live && s.busy.empty() && s.displays.size() > 1;
        if (can_drag) {
            const char* hint = "ARRASTRÁ LA TABLET PARA CAMBIARLA DE LADO";
            label(dl, ImVec2(p1.x - dp(26) - label_w(hint), p0.y + dp(8)), hint, u32(palette_.muted, 0.75f));
        }

        // Layout: the real arrangement, or where the tablet is being dragged / was just dropped.
        if (pending_pos_ && (s.vdd.position == *pending_pos_ || Clock::now() > pending_until_)) pending_pos_.reset();
        const std::optional<DisplayPosition> layout_pos = drag_target_ ? drag_target_ : pending_pos_;
        std::vector<StageBox> boxes = target_layout(s, glass_live ? layout_pos : std::nullopt);
        if (boxes.empty()) {
            const char* msg = "Buscando pantallas...";
            const ImVec2 ts = ImGui::CalcTextSize(msg);
            dl->AddText(ImVec2(p0.x + (w - ts.x) * 0.5f, p0.y + (h - ts.y) * 0.5f), u32(palette_.muted), msg);
            ImGui::Dummy(ImVec2(w, h));
            return;
        }
        animate(boxes);

        float minx = FLT_MAX, miny = FLT_MAX, maxx = -FLT_MAX, maxy = -FLT_MAX;
        for (const auto& b : boxes) {
            minx = std::min(minx, b.x);
            miny = std::min(miny, b.y);
            maxx = std::max(maxx, b.x + b.w);
            maxy = std::max(maxy, b.y + b.h);
        }
        layout_aspect_ = (maxy - miny) / std::max(1.0f, maxx - minx);
        const float ax0 = p0.x + dp(80), ax1 = p1.x - dp(80);
        const float ay0 = p0.y + dp(58), ay1 = p1.y - dp(64);
        const float scale = std::min((ax1 - ax0) / std::max(1.0f, maxx - minx), (ay1 - ay0) / std::max(1.0f, maxy - miny));
        const float ox = ax0 + ((ax1 - ax0) - (maxx - minx) * scale) * 0.5f;
        const float oy = ay0 + ((ay1 - ay0) - (maxy - miny) * scale) * 0.5f;
        auto map = [&](float x, float y) { return ImVec2(ox + (x - minx) * scale, oy + (y - miny) * scale); };
        const float gap = dp(2.5f);
        auto screen_rect = [&](const StageBox& b, ImVec2& a, ImVec2& c) {
            a = map(b.x, b.y);
            c = map(b.x + b.w, b.y + b.h);
            a.x += gap; a.y += gap; c.x -= gap; c.y -= gap;
        };

        // Dimensions go on the outer sides of the arrangement.
        const float ccx = (minx + maxx) * 0.5f, ccy = (miny + maxy) * 0.5f;
        const float eps_x = (maxx - minx) * 0.02f, eps_y = (maxy - miny) * 0.02f;
        auto dimensions = [&](const StageBox& b, ImVec2 a, ImVec2 c) {
            const float bcx = b.x + b.w * 0.5f, bcy = b.y + b.h * 0.5f;
            const float hy = bcy < ccy - eps_y ? a.y - dp(16) : c.y + dp(16);
            dimension(dl, ImVec2(a.x, hy), ImVec2(c.x, hy), measure(b.mm_w, b.real_w));
            const bool left = bcx < ccx - eps_x;
            const float vx = left ? a.x - dp(14) : c.x + dp(14);
            dimension(dl, ImVec2(vx, a.y), ImVec2(vx, c.y), measure(b.mm_h, b.real_h), left ? -1 : 1);
        };

        // Physical monitors: thin outlines with their measures.
        const StageBox* prim = nullptr;
        for (const auto& b : boxes) {
            if (b.glass) continue;
            if (!prim || b.primary) prim = &b;
            ImVec2 a, c;
            screen_rect(b, a, c);
            dl->AddRectFilled(a, c, u32(palette_.surface), dp(3));
            dl->AddRect(a, c, u32(palette_.border, 1.6f), dp(3), 0, 1.0f);
            const float pad = dp(10);
            if (c.x - a.x > dp(70) && c.y - a.y > dp(40)) {
                label(dl, ImVec2(a.x + pad, a.y + pad), std::format("MONITOR {}{}", b.number, diagonal(b.mm_w, b.mm_h)),
                      u32(palette_.muted));
                if (b.primary && c.y - a.y > dp(64)) {
                    label(dl, ImVec2(a.x + pad, c.y - pad - dp(11)), "PRINCIPAL", u32(palette_.muted, 0.7f));
                }
            } else {
                dl->AddText(fonts_.din, dp(12), ImVec2(a.x + dp(5), a.y + dp(4)), u32(palette_.muted),
                            std::to_string(b.number).c_str());
            }
            dimensions(b, a, c);
        }

        // The glass.
        const StageBox* g = nullptr;
        for (const auto& b : boxes) {
            if (b.glass) g = &b;
        }
        if (g && prim) {
            ImVec2 a, c;
            screen_rect(*g, a, c);
            ImVec2 pa, pc;
            screen_rect(*prim, pa, pc);
            const float gw = c.x - a.x, gh = c.y - a.y;

            ImGui::SetCursorScreenPos(a);
            ImGui::InvisibleButton("##glass", ImVec2(std::max(1.0f, gw), std::max(1.0f, gh)));
            const bool hovered = ImGui::IsItemHovered();
            const bool dragging = can_drag && ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, dp(3));
            if (can_drag && (hovered || dragging)) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);

            // While dragging, the glass follows the mouse (kept inside the stage) and the slot it
            // would snap to is drawn dashed; the stage itself re-fits to that arrangement.
            ImVec2 da = a, dc = c;
            if (dragging) {
                const ImVec2 m = ImGui::GetMousePos();
                const float pcx = (pa.x + pc.x) * 0.5f, pcy = (pa.y + pc.y) * 0.5f;
                const float dx = (m.x - pcx) / std::max(1.0f, (pc.x - pa.x) * 0.5f);
                const float dy = (m.y - pcy) / std::max(1.0f, (pc.y - pa.y) * 0.5f);
                drag_target_ = std::abs(dx) >= std::abs(dy) ? (dx >= 0 ? DisplayPosition::Right : DisplayPosition::Left)
                                                            : (dy >= 0 ? DisplayPosition::Bottom : DisplayPosition::Top);
                const float in = dp(14);
                const float cx = std::clamp(m.x, p0.x + in + gw * 0.5f, std::max(p0.x + in + gw * 0.5f, p1.x - in - gw * 0.5f));
                const float top_in = dp(30); // keep the stage title visible
                const float cy = std::clamp(m.y, p0.y + top_in + gh * 0.5f, std::max(p0.y + top_in + gh * 0.5f, p1.y - in - gh * 0.5f));
                da = ImVec2(cx - gw * 0.5f, cy - gh * 0.5f);
                dc = ImVec2(cx + gw * 0.5f, cy + gh * 0.5f);
                dashed_rect(dl, a, c, u32(palette_.accent, 0.85f), dp(5), dp(1.2f));
            }
            if (ImGui::IsItemDeactivated() && drag_target_) {
                const DisplayPosition target = *drag_target_;
                drag_target_.reset();
                // Start the settle animation from where the glass was dropped.
                const ImVec2 m = ImGui::GetMousePos();
                anim_["glass"] = ImVec4((m.x - gw * 0.5f - ox) / scale + minx, (m.y - gh * 0.5f - oy) / scale + miny, g->w, g->h);
                if (can_drag && target != s.vdd.position) {
                    pending_pos_ = target;
                    pending_until_ = Clock::now() + std::chrono::seconds(6);
                    const std::wstring dev = s.vdd.device;
                    static constexpr std::array<const char*, 4> kNames = {"derecha", "izquierda", "arriba", "abajo"};
                    const char* name = kNames[static_cast<int>(target)];
                    post_task("Moviendo la tablet", [this, dev, target, name] {
                        std::string err;
                        const bool ok = set_display_position(dev, target, err);
                        sh_.set_notice(ok ? std::format("Tablet movida: {} del monitor principal.", name) : err, !ok);
                    });
                }
            }

            if (glass_live) {
                draw_glass(dl, da, dc, st.state == LiveStats::State::Streaming, "SIDEGLASS" + diagonal(g->mm_w, g->mm_h));
                if (!dragging) dimensions(*g, a, c);
            } else {
                dashed_rect(dl, a, c, u32(s.vdd.driver_present ? palette_.muted : palette_.warn, 0.9f), dp(5), dp(1.2f));
                const char* l1 = s.vdd.driver_present ? "SIN TABLET" : "SIN MONITOR VIRTUAL";
                const float l1w = label_w(l1);
                label(dl, ImVec2((a.x + c.x - l1w) * 0.5f, (a.y + c.y) * 0.5f - dp(6)), l1,
                      u32(s.vdd.driver_present ? palette_.muted : palette_.warn));
                if (s.vdd.driver_present && waits_off()) {
                    const char* l2 = "SE PRENDE SOLA";
                    const float l2w = label_w(l2);
                    if (l2w + dp(16) < c.x - a.x) label(dl, ImVec2((a.x + c.x - l2w) * 0.5f, (a.y + c.y) * 0.5f + dp(10)), l2, u32(palette_.muted, 0.8f));
                }
            }
        }

        // Bottom line of the stage: which tablet, and a fix-it action when the glass is off.
        const float by = p1.y - dp(28);
        const AdbDevice* usb = s.usb();
        std::string dev_text;
        ImVec4 dev_col = palette_.muted;
        if (st.state == LiveStats::State::Streaming) {
            dev_text = st.udp ? std::format("WI-FI · {}", st.client_ip)
                              : (usb && !usb->model.empty() ? upper_ascii(usb->model) + " · USB" : std::string("USB"));
            dev_text += std::format(" · {}×{}", st.width, st.height);
            dev_col = palette_.ok;
        } else if (usb) {
            dev_text = (usb->model.empty() ? std::string("TABLET") : upper_ascii(usb->model)) + " · USB LISTO";
            dev_col = palette_.text;
        } else {
            dev_text = "SIN TABLET · CONECTÁ EL CABLE O ABRÍ LA APP EN WI-FI";
        }
        dl->AddCircleFilled(ImVec2(p0.x + dp(30), by + dp(5.5f)), dp(3), u32(dev_col));
        label(dl, ImVec2(p0.x + dp(40), by), dev_text, u32(dev_col));

        if (!glass_live && s.vdd.driver_present && !waits_off()) {
            const char* bl = "EXTENDER ESCRITORIO";
            const float bw = label_w(bl) + dp(24);
            const ImVec2 q0(p1.x - dp(26) - bw, by - dp(8));
            const ImVec2 q1(p1.x - dp(26), by + dp(19));
            ImGui::SetCursorScreenPos(q0);
            ImGui::BeginDisabled(!s.busy.empty());
            if (ImGui::InvisibleButton("##extend", ImVec2(q1.x - q0.x, q1.y - q0.y))) {
                post_task("Extendiendo el escritorio", [this] {
                    std::string err;
                    const bool ok = extend_displays(err);
                    sh_.set_notice(ok ? "Escritorio extendido: la tablet ya es un monitor." : err, !ok);
                });
            }
            const bool hv = ImGui::IsItemHovered();
            ImGui::EndDisabled();
            dl->AddRectFilled(q0, q1, u32(palette_.accent, hv ? 0.22f : 0.12f), dp(4));
            dl->AddRect(q0, q1, u32(palette_.accent, 0.8f), dp(4), 0, 1.0f);
            label(dl, ImVec2(q0.x + dp(12), q0.y + dp(8)), bl, u32(palette_.accent));
        }

        ImGui::SetCursorScreenPos(p0);
        ImGui::Dummy(ImVec2(w, h));
    }

    void sh_preview_wanted() {
        std::lock_guard lock(sh_.mtx);
        sh_.preview_wanted = Clock::now();
    }

    void draw_notice(const Snap& s) {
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

    // --- Telemetry: readouts, host latency bar and fps trace --------------------------------
    void draw_telemetry(const LiveStats& st, const Snap& s) {
        auto* dl = ImGui::GetWindowDrawList();
        const bool live = st.state == LiveStats::State::Streaming;
        const float w = ImGui::GetContentRegionAvail().x;
        ImVec2 p = ImGui::GetCursorScreenPos();

        struct Readout {
            const char* lbl;
            std::string value;
            const char* unit;
        };
        const std::array<Readout, 4> rs = {{
            {"CUADROS", live ? std::format("{:.0f}", st.fps) : "—", "fps"},
            {"DATOS", live ? std::format("{:.1f}", st.mbps) : "—", "Mbps"},
            {"CODIFICACIÓN", live ? std::format("{:.1f}", st.enc_ms) : "—", "ms"},
            {"CAPTURA A ENVÍO", live ? std::format("{:.1f}", st.latency_ms) : "—", "ms"},
        }};
        const float col_w = w / 4.0f;
        const float vfs = dp(30);
        for (int i = 0; i < 4; ++i) {
            const float x = p.x + i * col_w + (i > 0 ? dp(14) : 0.0f);
            if (i > 0) dl->AddLine(ImVec2(p.x + i * col_w, p.y + dp(2)), ImVec2(p.x + i * col_w, p.y + dp(52)), u32(palette_.border));
            label(dl, ImVec2(x, p.y), rs[i].lbl, u32(palette_.muted));
            const ImU32 vc = u32(live ? palette_.text : palette_.muted);
            dl->AddText(fonts_.din, vfs, ImVec2(x, p.y + dp(16)), vc, rs[i].value.c_str());
            const float vw = text_w(fonts_.din, vfs, rs[i].value);
            dl->AddText(fonts_.din, dp(12.5f), ImVec2(x + vw + dp(5), p.y + dp(16) + vfs - dp(17)), u32(palette_.muted),
                        rs[i].unit);
        }
        p.y += dp(66);

        // Latency against the time budget of one frame.
        const float budget = 1000.0f / static_cast<float>(std::max(30, settings_.fps));
        const float enc = live ? static_cast<float>(st.enc_ms) : 0.0f;
        const float rest = live ? std::max(0.0f, static_cast<float>(st.latency_ms) - enc) : 0.0f;
        label(dl, p, "LATENCIA EN LA PC", u32(palette_.muted));
        const std::string right = live ? std::format("{:.1f} ms DE {:.1f} ms POR CUADRO", enc + rest, budget)
                                       : std::format("PRESUPUESTO {:.1f} ms POR CUADRO", budget);
        label(dl, ImVec2(p.x + w - label_w(right), p.y), right, u32(palette_.muted));
        const float bar_y = p.y + dp(18), bar_h = dp(6);
        dl->AddRectFilled(ImVec2(p.x, bar_y), ImVec2(p.x + w, bar_y + bar_h), u32(palette_.surface_hi), dp(1));
        const float k = w / budget;
        const float enc_w = std::min(w, enc * k);
        const float rest_w = std::min(w - enc_w, rest * k);
        const bool over = enc + rest > budget;
        if (enc_w > 0) dl->AddRectFilled(ImVec2(p.x, bar_y), ImVec2(p.x + enc_w, bar_y + bar_h), u32(over ? palette_.warn : palette_.accent), dp(1));
        if (rest_w > 0) dl->AddRectFilled(ImVec2(p.x + enc_w, bar_y), ImVec2(p.x + enc_w + rest_w, bar_y + bar_h), u32(palette_.text, 0.45f));
        for (int ms = 1; ms < static_cast<int>(budget); ++ms) {
            const float tx = p.x + ms * k;
            const float th = (ms % 5 == 0) ? dp(5) : dp(3);
            dl->AddLine(ImVec2(tx, bar_y + bar_h + dp(2)), ImVec2(tx, bar_y + bar_h + dp(2) + th), u32(palette_.border, 1.4f));
        }
        // Legend.
        const float ly = bar_y + bar_h + dp(12);
        float lx = p.x;
        dl->AddRectFilled(ImVec2(lx, ly + dp(4)), ImVec2(lx + dp(8), ly + dp(10)), u32(palette_.accent), dp(1));
        lx += dp(14);
        lx += label(dl, ImVec2(lx, ly), live ? std::format("CODIFICACIÓN {:.1f} ms", enc) : std::string("CODIFICACIÓN"), u32(palette_.muted)) + dp(18);
        dl->AddRectFilled(ImVec2(lx, ly + dp(4)), ImVec2(lx + dp(8), ly + dp(10)), u32(palette_.text, 0.45f), dp(1));
        lx += dp(14);
        label(dl, ImVec2(lx, ly), live ? std::format("CAPTURA Y ENVÍO {:.1f} ms", rest) : std::string("CAPTURA Y ENVÍO"), u32(palette_.muted));
        p.y = ly + dp(26);

        // FPS trace with the target line.
        const float gh = dp(42);
        const float top = static_cast<float>(std::max(30, settings_.fps)) * 1.15f;
        const float target_y = p.y + gh - (settings_.fps / top) * gh;
        dashed_line(dl, ImVec2(p.x, target_y), ImVec2(p.x + w - dp(34), target_y), u32(palette_.border, 1.5f), dp(3), 1.0f);
        dl->AddText(fonts_.din, dp(11), ImVec2(p.x + w - dp(28), target_y - dp(7)), u32(palette_.muted),
                    std::format("{} fps", settings_.fps).c_str());
        dl->AddLine(ImVec2(p.x, p.y + gh), ImVec2(p.x + w, p.y + gh), u32(palette_.border));
        if (hist_count_ > 1) {
            std::array<ImVec2, kHist> pts{};
            const int count = hist_count_;
            const float pw = w - dp(34);
            for (int i = 0; i < count; ++i) {
                const int idx = (hist_pos_ - count + i + kHist) % kHist;
                const float v = std::min(fps_hist_[idx], top);
                pts[i] = ImVec2(p.x + pw * (kHist - count + i) / static_cast<float>(kHist - 1), p.y + gh - (v / top) * gh);
            }
            dl->AddPolyline(pts.data(), count, u32(palette_.accent), dp(1.5f));
            dl->AddCircleFilled(pts[count - 1], dp(2.5f), u32(palette_.accent));
        }
        p.y += gh + dp(8);

        ImGui::SetCursorScreenPos(p);
        std::string detail;
        if (st.state == LiveStats::State::Stopped) {
            detail = "Tocá INICIAR. Por USB la app se abre sola en la tablet; por Wi-Fi abrí SideGlass en la tablet y elegí esta PC.";
        } else if (st.state == LiveStats::State::Waiting) {
            detail = "Esperando que la tablet se conecte por USB o Wi-Fi.";
            if (s.vdd.driver_present && !s.vdd.active && waits_off()) {
                detail += " El monitor virtual se prende en ese momento.";
            } else if (settings_.display_id.empty() && std::none_of(s.displays.begin(), s.displays.end(),
                                                      [](const DisplayInfo& d) { return d.is_virtual; })) {
                detail += " No hay monitor virtual: no se transmite ninguna pantalla hasta que lo configures o "
                          "elijas una en «Pantalla a capturar».";
            } else if (!st.display.empty()) {
                detail += " Pantalla a transmitir: " + st.display + ".";
            }
        } else {
            detail = std::format("{} · {}×{} · {} · {}", st.client_ip, st.width, st.height,
                                 st.udp ? "Wi-Fi (UDP)" : "USB (TCP)", st.encoder);
            if (st.udp) {
                detail += std::format(" · bitrate {:.1f} Mbps · cola de red {} ms", st.target_bps / 1e6, st.net_queue_ms);
            }
        }
        dim_text(detail);
    }

    // --- Collapsible sections ----------------------------------------------------------------
    bool section_header(int idx, const char* title, const std::string& summary, const ImVec4& summary_col) {
        auto* dl = ImGui::GetWindowDrawList();
        const float w = ImGui::GetContentRegionAvail().x;
        const float h = dp(42);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::PushID(idx);
        const bool clicked = ImGui::InvisibleButton("##sec", ImVec2(w, h));
        if (idx == kTabletSection) tour_mark(TourStep::OpenTablet);
        const bool hov = ImGui::IsItemHovered();
        ImGui::PopID();
        if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (clicked) open_section_ = (open_section_ == idx) ? -1 : idx;
        const bool open = open_section_ == idx;

        dl->AddLine(p, ImVec2(p.x + w, p.y), u32(palette_.border));
        if (hov) dl->AddRectFilled(ImVec2(p.x, p.y + 1), ImVec2(p.x + w, p.y + h), u32(palette_.surface_hi, 0.45f));
        const float cy = p.y + h * 0.5f;
        dl->AddText(fonts_.din, dp(11), ImVec2(p.x + dp(2), cy - dp(6)), u32(open ? palette_.accent : palette_.muted),
                    std::format("{:02}", idx + 1).c_str());
        tracked(dl, fonts_.din, dp(13.5f), ImVec2(p.x + dp(30), cy - dp(7.5f)), u32(palette_.text), title, dp(2.0f));

        // +/− at the right edge.
        const float cx = p.x + w - dp(10);
        const ImU32 cc = u32(open ? palette_.accent : palette_.muted);
        dl->AddLine(ImVec2(cx - dp(5), cy), ImVec2(cx + dp(5), cy), cc, dp(1.4f));
        if (!open) dl->AddLine(ImVec2(cx, cy - dp(5)), ImVec2(cx, cy + dp(5)), cc, dp(1.4f));

        const float sw = label_w(summary);
        label(dl, ImVec2(cx - dp(22) - sw, cy - dp(6)), summary, u32(summary_col));
        return open;
    }

    void begin_section_body() {
        ImGui::Dummy(ImVec2(0, dp(2)));
        ImGui::Indent(dp(30));
        ImGui::PushItemWidth(-FLT_MIN);
    }
    void end_section_body() {
        ImGui::PopItemWidth();
        ImGui::Unindent(dp(30));
        ImGui::Dummy(ImVec2(0, dp(12)));
    }

    void draw_sections(const LiveStats& st, const Snap& s) {
        // 01 PANTALLA
        std::string sum1;
        ImVec4 c1 = palette_.muted;
        if (!s.vdd.driver_present) {
            sum1 = "SIN MONITOR VIRTUAL";
            c1 = palette_.warn;
        } else if (!s.vdd.active) {
            sum1 = s.vdd.parked ? "EN PAUSA" : "APAGADO";
            if (!waits_off()) c1 = palette_.warn;
        } else {
            sum1 = std::format("{}×{} · {} HZ", s.vdd.current.width, s.vdd.current.height, s.vdd.current.hz);
        }
        if (section_header(0, "PANTALLA", sum1, c1)) {
            begin_section_body();
            draw_sec_screen(st, s);
            end_section_body();
        }

        // 02 TABLET
        const AdbDevice* usb = s.usb();
        std::string sum2 = "SIN CONECTAR";
        ImVec4 c2 = palette_.muted;
        if (st.state == LiveStats::State::Streaming) {
            sum2 = st.udp ? "WI-FI · EN VIVO" : "USB · EN VIVO";
            c2 = palette_.ok;
        } else if (usb) {
            sum2 = (usb->model.empty() ? std::string("TABLET") : upper_ascii(usb->model)) + " · USB";
            c2 = palette_.text;
        } else if (const AdbDevice* pend = s.pending_usb(); pend) {
            sum2 = pend->state == "unauthorized" ? "AUTORIZÁ LA DEPURACIÓN" : "DETECTANDO";
            c2 = palette_.warn;
        }
        if (section_header(1, "TABLET", sum2, c2)) {
            begin_section_body();
            draw_sec_tablet(st, s);
            end_section_body();
        }

        // 03 CALIDAD
        static constexpr std::array<const char*, 4> kEnc = {"AUTO", "AMF", "MEDIA FOUNDATION", "NVENC"};
        const std::string sum3 = std::format("{} FPS · {} MBPS · {}", settings_.fps, settings_.bitrate_mbps,
                                             kEnc[std::clamp(settings_.encoder, 0, 3)]);
        if (section_header(2, "CALIDAD", sum3, palette_.muted)) {
            begin_section_body();
            draw_sec_quality(st);
            end_section_body();
        }

        // 04 SISTEMA
        const bool setup = s.needs_setup();
        const std::string sum4 = setup               ? "FALTA CONFIGURAR"
                                 : s.public_network  ? "RED PÚBLICA"
                                 : !s.update_version.empty() ? "HAY VERSIÓN NUEVA"
                                                             : "LISTO";
        if (section_header(3, "SISTEMA", sum4, setup || s.public_network ? palette_.warn : palette_.muted)) {
            begin_section_body();
            draw_sec_system(s);
            end_section_body();
        }
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddLine(p, ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y), u32(palette_.border));
        ImGui::Dummy(ImVec2(0, dp(4)));
    }

    void draw_sec_screen(const LiveStats& st, const Snap& s) {
        const auto& vdd = s.vdd;
        const bool is_busy = !s.busy.empty();
        if (!vdd.driver_present) {
            status_line(palette_.warn, "No hay monitor virtual: sin él no hay segunda pantalla. Instalalo desde Sistema, o elegí a mano una pantalla para copiar.");
        } else if (!vdd.active && waits_off()) {
            status_line(palette_.muted, std::format("El monitor virtual está en pausa. Al conectar la tablet se prende en {}×{} y en el mismo lado.",
                                                    vdd.current.width, vdd.current.height));
        } else if (!vdd.active) {
            status_line(palette_.warn, "El monitor virtual está instalado pero apagado.");
            ImGui::BeginDisabled(is_busy);
            if (primary_button("Extender el escritorio a la tablet")) {
                post_task("Extendiendo el escritorio", [this] {
                    std::string err;
                    const bool ok = extend_displays(err);
                    sh_.set_notice(ok ? "Escritorio extendido." : err, !ok);
                });
            }
            ImGui::EndDisabled();
        } else if (!vdd.modes.empty()) {
            sub_label("RESOLUCIÓN DE LA TABLET");
            if (vdd.current != mode_seen_) {
                mode_seen_ = vdd.current;
                mode_sel_ = -1;
            }
            if (mode_sel_ < 0 || mode_sel_ >= static_cast<int>(vdd.modes.size())) {
                mode_sel_ = 0;
                for (int i = 0; i < static_cast<int>(vdd.modes.size()); ++i) {
                    if (vdd.modes[i].width == vdd.current.width && vdd.modes[i].height == vdd.current.height &&
                        vdd.modes[i].hz == vdd.current.hz) {
                        mode_sel_ = i;
                    }
                }
            }
            const ClientHello limits = tablet_limits(settings_);
            std::vector<std::array<uint16_t, 2>> sizes;
            for (const auto& m : vdd.modes) sizes.push_back({m.width, m.height});
            const int best = recommended_mode(sizes, limits, settings_.tablet_w_mm, settings_.tablet_h_mm);
            auto mode_label = [&](const DisplayMode& m) {
                std::string str = std::format("{} × {} @ {} Hz", m.width, m.height, m.hz);
                if (best >= 0 && m.width == sizes[best][0] && m.height == sizes[best][1]) {
                    str += "   recomendada, sin escalado";
                }
                return str;
            };
            const float apply_w = ImGui::CalcTextSize("Aplicar").x + dp(28);
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - apply_w - ImGui::GetStyle().ItemSpacing.x);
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
            if (ImGui::Button("Aplicar", ImVec2(apply_w, 0))) {
                const std::wstring dev = vdd.device;
                const bool restart = st.state == LiveStats::State::Streaming;
                post_task("Cambiando la resolución", [this, dev, want, restart] {
                    std::string err;
                    const bool ok = set_display_mode(dev, want, err);
                    sh_.set_notice(ok ? std::format("Resolución {}×{} aplicada.", want.width, want.height) : err, !ok);
                    if (ok && restart) restart_pending_ = true;
                });
            }
            ImGui::EndDisabled();
            if (settings_.tablet_max_w > 0 && !fits_decoder(vdd.current.width, vdd.current.height, limits)) {
                dim_text(std::format("La tablet decodifica hasta {}×{}: esta resolución se escala antes de enviarla.",
                                     limits.max_width, limits.max_height));
            }
        }

        if (vdd.driver_present &&
            ImGui::Checkbox("Pausar el monitor virtual cuando no hay tablet", &settings_.auto_display)) {
            settings_changed();
        }

        ImGui::Dummy(ImVec2(0, dp(4)));
        sub_label("PANTALLA A CAPTURAR");
        std::string current = settings_.display_id.empty() ? "Automática (monitor virtual)" : "La elegida no está conectada";
        for (const auto& d : s.displays) {
            if (!d.id.empty() && d.id == settings_.display_id) {
                current = std::format("{}: {}×{}{}", d.index, d.width, d.height, d.is_virtual ? " (virtual)" : "");
            }
        }
        if (ImGui::BeginCombo("##disp", current.c_str())) {
            if (ImGui::Selectable("Automática (monitor virtual)", settings_.display_id.empty())) {
                settings_.display_id.clear();
                settings_changed();
            }
            for (const auto& d : s.displays) {
                const std::string l = std::format("{}: {} {}×{}{}{}", d.index, d.device_name, d.width, d.height,
                                                  d.is_virtual ? " (virtual)" : "", d.is_primary ? " (principal)" : "");
                if (ImGui::Selectable(l.c_str(), !d.id.empty() && settings_.display_id == d.id)) {
                    settings_.display_id = d.id;
                    settings_changed();
                }
            }
            ImGui::EndCombo();
        }
    }

    void draw_sec_tablet(const LiveStats& st, const Snap& s) {
        const AdbDevice* usb = s.usb();
        const AdbDevice* pending = s.pending_usb();
        const bool is_busy = !s.busy.empty();

        sub_label("USB");
        if (!s.adb_path) {
            status_line(palette_.muted, "No encontré adb. Instalá Android Platform-Tools o copialo junto al exe en adb\\adb.exe.");
        } else if (usb) {
            status_line(palette_.ok, std::format("{} · {}", usb->model.empty() ? "Tablet" : usb->model, usb->serial));
            const auto it = s.installed.find(usb->serial);
            const bool checked = it != s.installed.end();
            const bool has_app = checked && it->second;
            if (checked && !has_app) {
                status_line(palette_.warn, "La app SideGlass no está instalada en la tablet.", &palette_.warn);
            }
            ImGui::BeginDisabled(is_busy || st.state == LiveStats::State::Stopped || !has_app);
            if (primary_button("Abrir app")) {
                const std::string serial = usb->serial;
                const auto path = *s.adb_path;
                const std::string uri = pairing_uri(settings_.key, get_local_hostname());
                post_task("Abriendo la app por USB", [this, serial, path, uri] {
                    Adb adb(path);
                    std::string err;
                    adb.pair(serial, uri);
                    const bool ok = adb.reverse(serial, kDefaultStreamPort, err) &&
                                    adb.launch_app(serial, kDefaultStreamPort, err);
                    sh_.set_notice(ok ? "App abierta en la tablet." : "No se pudo abrir la app: " + err, !ok);
                });
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(is_busy);
            if (ImGui::Button(has_app ? "Actualizar app" : "Instalar app")) {
                install_apk(usb->serial, *s.adb_path);
            }
            ImGui::EndDisabled();
            if (!apk_available() && ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Primero la descarga: no está guardada en esta PC.");
            }
        } else if (pending && pending->state == "unauthorized") {
            status_line(palette_.warn, "Aceptá «Permitir depuración USB» en la pantalla de la tablet.");
        } else if (pending) {
            status_line(palette_.warn, std::format("Tablet detectada ({}). Reconectá el cable si no avanza.", pending->state));
        } else {
            status_line(palette_.muted, "Conectá la tablet por cable con la Depuración USB activada.");
        }
        if (!s.adb_path && ImGui::Button("Descargar Android Platform-Tools")) {
            ShellExecuteW(nullptr, L"open", L"https://developer.android.com/tools/releases/platform-tools", nullptr,
                          nullptr, SW_SHOWNORMAL);
        }
        if (ImGui::Checkbox("Abrir la app sola al conectar el cable", &settings_.auto_usb)) settings_changed();

        ImGui::Dummy(ImVec2(0, dp(6)));
        sub_label("WI-FI");
        std::string ips;
        for (const auto& ip : s.ips) ips += (ips.empty() ? "" : "   ") + ip;
        status_line(st.state != LiveStats::State::Stopped ? palette_.ok : palette_.muted,
                    ips.empty() ? std::string("Sin IP local") : ips);
        dim_text("La app encuentra esta PC sola en la misma red. Puertos: 55101 TCP y 55100 UDP.");
        if (s.public_network) {
            status_line(palette_.warn, "Windows marca esta red como pública: el firewall bloquea la conexión por "
                                       "Wi-Fi. Si es tu red, cambiala a privada en Configuración > Red e Internet.");
        }
        if (!s.ips.empty() && ImGui::Button("Copiar IP")) {
            ImGui::SetClipboardText(s.ips.front().c_str());
            sh_.set_notice("IP copiada: " + s.ips.front(), false);
        }
        draw_pairing();
        ImGui::Dummy(ImVec2(0, dp(6)));
        if (ImGui::Button("Ver la visita guiada")) go_tour(TourStep::Ask);
    }

    // Always black on white with a quiet zone, in both themes, so the camera reads it.
    static void draw_qr(const std::string& text, float max_side) {
        const auto code = qr::encode(text);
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

    // QR and manual code. Hidden until asked for: whoever sees them can connect.
    void draw_pairing() {
        ImGui::Dummy(ImVec2(0, dp(6)));
        sub_label("EMPAREJAMIENTO");
        dim_text("Solo una tablet emparejada puede conectarse. Por USB se empareja sola.");
        if (ImGui::Button(show_pairing_ ? "Ocultar QR y código" : "Emparejar por Wi-Fi (mostrar QR)")) {
            show_pairing_ = !show_pairing_;
        }
        tour_mark(TourStep::ShowQr);
        if (!show_pairing_) return;

        draw_qr(pairing_uri(settings_.key, get_local_hostname()), dp(220));
        tour_mark(TourStep::ScanQr);
        dim_text("En la app: Emparejar con QR. Sin cámara, escribí este código:");
        const std::string manual = pairing_code(settings_.key);
        ImGui::PushFont(fonts_.mono, 13.0f);
        ImGui::TextWrapped("%s", manual.c_str());
        ImGui::PopFont();
        if (ImGui::Button("Copiar código")) {
            if (copy_secret(static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw), manual)) {
                sh_.set_notice("Código copiado (fuera del historial del portapapeles). Borralo al terminar.", false);
            } else {
                sh_.set_notice("No se pudo copiar el código.", true);
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(confirm_new_key_ ? "Confirmar: desemparejar todas" : "Generar clave nueva")) {
            if (!confirm_new_key_) {
                confirm_new_key_ = true;
            } else {
                confirm_new_key_ = false;
                renew_key();
            }
        }
    }

    void renew_key() {
        Key key{};
        if (!random_bytes(key) || !save_key(app_data_dir() / "pairing.key", key)) {
            sh_.set_notice("No se pudo generar la clave nueva.", true);
            return;
        }
        settings_.key = key;
        {
            std::lock_guard lock(sh_.mtx);
            sh_.pair_uri = pairing_uri(key, get_local_hostname());
            sh_.prepared.clear(); // USB tablets get the new key right away
        }
        server_.update_config(to_config(settings_));
        if (server_.running()) restart_server(); // drops whoever was connected with the old key
        sh_.set_notice("Clave nueva: volvé a emparejar las tablets.", false);
    }

    static bool apk_available() {
        std::error_code ec;
        return std::filesystem::exists(local_apk(), ec);
    }

    // Over the cable or wireless debugging. Once installed, the copy on the PC is not needed anymore.
    void install_apk(const std::string& serial, const std::filesystem::path& adb_path, bool wireless = false) {
        const std::string uri = wireless ? pairing_uri(settings_.key, get_local_hostname()) : "";
        post_task("Instalando la app (si la tablet pregunta, tocá Instalar)", [this, serial, adb_path, uri] {
            const std::filesystem::path apk = local_apk();
            if (std::string err; !apk_available() && !download_apk(err)) {
                sh_.set_notice("App de Android: " + err, true);
                return;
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
                std::error_code ec;
                std::filesystem::remove(apk, ec);
                // The cable hands over the key when it opens the app; without it, now is the chance.
                if (!uri.empty()) tour_paired_ = adb.pair(serial, uri);
                tour_installed_ = true;
                sh_.set_notice("App instalada en la tablet.", false);
            } else if (out.find("USER_RESTRICTED") != std::string::npos) {
                sh_.set_notice("La tablet bloqueó la instalación: confirmá en la tablet (o activá "
                               "\"Instalar vía USB\" en Opciones de desarrollador) y probá de nuevo.", true);
            } else {
                sh_.set_notice("La instalación falló: " + out, true);
            }
        });
    }

    void draw_sec_quality(const LiveStats& st) {
        bool changed = false;
        const float label_w = ImGui::GetContentRegionAvail().x * 0.34f;
        auto row = [&](const char* lbl) {
            ImGui::AlignTextToFramePadding();
            ImGui::PushStyleColor(ImGuiCol_Text, palette_.muted);
            ImGui::TextUnformatted(lbl);
            ImGui::PopStyleColor();
            ImGui::SameLine(label_w + dp(30));
            ImGui::SetNextItemWidth(-FLT_MIN);
        };
        row("Cuadros por segundo");
        int fps_idx = settings_.fps == 30 ? 0 : (settings_.fps >= 90 ? 2 : 1);
        if (ImGui::Combo("##fps", &fps_idx, "30 fps\0" "60 fps\0" "90 fps\0")) {
            settings_.fps = fps_idx == 0 ? 30 : (fps_idx == 2 ? 90 : 60);
            changed = true;
        }
        row("Bitrate máximo");
        changed |= ImGui::SliderInt("##br", &settings_.bitrate_mbps, 4, 50, "%d Mbps",
                                    ImGuiSliderFlags_AlwaysClamp);
        row("Codificador");
        changed |= ImGui::Combo("##enc", &settings_.encoder,
                                "Automático (según tu placa)\0" "AMD AMF\0" "Media Foundation (Intel y otras)\0" "NVIDIA NVENC\0");
        changed |= ImGui::Checkbox("Mantener HDR en el monitor virtual (colores lavados)", &settings_.keep_hdr);
        if (changed) settings_changed();
        if (st.state == LiveStats::State::Streaming) {
            dim_text("Los cambios se aplican en la próxima conexión.");
            if (ImGui::Button("Reconectar ahora")) restart_pending_ = true;
        }
    }

    void draw_sec_system(const Snap& s) {
        const bool is_busy = !s.busy.empty();
        sub_label("WINDOWS");
        status_line(s.vdd.driver_present ? palette_.ok : palette_.warn,
                    s.vdd.driver_present ? "Monitor virtual instalado." : "Falta el monitor virtual.");
        if (s.firewall_ok.has_value()) {
            status_line(*s.firewall_ok ? palette_.ok : palette_.warn,
                        *s.firewall_ok ? "Firewall: puertos de SideGlass abiertos en red privada."
                                       : "Firewall: faltan las reglas para Wi-Fi.");
        }
        if (s.public_network) status_line(palette_.warn, "La red actual es pública: Wi-Fi no va a conectar.");
        ImGui::BeginDisabled(is_busy);
        const bool clicked = s.needs_setup() ? primary_button("Configurar Windows (administrador)")
                                             : ImGui::Button("Reparar configuración (administrador)");
        tour_mark(TourStep::Setup);
        ImGui::EndDisabled();
        if (clicked) {
            post_task("Configurando Windows (aceptá el aviso de administrador)", [this] {
                std::error_code ec;
                std::filesystem::remove(setup_log_path(), ec);
                const int code = run_elevated(L"--setup");
                std::ifstream f(setup_log_path());
                std::string line;
                while (std::getline(f, line)) {
                    if (!line.empty()) std::cout << "[setup] " << line << "\n";
                }
                const bool fw_ok = firewall_rules_present();
                {
                    std::lock_guard lock(sh_.mtx);
                    sh_.firewall_ok = fw_ok;
                    if (code == 0) { // la tablet pudo haber sido rechazada por no haber monitor: se la abre otra vez
                        sh_.prepared.clear();
                        sh_.watch_now = true;
                    }
                }
                sh_.cv.notify_all();
                if (code == -1) sh_.set_notice("Configuración cancelada.", true);
                else if (code == 0) sh_.set_notice("Windows configurado.", false);
                else sh_.set_notice("La configuración terminó con errores (ver el registro).", true);
            });
        }
        ImGui::BeginDisabled(is_busy);
        const bool undo = ImGui::Button(confirm_uninstall_ ? "Confirmar: quitar lo que agregó SideGlass"
                                                           : "Desinstalar la configuración (administrador)");
        ImGui::EndDisabled();
        if (undo && !confirm_uninstall_) {
            confirm_uninstall_ = true;
        } else if (undo) {
            confirm_uninstall_ = false;
            post_task("Quitando la configuración (aceptá el aviso de administrador)", [this] {
                const int code = run_elevated(L"--uninstall");
                const bool fw_ok = firewall_rules_present();
                {
                    std::lock_guard lock(sh_.mtx);
                    sh_.firewall_ok = fw_ok;
                }
                if (code == -1) sh_.set_notice("Cancelado.", true);
                else if (code == 0) sh_.set_notice("Se quitó lo que había agregado SideGlass.", false);
                else sh_.set_notice("No se pudo quitar todo (ver setup.log en la carpeta de registros).", true);
            });
        }

        ImGui::Dummy(ImVec2(0, dp(6)));
        sub_label("APARIENCIA");
        const float label_w = ImGui::GetContentRegionAvail().x * 0.34f;
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, palette_.muted);
        ImGui::TextUnformatted("Tema");
        ImGui::PopStyleColor();
        ImGui::SameLine(label_w + dp(30));
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##theme", &settings_.theme, "Automático (Windows)\0" "Oscuro\0" "Claro\0")) {
            palette_ = resolve_palette(settings_.theme);
            theme_dirty_ = true;
            settings_changed();
        }
        if (ImGui::Checkbox("Empezar a transmitir al abrir SideGlass", &settings_.autostart)) settings_changed();

        ImGui::Dummy(ImVec2(0, dp(6)));
        sub_label("VERSIÓN " SIDEGLASS_VERSION);
        if (ImGui::Checkbox("Avisar si hay una versión nueva (consulta GitHub al abrir)", &settings_.check_updates)) {
            settings_changed();
        }
        if (!s.update_version.empty()) {
            status_line(palette_.accent, "Hay una versión nueva: " + s.update_version);
            ImGui::BeginDisabled(!s.busy.empty());
            if (primary_button("Actualizar y reiniciar")) {
                post_task("Descargando la versión " + s.update_version, [this, version = s.update_version] {
                    std::string err;
                    if (install_update(version, err)) restart_updated_ = true;
                    else sh_.set_notice("No se actualizó: " + err, true);
                });
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Ver los cambios")) {
                ShellExecuteW(nullptr, L"open", kReleasesUrl, nullptr, nullptr, SW_SHOWNORMAL);
            }
        }

        std::error_code ec;
        const auto apk_bytes = std::filesystem::file_size(local_apk(), ec);
        if (!ec) {
            status_line(palette_.muted, std::format("App de Android guardada en esta PC: {:.1f} MB", apk_bytes / 1e6));
            ImGui::BeginDisabled(!s.busy.empty());
            if (ImGui::Button("Borrar la copia")) {
                std::filesystem::remove(local_apk(), ec);
                if (ec) sh_.set_notice("No se pudo borrar la app guardada.", true);
                else sh_.set_notice("Copia borrada. La app de la tablet sigue instalada.", false);
            }
            ImGui::EndDisabled();
            dim_text("Se borra sola al instalarla. Vuelve con cada versión nueva o al tocar Instalar app.");
        }

        ImGui::Dummy(ImVec2(0, dp(6)));
        sub_label("REGISTRO");
        const float h = ImGui::GetTextLineHeightWithSpacing() * 8.0f;
        ImGui::PushStyleColor(ImGuiCol_ChildBg, palette_.well);
        ImGui::PushFont(fonts_.mono, 13.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(dp(8), dp(3)));
        if (ImGui::BeginChild("loglines", ImVec2(0, h), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar)) {
            for (const auto& l : log_) {
                const bool err = l.find(" ! ") != std::string::npos || l.find("ERROR") != std::string::npos;
                ImGui::PushStyleColor(ImGuiCol_Text, err ? palette_.danger : palette_.muted);
                ImGui::TextUnformatted(l.c_str());
                ImGui::PopStyleColor();
            }
            if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4) ImGui::SetScrollHereY(1.0f);
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopFont();
        ImGui::PopStyleColor();
        if (ImGui::Button("Abrir carpeta de registros")) {
            ShellExecuteW(nullptr, L"open", app_data_dir().wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    // --- Guided tour: dims the window and leaves a hole over the real control to press ---------
    static constexpr int kTabletSection = 1;
    static constexpr int kSystemSection = 3;

    void go_tour(std::optional<TourStep> step) {
        tour_ = step;
        tour_since_ = Clock::now();
        tour_installed_ = false;
        if (step == TourStep::Ask) tour_paired_ = false;
        if (step == TourStep::Setup) open_section_ = kSystemSection;
        std::optional<WirelessPair> code;
        if (step == TourStep::Wireless) {
            std::array<uint8_t, 12> raw{};
            if (random_bytes(raw)) {
                const std::string h = hex(raw);
                code = WirelessPair{"sideglass-" + h.substr(0, 8), h.substr(8)};
            }
        }
        tour_wifi_qr_ = code ? code->qr() : "";
        {
            std::lock_guard lock(sh_.mtx);
            sh_.wireless_pair = code;
        }
        if (!step && !settings_.tour_done) {
            settings_.tour_done = true;
            save_settings(settings_);
        }
    }

    void update_tour(const LiveStats& st, const Snap& s) {
        tour_hole_.reset();
        if (!tour_) return;
        if ((*tour_ == TourStep::Usb || *tour_ == TourStep::Wireless) && tour_installed_) {
            go_tour(TourStep::Setup);
        }
        const TourSeen seen{.needs_setup = s.needs_setup(),
                            .running = st.state != LiveStats::State::Stopped,
                            .streaming = st.state == LiveStats::State::Streaming,
                            .tablet_open = open_section_ == kTabletSection,
                            .pairing_shown = show_pairing_};
        if (const auto next = tour_advance(*tour_, seen)) go_tour(next);
    }

    // The tablet that will connect by itself over the cable, with the app already installed.
    static const AdbDevice* cable_ready(const Snap& s) {
        const AdbDevice* usb = s.usb();
        const auto it = usb ? s.installed.find(usb->serial) : s.installed.end();
        return it != s.installed.end() && it->second ? usb : nullptr;
    }

    // Call right after the control that `step` points at.
    void tour_mark(TourStep step) {
        if (tour_ != step) return;
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        const float top = ImGui::GetWindowPos().y, bottom = top + ImGui::GetWindowHeight();
        if (a.y < top || b.y > bottom) {
            ImGui::SetScrollFromPosY((a.y + b.y) * 0.5f - top, 0.5f);
            animating_ = true; // draw the scrolled frame right away
        }
        const float m = dp(4);
        const float y0 = std::max(a.y - m, top), y1 = std::min(b.y + m, bottom);
        if (y1 - y0 > dp(12)) tour_hole_ = TourBox{a.x - m, y0, b.x - a.x + m * 2, y1 - y0};
    }

    void draw_tour(const LiveStats& st, const Snap& s) {
        if (!tour_) return;
        // Over the cable there is nothing to press: the app opens by itself.
        const bool by_cable = cable_ready(s) && settings_.auto_usb;
        if (tour_number(*tour_) == tour_number(TourStep::OpenTablet) && (by_cable || tour_paired_)) tour_hole_.reset();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        const float vw = vp->WorkSize.x, vh = vp->WorkSize.y;
        constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                            ImGuiWindowFlags_NoNav;
        // Four panels around the hole: they keep the clicks, so nothing else is pressed by accident.
        const TourBox h = tour_hole_.value_or(TourBox{0, vh, 0, 0});
        const float hx = std::clamp(h.x, 0.0f, vw), hr = std::clamp(h.x + h.w, hx, vw);
        const std::array<TourBox, 4> shades = {{{0, 0, vw, h.y},
                                                {0, h.y + h.h, vw, vh - h.y - h.h},
                                                {0, h.y, hx, h.h},
                                                {hr, h.y, vw - hr, h.h}}};
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1, 1));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, palette_.is_dark ? 0.68f : 0.5f));
        for (int i = 0; i < 4; ++i) {
            const TourBox& r = shades[static_cast<size_t>(i)];
            if (r.w < 1 || r.h < 1) continue;
            ImGui::SetNextWindowPos(ImVec2(r.x, r.y));
            ImGui::SetNextWindowSize(ImVec2(r.w, r.h));
            ImGui::Begin(std::format("##shade{}", i).c_str(), nullptr, kFlags);
            ImGui::End();
        }
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(3);
        if (tour_hole_) {
            ImGui::GetForegroundDrawList()->AddRect(ImVec2(h.x, h.y), ImVec2(h.x + h.w, h.y + h.h), u32(palette_.accent),
                                                    dp(5), 0, dp(2.5f));
        }

        const float gap = dp(12);
        const float cw = std::min(dp(400), vw - gap * 2);
        const TourBox at = tour_card_place(tour_hole_, cw, tour_card_h_ > 0 ? tour_card_h_ : dp(240), vw, vh, gap);
        ImGui::SetNextWindowPos(ImVec2(at.x, at.y));
        ImGui::SetNextWindowSizeConstraints(ImVec2(cw, 0), ImVec2(cw, vh - gap * 2));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(dp(18), dp(14)));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, dp(8));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, palette_.surface);
        ImGui::PushStyleColor(ImGuiCol_Border, palette_.border);
        ImGui::Begin("##tour", nullptr, (kFlags & ~ImGuiWindowFlags_NoScrollbar) | ImGuiWindowFlags_AlwaysAutoResize);
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow()); // pressing a panel would cover it
        ImGui::PushFont(fonts_.body, 0.0f);
        draw_tour_card(st, s, by_cable);
        ImGui::PopFont();
        const float height = ImGui::GetWindowHeight();
        if (std::abs(height - tour_card_h_) > 0.5f) animating_ = true; // place it again with its real height
        tour_card_h_ = height;
        ImGui::End();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(3);
    }

    void tour_title(const char* text) {
        ImGui::PushFont(fonts_.body, 20.0f);
        ImGui::TextWrapped("%s", text);
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, dp(2)));
    }

    void draw_tour_card(const LiveStats& st, const Snap& s, bool by_cable) {
        const TourStep step = *tour_;
        const ImVec2 p = ImGui::GetCursorScreenPos();
        label(ImGui::GetWindowDrawList(), ImVec2(p.x, p.y + dp(8)),
              std::format("PASO {} DE {}", tour_number(step), kTourSteps), u32(palette_.muted));
        const float exit_w = ImGui::CalcTextSize("Salir").x + ImGui::GetStyle().FramePadding.x * 2;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - exit_w);
        if (ImGui::Button("Salir")) {
            show_pairing_ = false;
            go_tour(std::nullopt);
            return;
        }
        const float full = ImGui::GetContentRegionAvail().x;
        bool can_skip = true;
        switch (step) {
            case TourStep::Ask:
                can_skip = false;
                tour_title("¿Ya tenés SideGlass en la tablet?");
                if (colored_button("Sí, ya la tengo", palette_.accent, palette_.accent_hi, palette_.accent,
                                   ImVec2(full, 0), palette_.on_accent)) {
                    go_tour(TourStep::Setup);
                }
                ImGui::TextWrapped("Si todavía no, elegí cómo instalarla:");
                if (ImGui::Button("Con el cable USB", ImVec2(full, 0))) go_tour(TourStep::Usb);
                if (ImGui::Button("Sin cable (Android 11 o más nuevo)", ImVec2(full, 0))) go_tour(TourStep::Wireless);
                if (ImGui::Button("Bajarla yo desde la tablet", ImVec2(full, 0))) go_tour(TourStep::Link);
                break;
            case TourStep::Usb:
            case TourStep::Wireless:
                can_skip = false;
                draw_tour_install(s, step == TourStep::Wireless);
                break;
            case TourStep::Link: {
                can_skip = false;
                tour_title("Bajarla desde la tablet");
                ImGui::TextWrapped("Escaneá el código con la cámara, bajá el archivo que termina en .apk y abrilo. Si "
                                   "Android pregunta, permití instalar desde tu navegador.");
                const std::string url = narrow(kReleasesUrl);
                draw_qr(url, dp(180));
                if (primary_button("Ya la instalé")) {
                    std::error_code ec;
                    std::filesystem::remove(local_apk(), ec);
                    go_tour(TourStep::Setup);
                }
                ImGui::SameLine();
                if (ImGui::Button("Copiar el link")) ImGui::SetClipboardText(url.c_str());
                ImGui::SameLine();
                if (ImGui::Button("Volver")) go_tour(TourStep::Ask);
                break;
            }
            case TourStep::Setup:
                tour_title("Prepará Windows");
                ImGui::TextWrapped("Falta el monitor virtual o el permiso del firewall. Tocá «Configurar Windows» y "
                                   "aceptá el aviso de administrador. Se hace una sola vez.");
                break;
            case TourStep::Start:
                tour_title("Empezá a transmitir");
                ImGui::TextWrapped("Tocá INICIAR.");
                break;
            case TourStep::OpenTablet:
            case TourStep::ShowQr:
            case TourStep::ScanQr:
                tour_title("Conectá la tablet");
                if (by_cable) {
                    ImGui::TextWrapped("Está conectada por cable: la app se abre sola en la tablet. Desbloqueá la "
                                       "pantalla para verla.");
                } else if (tour_paired_) {
                    ImGui::TextWrapped("Ya quedó emparejada: abrí SideGlass en la tablet y elegí esta PC en la lista.");
                } else if (step == TourStep::OpenTablet) {
                    ImGui::TextWrapped("Con el cable USB se conecta sola. Por Wi-Fi, tocá la sección TABLET.");
                } else if (step == TourStep::ShowQr) {
                    ImGui::TextWrapped("Tocá «Emparejar por Wi-Fi (mostrar QR)».");
                } else {
                    ImGui::TextWrapped("Abrí SideGlass en la tablet, tocá «Escanear QR» y apuntá a este código. Después "
                                       "elegí esta PC en la lista.");
                }
                if (s.public_network && !by_cable) {
                    status_line(palette_.warn, "Windows marca esta red como pública y bloquea la conexión. Si es la "
                                               "tuya, cambiala a privada en Configuración > Red e Internet.");
                }
                break;
            case TourStep::Place:
                can_skip = false;
                if (st.state == LiveStats::State::Streaming) {
                    tour_title("Listo: la tablet es tu segunda pantalla");
                    ImGui::TextWrapped("En este dibujo, arrastrá la tablet al lado donde la tenés en el escritorio. Para "
                                       "usarla, llevá una ventana hacia ese lado.");
                } else {
                    tour_title("Cuando la tablet se conecte");
                    ImGui::TextWrapped("Va a aparecer en este dibujo: arrastrala al lado donde la tenés en el escritorio.");
                }
                if (primary_button("Terminar")) go_tour(std::nullopt);
                dim_text("La visita queda en la sección TABLET, abajo de todo.");
                break;
        }
        if (can_skip && ImGui::Button("Saltar este paso")) go_tour(tour_skip(step));
    }

    void draw_tour_install(const Snap& s, bool wireless) {
        tour_title(wireless ? "Instalar sin cable" : "Instalar con el cable");
        if (!s.busy.empty()) {
            status_line(palette_.accent, s.busy + "…");
            return;
        }
        const auto back = [&] {
            if (ImGui::Button("Volver")) go_tour(TourStep::Ask);
        };
        const auto error = [&] {
            if (s.notice_error && s.notice_at > tour_since_) status_line(palette_.danger, s.notice, &palette_.danger);
        };
        if (!s.adb_path) {
            ImGui::TextWrapped("Para instalar desde la PC hace falta adb, una herramienta de Google que esta PC no tiene. "
                               "Pesa unos 8 MB. Al bajarla aceptás los términos del SDK de Android.");
            error();
            if (primary_button("Bajarla de Google")) {
                post_task("Bajando adb de Google", [this] {
                    std::string err;
                    if (!download_adb(err)) {
                        sh_.set_notice("adb: " + err, true);
                        return;
                    }
                    std::lock_guard lock(sh_.mtx);
                    sh_.find_adb = sh_.watch_now = true;
                    sh_.cv.notify_all();
                });
            }
            ImGui::SameLine();
            back();
            return;
        }
        std::vector<const AdbDevice*> ready;
        bool waiting_ok = false;
        for (const auto& d : s.devices) {
            if (d.usb == wireless) continue;
            if (d.state == "device") ready.push_back(&d);
            else waiting_ok |= d.state == "unauthorized";
        }
        if (ready.empty()) {
            ImGui::TextWrapped("%s", wireless
                ? "1. En la tablet: Ajustes, Acerca de la tablet, y tocá siete veces «Número de compilación» (en Xiaomi, "
                  "«Versión del SO»).\n2. En Opciones de desarrollador, activá «Depuración inalámbrica» y entrá ahí.\n"
                  "3. Tocá «Vincular dispositivo con código QR» y apuntá a este código."
                : "1. En la tablet: Ajustes, Acerca de la tablet, y tocá siete veces «Número de compilación» (en Xiaomi, "
                  "«Versión del SO»).\n2. En Opciones de desarrollador, activá «Depuración USB».\n3. Conectá el cable.");
            if (wireless && !tour_wifi_qr_.empty()) draw_qr(tour_wifi_qr_, dp(180));
            if (waiting_ok) status_line(palette_.warn, "Aceptá «Permitir depuración USB» en la pantalla de la tablet.");
            else status_line(palette_.muted, "Esperando a la tablet…");
        } else {
            status_line(palette_.ok, "Tablet encontrada.");
        }
        error();
        for (const AdbDevice* d : ready) {
            const auto it = s.installed.find(d->serial);
            const std::string name = d->model.empty() ? d->serial : d->model;
            ImGui::PushID(d->serial.c_str());
            if (it != s.installed.end() && it->second) {
                status_line(palette_.ok, "Ya está instalada en " + name + ".");
                if (primary_button("Seguir")) go_tour(TourStep::Setup);
                ImGui::SameLine();
                if (ImGui::Button("Instalarla de nuevo")) install_apk(d->serial, *s.adb_path, wireless);
            } else if (primary_button(("Instalar en " + name).c_str())) {
                install_apk(d->serial, *s.adb_path, wireless);
            }
            ImGui::PopID();
        }
        back();
    }

    Shared& sh_;
    HostServer& server_;
    Settings& settings_;
    Fonts fonts_;
    std::optional<TourStep> tour_;
    std::optional<TourBox> tour_hole_; // what the tour points at, measured in the current frame
    float tour_card_h_ = 0;
    Clock::time_point tour_since_{};
    std::string tour_wifi_qr_;
    std::atomic<bool> tour_installed_{false};
    std::atomic<bool> tour_paired_{false};
    std::deque<std::string> log_;
    uint64_t log_seq_ = 0;
    std::array<float, kHist> fps_hist_{};
    int hist_pos_ = 0;
    int hist_count_ = 0;
    uint64_t last_sample_ = 0;
    int mode_sel_ = -1;
    DisplayMode mode_seen_; // la resolución actual cuando se eligió: si cambia, la lista la sigue
    bool show_pairing_ = false;
    bool confirm_new_key_ = false;
    bool confirm_uninstall_ = false;
    uint64_t last_alert_ = 0;
    std::atomic<bool> restart_updated_{false};
    int open_section_ = -1;
    std::optional<DisplayPosition> drag_target_; // side the glass is being dragged to
    std::optional<DisplayPosition> pending_pos_; // dropped there, waiting for Windows to apply it
    Clock::time_point pending_until_{};
    std::map<std::string, ImVec4> anim_;         // animated stage boxes (desktop x, y, w, h)
    bool animating_ = false;
    bool glass_seen_ = true;
    float layout_aspect_ = 0.3f; // height / width of the drawn arrangement (last frame)
    MonitorPreview preview_;
    std::string preview_device_;
    bool use_gdi_ = false;
    Palette palette_;
    bool theme_dirty_ = false;
    std::atomic<bool> restart_pending_{false};
    ID3D11Texture2D* preview_tex_ = nullptr;
    ID3D11ShaderResourceView* preview_srv_ = nullptr;
    int tex_w_ = 0, tex_h_ = 0;
    uint64_t preview_seen_ = 0;
};

} // namespace

int run_gui() {
    // One instance only: a second launch brings the existing window to the front.
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\SideGlassHost");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(kWindowClass, nullptr)) {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        } else {
            MessageBoxW(nullptr, L"SideGlass todavía está terminando una tarea. Probá de nuevo en un momento.",
                        L"SideGlass", MB_ICONINFORMATION);
        }
        return 0;
    }

    LogSink::instance().install(false, "sideglass.log");
    // Sin expandir: la ruta real lleva el nombre de usuario y el registro se comparte al pedir soporte.
    std::cout << "[gui] SideGlass " SIDEGLASS_VERSION " - datos en %LOCALAPPDATA%\\SideGlass\n";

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
    {
        std::string key_error;
        const auto key = load_or_create_key(app_data_dir() / "pairing.key", key_error);
        if (key) settings.key = *key;
        else std::cerr << "[gui] " << key_error << "\n"; // the server refuses to start without a key
    }
    const Palette init_pal = resolve_palette(settings.theme);

    const int w = static_cast<int>(720 * g_dpi_scale);
    const int h = std::min<int>(static_cast<int>(800 * g_dpi_scale), (mi.rcWork.bottom - mi.rcWork.top) - 40);
    const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
    const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;

    HWND hwnd = CreateWindowExW(0, kWindowClass, L"SideGlass", WS_OVERLAPPEDWINDOW, x, y, w, h, nullptr, nullptr,
                                inst, nullptr);
    apply_window_theme(hwnd, init_pal);

    if (!g_gfx.create(hwnd)) {
        MessageBoxW(nullptr, L"No se pudo iniciar Direct3D 11.", L"SideGlass", MB_ICONERROR);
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

    bool done = false;
    bool device_lost = false;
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
            device_lost = true;
            break;
        }
        if (!g_gfx.rtv) {
            Sleep(100);
            continue;
        }
        g_gfx.ctx->OMSetRenderTargets(1, &g_gfx.rtv, nullptr);
        g_gfx.ctx->ClearRenderTargetView(g_gfx.rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_gfx.swap->Present(1, 0);
    }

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

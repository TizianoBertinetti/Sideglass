#pragma once

#include "adb.hpp"
#include "display_manager.hpp"
#include "host_server.hpp"
#include "preview_capture.hpp"
#include "system_setup.hpp"
#include "tour.hpp"
#include "version.hpp"

#include <windows.h>
#include <d3d11.h>

#include "imgui.h"
#include "qr.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace twinscreen::gui_internal {

using Clock = std::chrono::steady_clock;
inline constexpr wchar_t kWindowClass[] = L"SideGlassHostWindow";
inline constexpr const char* kVersionLabel = "v" SIDEGLASS_VERSION;

// ---------------------------------------------------------------------------------------------
// Settings (%LOCALAPPDATA%\SideGlass\settings.ini)
// ---------------------------------------------------------------------------------------------
struct Settings {
    int fps = 60;
    int bitrate_mbps = 20;
    int encoder = 0;        // 0 auto, 1 AMF, 2 Media Foundation, 3 NVENC
    std::string display_id; // vacío = automática (monitor virtual)
    bool keep_hdr = false;
    bool auto_display = true; // virtual monitor on only while a tablet is connected
    bool auto_usb = true;     // open the app on the tablet when it is plugged in
    bool autostart = true;    // start the server when the window opens
    int theme = 0;            // 0 auto (Windows), 1 dark, 2 light
    int tablet_w_mm = 0;      // last physical screen size the tablet reported (0 = never)
    int tablet_h_mm = 0;
    int tablet_max_w = 0;     // decoder limits of the last tablet (0 = never)
    int tablet_max_h = 0;
    int tablet_max_blocks = 0;
    bool check_updates = true;
    bool tour_done = false;   // the guided tour opens by itself until it is finished or closed
    Key key{};                // pairing key: lives in pairing.key (DPAPI), never in settings.ini
};

ClientHello tablet_limits(const Settings& s);
Settings load_settings();
void save_settings(const Settings& s);
HostConfig to_config(const Settings& s);
std::string upper_ascii(std::string s);
bool copy_secret(HWND owner, const std::string& text);

// ---------------------------------------------------------------------------------------------
// Background state shared between the UI thread and the worker threads
// ---------------------------------------------------------------------------------------------
struct Shared {
    std::mutex mtx;
    std::condition_variable cv;
    bool quit = false;
    bool watch_now = false;

    std::optional<std::filesystem::path> adb_path;
    bool find_adb = false;                     // just downloaded: look now
    std::optional<WirelessPair> wireless_pair; // QR on screen, waiting for a tablet to read it
    std::vector<AdbDevice> devices;
    std::map<std::string, bool> app_installed;
    std::set<std::string> prepared; // USB devices with tunnel + app launched for this server run
    bool server_running = false;
    bool auto_usb = true;
    std::string pair_uri;         // handed to USB tablets through adb
    bool public_network = false;
    std::vector<std::string> ips; // direcciones de esta PC en la red
    std::string update_version;   // newer release on GitHub ("" = none known)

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

    std::string busy; // label of the running task ("" = idle)
    std::deque<std::function<void()>> tasks;

    std::string notice;
    bool notice_error = false;
    Clock::time_point notice_at{};

    void set_notice(std::string text, bool error);
};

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

Palette resolve_palette(int theme_setting);

struct Fonts {
    ImFont* body = nullptr; // Segoe UI: running text
    ImFont* bold = nullptr; // Segoe UI Semibold
    ImFont* din = nullptr;  // Bahnschrift: wordmark, labels and readouts
    ImFont* mono = nullptr; // Cascadia Mono: log
};

// ---------------------------------------------------------------------------------------------
// D3D11 for the window
// ---------------------------------------------------------------------------------------------
struct Gfx {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* swap = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;

    bool create(HWND hwnd);
    void create_rtv();
    void release_rtv();
    void resize(UINT w, UINT h);
    void destroy();
};

extern Gfx g_gfx;
extern float g_dpi_scale;

inline float dp(float v) { return v * g_dpi_scale; }

// ---------------------------------------------------------------------------------------------
// The panel
// ---------------------------------------------------------------------------------------------
class Panel {
public:
    bool restart_updated() const { return restart_updated_; }
    Panel(Shared& sh, HostServer& server, Settings& settings, Fonts fonts);

    const Palette& palette() const { return palette_; }
    bool consume_theme_dirty() { return std::exchange(theme_dirty_, false); }
    void refresh_palette() { palette_ = resolve_palette(settings_.theme); }

    void release_gpu();
    void start_server();
    void stop_server();
    bool waits_off() const;
    void restart_server();

    // Redraw often while the live picture runs or the stage is animating.
    bool animating() const { return animating_; }
    // Takes the newest picture of the virtual monitor. True if there is something new to draw.
    bool poll_preview() { return preview_.update(g_gfx.ctx); }
    HANDLE preview_event() const { return preview_.frame_event(); }
    void pause_preview() { preview_.stop(); }

    void draw();
    void tick();

private:
    static constexpr int kHist = 90;
    static constexpr int kTabletSection = 1;
    static constexpr int kSystemSection = 3;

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
        const AdbDevice* usb() const;
        const AdbDevice* pending_usb() const;
        bool needs_setup() const;
    };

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

    struct StageTransform {
        ImVec2 p0{};
        ImVec2 p1{};
        float minx = 0, miny = 0, maxx = 0, maxy = 0;
        float ox = 0, oy = 0, scale = 1.0f;
        float gap = 0;

        ImVec2 map(float x, float y) const { return ImVec2(ox + (x - minx) * scale, oy + (y - miny) * scale); }
        void screen_rect(const StageBox& b, ImVec2& a, ImVec2& c) const {
            a = map(b.x, b.y);
            c = map(b.x + b.w, b.y + b.h);
            a.x += gap;
            a.y += gap;
            c.x -= gap;
            c.y -= gap;
        }
    };

    // Core helpers (gui.cpp)
    Snap snapshot();
    void sync_live_stats(const LiveStats& st);
    void set_running(bool r);
    void post_task(std::string label, std::function<void()> fn);
    void settings_changed();
    void poll_log();
    void update_live_preview(const Snap& s);
    void update_preview_texture();
    void sh_preview_wanted();

    ImU32 u32(const ImVec4& c, float alpha = 1.0f) const;
    static float text_w(ImFont* f, float size_px, std::string_view t);
    static float tracked(ImDrawList* dl, ImFont* font, float size_px, ImVec2 pos, ImU32 color, std::string_view text,
                         float tracking_px);
    float label(ImDrawList* dl, ImVec2 pos, std::string_view text, ImU32 color);
    float label_w(std::string_view text);
    static void dashed_line(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 c, float dash, float th);
    static void dashed_rect(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 c, float dash, float th);
    static void viewfinder(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 c, float off, float len, float th);
    void dimension(ImDrawList* dl, ImVec2 a, ImVec2 b, const std::string& text, int side = 0);
    void draw_logo_mark(ImDrawList* dl, ImVec2 p, float s);
    void dim_text(const std::string& text);
    void status_line(const ImVec4& dot, const std::string& text, const ImVec4* text_color = nullptr);
    bool colored_button(const char* lbl, const ImVec4& base, const ImVec4& hover, const ImVec4& active,
                        const ImVec2& size, const ImVec4& text);
    bool primary_button(const char* lbl);
    void sub_label(std::string_view text);
    void draw_qr(const std::string& text, float max_side);
    void draw_topbar(const LiveStats& st);
    void draw_notice(const Snap& s);

    // Stage & telemetry (gui_stage.cpp)
    static void place_glass(StageBox& g, const StageBox& prim, DisplayPosition pos);
    static std::string measure(float mm, int px);
    static std::string diagonal(float mm_w, float mm_h);
    std::vector<StageBox> target_layout(const Snap& s, std::optional<DisplayPosition> pos);
    void animate(std::vector<StageBox>& boxes);
    void draw_glass(ImDrawList* dl, ImVec2 a, ImVec2 c, bool streaming, const std::string& name);
    void draw_stage_chrome(ImDrawList* dl, ImVec2 p0, ImVec2 p1, bool can_drag);
    void draw_stage_dimensions(ImDrawList* dl, const StageTransform& tr, const StageBox& b, ImVec2 a, ImVec2 c);
    const StageBox* draw_stage_monitors(ImDrawList* dl, const StageTransform& tr, const std::vector<StageBox>& boxes);
    void draw_stage_glass(ImDrawList* dl, const StageTransform& tr, const LiveStats& st, const Snap& s,
                          const StageBox& g, const StageBox& prim);
    void draw_stage_footer(ImDrawList* dl, ImVec2 p0, ImVec2 p1, const LiveStats& st, const Snap& s, bool glass_live);
    void draw_stage(const LiveStats& st, const Snap& s, float w, float h);
    void draw_telemetry_readouts(ImDrawList* dl, ImVec2 p, float w, const LiveStats& st, bool live);
    float draw_telemetry_latency(ImDrawList* dl, ImVec2 p, float w, const LiveStats& st, bool live);
    float draw_telemetry_fps_trace(ImDrawList* dl, ImVec2 p, float w);
    void draw_telemetry_detail(const LiveStats& st, const Snap& s);
    void draw_telemetry(const LiveStats& st, const Snap& s);

    // Collapsible sections (gui_sections.cpp)
    bool section_header(int idx, const char* title, const std::string& summary, const ImVec4& summary_col);
    void begin_section_body();
    void end_section_body();
    void draw_sections(const LiveStats& st, const Snap& s);
    void draw_screen_resolution(const LiveStats& st, const Snap& s);
    void draw_screen_capture_source(const Snap& s);
    void draw_sec_screen(const LiveStats& st, const Snap& s);
    void draw_tablet_usb(const LiveStats& st, const Snap& s);
    void draw_tablet_wifi(const LiveStats& st, const Snap& s);
    void draw_sec_tablet(const LiveStats& st, const Snap& s);
    void draw_pairing();
    void renew_key();
    static bool apk_available();
    void install_apk(const std::string& serial, const std::filesystem::path& adb_path, bool wireless = false);
    void draw_sec_quality(const LiveStats& st);
    void draw_system_windows(const Snap& s);
    void draw_system_appearance();
    void draw_system_version(const Snap& s);
    void draw_system_log();
    void draw_sec_system(const Snap& s);

    // Guided tour (gui_tour.cpp)
    void go_tour(std::optional<TourStep> step);
    void update_tour(const LiveStats& st, const Snap& s);
    static const AdbDevice* cable_ready(const Snap& s);
    void tour_mark(TourStep step);
    void draw_tour_shades(float vw, float vh, ImGuiWindowFlags flags);
    void draw_tour(const LiveStats& st, const Snap& s);
    void tour_title(const char* text);
    void draw_tour_ask(float full);
    void draw_tour_link();
    void draw_tour_connect(TourStep step, const Snap& s, bool by_cable);
    void draw_tour_place(const LiveStats& st);
    void draw_tour_card(const LiveStats& st, const Snap& s, bool by_cable);
    void draw_tour_install_need_adb(const Snap& s);
    void draw_tour_install_devices(const Snap& s, bool wireless);
    void draw_tour_install(const Snap& s, bool wireless);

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
    std::string qr_text_;
    std::optional<qr::Code> qr_code_;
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

} // namespace twinscreen::gui_internal

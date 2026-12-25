#include "host_server.hpp"

#include "d3d11_converter.hpp"
#include "discovery.hpp"
#include "dxgi_capture.hpp"
#include "net_raii.hpp"
#include "system_setup.hpp"
#include "app_paths.hpp"
#include "frame_scheduler.hpp"
#include "logic.hpp"

#include <objbase.h>
#include <mmsystem.h>
#include <avrt.h>
#include <qos2.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace twinscreen {

namespace {

using Clock = std::chrono::steady_clock;

class QosFlowGuard {
public:
    QosFlowGuard() = default;
    ~QosFlowGuard() { reset(); }
    QosFlowGuard(const QosFlowGuard&) = delete;
    QosFlowGuard& operator=(const QosFlowGuard&) = delete;

    void attach(SOCKET sock, const sockaddr_in& dest) {
        reset();
        dll_ = LoadLibraryW(L"qwave.dll");
        if (!dll_) return;
        using CreateFn = BOOL(WINAPI*)(PQOS_VERSION, PHANDLE);
        using AddFn = BOOL(WINAPI*)(HANDLE, SOCKET, PSOCKADDR, QOS_TRAFFIC_TYPE, DWORD, PQOS_FLOWID);

        auto create_fn = reinterpret_cast<CreateFn>(GetProcAddress(dll_, "QOSCreateHandle"));
        auto add_fn = reinterpret_cast<AddFn>(GetProcAddress(dll_, "QOSAddSocketToFlow"));
        remove_fn_ = reinterpret_cast<void*>(GetProcAddress(dll_, "QOSRemoveSocketFromFlow"));
        close_fn_ = reinterpret_cast<void*>(GetProcAddress(dll_, "QOSCloseHandle"));
        if (!create_fn || !add_fn || !close_fn_) {
            reset();
            return;
        }
        QOS_VERSION ver{1, 0};
        if (!create_fn(&ver, &handle_)) {
            reset();
            return;
        }
        sock_ = sock;
        if (!add_fn(handle_, sock_, const_cast<SOCKADDR*>(reinterpret_cast<const SOCKADDR*>(&dest)),
                    QOSTrafficTypeAudioVideo, QOS_NON_ADAPTIVE_FLOW, &flow_id_)) {
            flow_id_ = 0;
        }
    }

    void reset() {
        if (handle_) {
            if (flow_id_ != 0 && remove_fn_ && sock_ != INVALID_SOCKET) {
                using RemoveFn = BOOL(WINAPI*)(HANDLE, SOCKET, QOS_FLOWID, DWORD);
                reinterpret_cast<RemoveFn>(remove_fn_)(handle_, sock_, flow_id_, 0);
            }
            if (close_fn_) {
                using CloseFn = BOOL(WINAPI*)(HANDLE);
                reinterpret_cast<CloseFn>(close_fn_)(handle_);
            }
            handle_ = nullptr;
        }
        flow_id_ = 0;
        sock_ = INVALID_SOCKET;
        remove_fn_ = nullptr;
        close_fn_ = nullptr;
        if (dll_) {
            FreeLibrary(dll_);
            dll_ = nullptr;
        }
    }

private:
    HMODULE dll_ = nullptr;
    HANDLE handle_ = nullptr;
    SOCKET sock_ = INVALID_SOCKET;
    QOS_FLOWID flow_id_ = 0;
    void* remove_fn_ = nullptr;
    void* close_fn_ = nullptr;
};


// Windows 11 silently ignores timeBeginPeriod() for processes without a visible window and may put
// them on EcoQoS. Then every Sleep(1)/wait inside the GPU driver, AMF runtime or MF lasts a full
// 15.6 ms tick, capping the encoder at ~60 fps no matter the resolution. Opt out of both.
void disable_power_throttling() {
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    state.StateMask = 0; // 0 = throttling OFF for the masked features
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
}

class TimerResolutionGuard {
public:
    TimerResolutionGuard() {
        disable_power_throttling();
        timeBeginPeriod(1);
    }
    ~TimerResolutionGuard() { timeEndPeriod(1); }
    TimerResolutionGuard(const TimerResolutionGuard&) = delete;
    TimerResolutionGuard& operator=(const TimerResolutionGuard&) = delete;
};

class ComGuard {
public:
    ComGuard() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        initialized_ = SUCCEEDED(hr);
    }
    ~ComGuard() {
        if (initialized_) {
            CoUninitialize();
        }
    }
    ComGuard(const ComGuard&) = delete;
    ComGuard& operator=(const ComGuard&) = delete;

private:
    bool initialized_ = false;
};

// Registers the calling thread with MMCSS ("Capture"/"Pro Audio" class scheduling) so capture and
// encode are not starved when the desktop is busy. Same idea as Sunshine's thread priorities.
class MmcssGuard {
public:
    explicit MmcssGuard(const wchar_t* task) {
        DWORD idx = 0;
        handle_ = AvSetMmThreadCharacteristicsW(task, &idx);
        if (handle_) AvSetMmThreadPriority(handle_, AVRT_PRIORITY_HIGH);
    }
    ~MmcssGuard() {
        if (handle_) AvRevertMmThreadCharacteristics(handle_);
    }
    MmcssGuard(const MmcssGuard&) = delete;
    MmcssGuard& operator=(const MmcssGuard&) = delete;

private:
    HANDLE handle_ = nullptr;
};


// Windows reubica los monitores sin avisar a la sesión: se relee dónde está la pantalla.
void refresh_position(twinscreen::DisplayInfo& disp) {
    DEVMODEA dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsExA(disp.device_name.c_str(), ENUM_CURRENT_SETTINGS, &dm, 0) && dm.dmPelsWidth && dm.dmPelsHeight) {
        disp.left = dm.dmPosition.x;
        disp.top = dm.dmPosition.y;
        disp.width = static_cast<uint16_t>(dm.dmPelsWidth);
        disp.height = static_cast<uint16_t>(dm.dmPelsHeight);
    }
}

void inject_touch_event(const twinscreen::DisplayInfo& disp, const twinscreen::TouchEvent& ev) {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 1 || vh <= 1 || disp.width == 0 || disp.height == 0) {
        return;
    }

    if (ev.action == 4) {
        INPUT wheel{};
        wheel.type = INPUT_MOUSE;
        wheel.mi.dwFlags = MOUSEEVENTF_WHEEL;
        wheel.mi.mouseData = static_cast<DWORD>(static_cast<int>(ev.y_norm) - 32768);
        SendInput(1, &wheel, sizeof(INPUT));
        return;
    }

    const double px = static_cast<double>(disp.left) +
        (static_cast<double>(ev.x_norm) / 65535.0) * static_cast<double>(std::max<int>(1, disp.width - 1));
    const double py = static_cast<double>(disp.top) +
        (static_cast<double>(ev.y_norm) / 65535.0) * static_cast<double>(std::max<int>(1, disp.height - 1));

    const LONG abs_x = std::clamp(
        std::lround(((px - static_cast<double>(vx)) * 65535.0) / static_cast<double>(vw - 1)),
        0L, 65535L);
    const LONG abs_y = std::clamp(
        std::lround(((py - static_cast<double>(vy)) * 65535.0) / static_cast<double>(vh - 1)),
        0L, 65535L);

    INPUT inputs[2]{};
    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi.dx = abs_x;
    inputs[0].mi.dy = abs_y;
    inputs[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;

    UINT count = 1;
    switch (ev.action) {
        case 0: // down
            inputs[0].mi.dwFlags |= MOUSEEVENTF_LEFTDOWN;
            break;
        case 1: // move
            break;
        case 2: // up
            inputs[0].mi.dwFlags |= MOUSEEVENTF_LEFTUP;
            break;
        case 3: // right click
            inputs[0].mi.dwFlags |= MOUSEEVENTF_RIGHTDOWN;
            inputs[1] = inputs[0];
            inputs[1].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_RIGHTUP;
            count = 2;
            break;
        default:
            return;
    }

    SendInput(count, inputs, sizeof(INPUT));
}

// ---------------------------------------------------------------------------------------------
// GPU pipeline: DXGI capture -> D3D11 NV12 conversion -> hardware H.264 encode
// ---------------------------------------------------------------------------------------------
// The tablet panel is SDR. If Windows has HDR on for the virtual display, Desktop Duplication returns
// HDR-mapped pixels and everything looks washed out, so switch that one display to SDR.
void ensure_sdr_if_virtual(const twinscreen::DisplayInfo& d, const HostConfig& cfg) {
    if (!d.is_virtual || !d.is_hdr) return;
    if (cfg.keep_hdr) {
        std::cout << "[host] WARNING: virtual display is in HDR mode (--keep-hdr): colours will look washed out.\n";
        return;
    }
    if (twinscreen::disable_advanced_color(d)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // let the mode change settle
    }
}

// Delay-based adaptive bitrate for Wi-Fi (same idea as WebRTC's GCC, much simplified).
// The client measures how much the one-way delay grows above its minimum ("queue delay"): that is
// the network buffer filling up, and it shows up *before* packets get lost. React to it fast,
// recover slowly. A missing report also counts as congestion (the control path is choking too).
class RateController {
public:
    RateController(uint32_t start_bps, uint32_t max_bps)
        : bitrate_(start_bps), max_(max_bps), min_(std::min<uint32_t>(1'500'000, max_bps)) {}

    // Returns the new bitrate if it changed.
    std::optional<uint32_t> on_feedback(const twinscreen::Feedback& fb, Clock::time_point now) {
        std::lock_guard lock(mtx_);
        last_feedback_ = now;
        const uint32_t before = bitrate_;
        if (fb.queue_delay_ms > 80 || fb.lost_frames > 1) {
            decrease(0.65, now);
        } else if (fb.queue_delay_ms > 35 || fb.lost_frames == 1) {
            decrease(0.85, now);
        } else if (fb.queue_delay_ms < 15 && now - last_change_ >= std::chrono::milliseconds(750) &&
                   static_cast<uint64_t>(fb.recv_kbps) * 1000ULL >= static_cast<uint64_t>(bitrate_) * 55ULL / 100ULL) {
            bitrate_ = std::min<uint32_t>(max_, bitrate_ + std::max<uint32_t>(300'000, bitrate_ / 12));
            last_change_ = now;
        }
        last_queue_delay_ = fb.queue_delay_ms;
        return bitrate_ != before ? std::optional<uint32_t>(bitrate_) : std::nullopt;
    }

    std::optional<uint32_t> on_tick(Clock::time_point now) {
        std::lock_guard lock(mtx_);
        if (last_feedback_ == Clock::time_point{} || now - last_feedback_ < std::chrono::milliseconds(1200)) {
            return std::nullopt;
        }
        const uint32_t before = bitrate_;
        decrease(0.7, now);
        last_feedback_ = now; // at most one cut per silent interval
        return bitrate_ != before ? std::optional<uint32_t>(bitrate_) : std::nullopt;
    }

    void arm(Clock::time_point now) {
        std::lock_guard lock(mtx_);
        last_feedback_ = now;
    }

    uint32_t bitrate() {
        std::lock_guard lock(mtx_);
        return bitrate_;
    }
    uint16_t queue_delay() {
        std::lock_guard lock(mtx_);
        return last_queue_delay_;
    }

private:
    void decrease(double factor, Clock::time_point now) {
        // One cut per ~300 ms: reports keep showing the old queue for a while after a cut.
        if (now - last_cut_ < std::chrono::milliseconds(300)) return;
        bitrate_ = std::max<uint32_t>(min_, static_cast<uint32_t>(bitrate_ * factor));
        last_cut_ = now;
        last_change_ = now;
    }

    std::mutex mtx_;
    uint32_t bitrate_;
    uint32_t max_;
    uint32_t min_;
    uint16_t last_queue_delay_ = 0;
    Clock::time_point last_feedback_{};
    Clock::time_point last_change_{};
    Clock::time_point last_cut_{};
};

// Paces UDP datagrams at a fixed rate so a frame leaves as a smooth stream instead of a burst that
// overflows the Wi-Fi access point queue (bufferbloat -> seconds of latency).
class UdpPacer {
public:
    UdpPacer() {
        timer_ = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    ~UdpPacer() {
        if (timer_) CloseHandle(timer_);
    }
    UdpPacer(const UdpPacer&) = delete;
    UdpPacer& operator=(const UdpPacer&) = delete;

    void set_rate_bps(double bps) { bytes_per_us_ = bps / 8.0 / 1e6; }

    void wait_and_account(size_t bytes) {
        const auto now = Clock::now();
        if (next_ < now - std::chrono::milliseconds(2)) {
            next_ = now; // idle gap: do not "save up" credit for a later burst
        }
        while (Clock::now() < next_) {
            const auto left = next_ - Clock::now();
            if (timer_ && left > std::chrono::microseconds(300)) {
                const int64_t wait_100ns =
                    -std::chrono::duration_cast<std::chrono::nanoseconds>(left - std::chrono::microseconds(150)).count() / 100;
                if (wait_100ns < 0) {
                    LARGE_INTEGER due{};
                    due.QuadPart = wait_100ns;
                    SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE);
                    WaitForSingleObject(timer_, 5);
                    continue;
                }
            }
            if (left > std::chrono::microseconds(1500)) {
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            } else {
                std::this_thread::yield();
            }
        }
        next_ += std::chrono::nanoseconds(static_cast<int64_t>(bytes / bytes_per_us_ * 1000.0));
    }

private:
    HANDLE timer_ = nullptr;
    double bytes_per_us_ = 40e6 / 8.0 / 1e6;
    Clock::time_point next_{};
};

struct Pipeline {
    twinscreen::DxgiCapture capture;
    twinscreen::D3D11Converter converter;
    std::unique_ptr<twinscreen::VideoEncoder> encoder;
    uint16_t width = 0;
    uint16_t height = 0;

    bool init(const HostConfig& cfg, const twinscreen::ClientHello& hello, bool intra_refresh,
              uint32_t bitrate_bps, twinscreen::VideoCodec codec, std::string& err) {
        if (!capture.init(cfg.selected_display_index, err)) {
            err = "DxgiCapture: " + err;
            return false;
        }
        // Default: the native display size (no resampling = sharpest text), shrunk only as much as
        // the tablet's hardware decoder requires. Explicit --width/--height always win.
        if (cfg.width && cfg.height) {
            width = static_cast<uint16_t>(cfg.width & ~1u);
            height = static_cast<uint16_t>(cfg.height & ~1u);
        } else {
            // No decoder limits reported (hello lost/late): assume 1080p, which every Android
            // hardware decoder handles, instead of risking a fall-back to software decoding.
            twinscreen::ClientHello limits = hello;
            if (limits.max_width == 0 || limits.max_height == 0) {
                limits.max_width = 1920;
                limits.max_height = 1088;
                limits.max_blocks_per_frame = 8160;
            }
            const auto fit = twinscreen::fit_stream_size(capture.width(), capture.height(), limits);
            width = fit.width;
            height = fit.height;
        }
        const bool native_size = width == capture.width() && height == capture.height();
        encoder = twinscreen::create_video_encoder(
            cfg.encoder, capture.device(),
            {.width = width, .height = height, .fps = cfg.fps, .bitrate_bps = bitrate_bps,
             .intra_refresh = intra_refresh, .codec = codec},
            native_size, err);
        if (!encoder) {
            err = "Encoder: " + err;
            return false;
        }
        if (!encoder->wants_bgra() &&
            !converter.init(capture.device(), capture.context(), capture.width(), capture.height(),
                            width, height, err)) {
            err = "D3D11Converter: " + err;
            return false;
        }
        std::cout << std::format("[host] Pipeline ready: {}x{} -> {}x{} @ {}fps, {:.1f} Mbps, {}\n",
                                 capture.width(), capture.height(), width, height, cfg.fps,
                                 cfg.bitrate_bps / 1e6, encoder->name());
        return true;
    }

    // Returns the texture to hand to the encoder for the given capture slot.
    ID3D11Texture2D* encoder_input(ID3D11Texture2D* frame_tex) {
        if (!frame_tex) return nullptr;
        if (encoder->wants_bgra()) {
            return frame_tex;
        }
        return converter.convert(frame_tex) ? converter.nv12_texture() : nullptr;
    }
};

struct StageStats {
    double sum_cap = 0, sum_conv = 0, sum_enc = 0;
    double max_enc = 0;
    uint64_t encodes = 0, captures = 0, idr = 0, skipped_backpressure = 0;
    uint64_t bytes = 0;
    void reset() { *this = StageStats{}; }
};

} // namespace

uint32_t parse_bitrate(std::string_view text) {
    if (text.empty()) return 20'000'000;
    char suffix = text.back();
    if (suffix == 'M' || suffix == 'm') {
        return static_cast<uint32_t>(std::stod(std::string(text.substr(0, text.size() - 1))) * 1'000'000.0);
    }
    if (suffix == 'K' || suffix == 'k') {
        return static_cast<uint32_t>(std::stod(std::string(text.substr(0, text.size() - 1))) * 1'000.0);
    }
    return static_cast<uint32_t>(std::stoul(std::string(text)));
}

std::string handshake_alert(HandshakeResult result, std::string_view ip, uint16_t client_version) {
    switch (result) {
        case HandshakeResult::OldApp:
            return "La app de la tablet es de una versión anterior: actualizala desde la sección Tablet "
                   "o instalá el APK de esta versión.";
        case HandshakeResult::VersionMismatch:
            return std::format("La app de la tablet usa el protocolo {} y este programa el {}: instalá la "
                               "misma versión de SideGlass en los dos.", client_version, kProtocolVersion);
        case HandshakeResult::Rejected:
            return std::format("Rechacé una conexión de {}: esa tablet no está emparejada con esta PC.", ip);
        default:
            return {};
    }
}

int run_bench(const HostConfig& cfg, int seconds, bool raw, bool intra, bool hevc, const std::string& dump_path) {
    const auto selected = pick_best_display(enumerate_displays(), cfg.requested_display, cfg.requested_display_id);
    if (!selected) {
        std::cerr << "[bench] display not found" << std::endl;
        return 1;
    }
    HostConfig bcfg = cfg;
    bcfg.selected_display_index = selected->index;
    ensure_sdr_if_virtual(*selected, bcfg);
    Pipeline p;
    std::string err;
    twinscreen::ClientHello no_limits{};
    no_limits.max_width = 8192;
    no_limits.max_height = 8192; // bench: native size unless --width/--height
    if (!p.init(bcfg, no_limits, intra, cfg.bitrate_bps,
                hevc ? twinscreen::VideoCodec::Hevc : twinscreen::VideoCodec::H264, err)) {
        std::cerr << "[bench] " << err << "\n";
        return 1;
    }
    MmcssGuard mmcss(L"Capture");
    twinscreen::FrameScheduler sched(cfg.fps);
    std::ofstream dump;
    if (!dump_path.empty()) dump.open(dump_path, std::ios::binary | std::ios::trunc);
    std::vector<uint8_t> au;
    StageStats s;
    auto window = Clock::now();
    const auto end = window + std::chrono::seconds(seconds);
    const auto t_start = window;
    bool first = true;
    while (Clock::now() < end) {
        const auto t0 = Clock::now();
        bool is_new = false;
        if (raw && !first) {
            is_new = true;
        } else if (!p.capture.acquire_frame(sched.acquire_timeout_ms(t0), is_new)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        const auto t1 = Clock::now();
        ++s.captures;
        s.sum_cap += std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (is_new) sched.mark_dirty(t1);
        if (!raw && !sched.should_encode(t1, first)) continue;
        ID3D11Texture2D* input = p.encoder_input(p.capture.frame_texture());
        if (!input) continue;
        const auto t2 = Clock::now();
        bool idr = false;
        const int64_t pts = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t_start).count() / 100;
        if (!p.encoder->encode(input, pts, first, au, idr)) continue;
        if (dump) dump.write(reinterpret_cast<const char*>(au.data()), static_cast<std::streamsize>(au.size()));
        const auto t3 = Clock::now();
        first = false;
        sched.on_encoded(t1);
        const double enc_ms = std::chrono::duration<double, std::milli>(t3 - t2).count();
        s.sum_conv += std::chrono::duration<double, std::milli>(t2 - t1).count();
        s.sum_enc += enc_ms;
        s.max_enc = std::max(s.max_enc, enc_ms);
        s.bytes += au.size();
        s.idr += idr ? 1 : 0;
        ++s.encodes;
        if (t3 - window >= std::chrono::seconds(1)) {
            const double el = std::chrono::duration<double>(t3 - window).count();
            std::cout << std::format(
                "[bench] {:.1f} enc/s | {:.2f} Mbps | conv={:.2f}ms enc={:.2f}ms (max {:.2f}) | idr={}\n",
                s.encodes / el, s.bytes * 8.0 / el / 1e6, s.sum_conv / std::max<uint64_t>(1, s.encodes),
                s.sum_enc / std::max<uint64_t>(1, s.encodes), s.max_enc, s.idr);
            s.reset();
            window = t3;
        }
    }
    return 0;
}

namespace {

struct StatsSink {
    std::mutex& mtx;
    LiveStats& stats;
    template <class F>
    void update(F&& f) {
        std::lock_guard lock(mtx);
        f(stats);
    }
};

// A client that passed the handshake: only these reach serve_client().
struct PairedClient {
    twinscreen::UniqueSocket socket;
    sockaddr_in addr{};
    twinscreen::SessionKeys keys;
};

constexpr auto kHandshakeTimeout = std::chrono::seconds(4);
constexpr size_t kMaxControlPacket = 64 * 1024;
constexpr int kMaxHandshakes = 8;
constexpr int kMaxHandshakesPerIp = 4;
constexpr char kNoDisplayAlert[] =
    "No hay monitor virtual, así que no se transmite ninguna pantalla: configurá Windows y extendé el "
    "escritorio, o elegí en «Pantalla a capturar» cuál querés transmitir.";

void raise_alert(StatsSink& sink, const std::string& alert) {
    bool repeated = false;
    sink.update([&](LiveStats& ls) {
        repeated = ls.alert == alert;
        ls.alert = alert;
        ++ls.alert_id;
    });
    if (!repeated) std::cerr << "[host] " << alert << "\n";
}

void serve_client(
    twinscreen::UniqueSocket client,
    const sockaddr_in& client_addr,
    const twinscreen::SessionKeys& keys,
    const HostConfig& cfg,
    const twinscreen::DisplayInfo& display,
    std::stop_token st,
    StatsSink& sink
) {
    const DWORD nodelay = 1;
    setsockopt(client.get(), IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    // Small kernel buffer: congestion must surface in *our* queue (where we can react by encoding
    // less often) instead of silently piling up seconds of video inside the socket.
    const int send_buf = 256 * 1024;
    setsockopt(client.get(), SOL_SOCKET, SO_SNDBUF,
               reinterpret_cast<const char*>(&send_buf), sizeof(send_buf));
    const DWORD send_timeout_ms = 3000;
    setsockopt(client.get(), SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&send_timeout_ms), sizeof(send_timeout_ms));
    const DWORD recv_timeout_ms = 5000;
    setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&recv_timeout_ms), sizeof(recv_timeout_ms));
    const BOOL keepalive = TRUE;
    setsockopt(client.get(), SOL_SOCKET, SO_KEEPALIVE,
               reinterpret_cast<const char*>(&keepalive), sizeof(keepalive));

    // While a tablet is connected, keep the displays on: when Windows blanks them for inactivity,
    // Desktop Duplication stops delivering frames and the tablet freezes (Sunshine does the same).
    struct DisplayAwake {
        DisplayAwake() { SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED); }
        ~DisplayAwake() { SetThreadExecutionState(ES_CONTINUOUS); }
    } display_awake;

    twinscreen::SecureChannel channel;
    if (!channel.init(keys.tcp_h2c, keys.tcp_c2h)) {
        std::cerr << "[host] No se pudo iniciar el cifrado (BCrypt)\n";
        return;
    }

    // 1. Read ClientHello (UDP port for Wi-Fi + decoder limits), the first encrypted record.
    twinscreen::ClientHello hello{};
    {
        bool got_readable = false;
        for (int wait_step = 0; wait_step < 25 && !st.stop_requested(); ++wait_step) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(client.get(), &rfds);
            timeval tv{};
            tv.tv_usec = 200000; // 200 ms slices so stop() isn't blocked for 5 s
            const int sel = select(0, &rfds, nullptr, nullptr, &tv);
            if (sel > 0) {
                got_readable = true;
                break;
            }
            if (sel < 0) {
                return;
            }
        }
        if (st.stop_requested() || !got_readable) return;
        std::vector<uint8_t> packet;
        twinscreen::PacketView view;
        if (!channel.recv(client.get(), packet, 1024) || !twinscreen::parse_packet(packet, view) ||
            view.type != twinscreen::PacketType::ClientHello) {
            return;
        }
        hello = twinscreen::decode_client_hello(view.payload);
    }
    std::cout << std::format("[host] ClientHello: udp_port={} decoder max {}x{} ({} MB/frame) screen {}x{} mm\n",
                             hello.udp_port, hello.max_width, hello.max_height, hello.max_blocks_per_frame,
                             hello.screen_w_mm, hello.screen_h_mm);

    // 2. Video transport: UDP for Wi-Fi clients that asked for it, TCP for USB (adb reverse).
    bool use_udp = false;
    twinscreen::UniqueSocket udp_sock;
    sockaddr_in udp_dest{};
    QosFlowGuard qos_guard;
    twinscreen::UdpSealer udp_sealer;
    const bool loopback = client_addr.sin_addr.s_addr == htonl(INADDR_LOOPBACK);
    if (hello.udp_port > 0 && !loopback) {
        twinscreen::UniqueSocket s(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
        if (s) {
            const int udp_snd = 256 * 1024;
            setsockopt(s.get(), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&udp_snd), sizeof(udp_snd));
            const int tos = 0x88; // DSCP AF41 fallback
            setsockopt(s.get(), IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&tos), sizeof(tos));
            udp_dest = client_addr;
            udp_dest.sin_port = htons(hello.udp_port);
            qos_guard.attach(s.get(), udp_dest);
            udp_sock = std::move(s);
            use_udp = udp_sealer.init(keys.udp_h2c);
        }
    }
    std::cout << std::format("[host] Video transport: {}\n", use_udp ? "UDP (Wi-Fi)" : "TCP (USB/LAN)");

    // 3. Build the pipeline. Wi-Fi starts at a conservative bitrate that the rate
    //    controller raises while the link keeps up.
    const uint32_t max_bitrate = cfg.bitrate_bps;
    const uint32_t start_bitrate = use_udp ? std::min<uint32_t>(max_bitrate, 6'000'000) : max_bitrate;
    const auto requested_codec =
        ((hello.flags & twinscreen::kClientFlagHevc) != 0)
            ? twinscreen::VideoCodec::Hevc
            : twinscreen::VideoCodec::H264;
    Pipeline pipeline;
    std::string err;
    if (!pipeline.init(cfg, hello, use_udp, start_bitrate, requested_codec, err)) {
        std::cerr << "[host] " << err << "\n";
        return;
    }
    {
        char ip_buf[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &client_addr.sin_addr, ip_buf, sizeof(ip_buf));
        const std::string enc_name = pipeline.encoder->name();
        sink.update([&](LiveStats& ls) {
            ls.state = LiveStats::State::Streaming;
            ls.client_ip = ip_buf;
            ls.udp = use_udp;
            ls.width = pipeline.width;
            ls.height = pipeline.height;
            ls.screen_w_mm = hello.screen_w_mm;
            ls.screen_h_mm = hello.screen_h_mm;
            ls.decoder_max_w = hello.max_width;
            ls.decoder_max_h = hello.max_height;
            ls.decoder_max_blocks = hello.max_blocks_per_frame;
            ls.encoder = enc_name;
            ls.display = std::format("{} {}x{}", display.device_name, display.width, display.height);
            ls.target_bps = start_bitrate;
            ++ls.sessions;
        });
    }

    const twinscreen::StreamConfig stream_cfg{
        .width = pipeline.width,
        .height = pipeline.height,
        .fps = cfg.fps,
        .flags = twinscreen::config_flags(use_udp,
                                          pipeline.encoder->codec() == twinscreen::VideoCodec::Hevc),
    };
    const auto cfg_payload = twinscreen::encode_config(stream_cfg);
    const auto cfg_header = twinscreen::encode_header(
        twinscreen::PacketType::Config, static_cast<uint32_t>(cfg_payload.size()));
    if (!channel.send(client.get(), cfg_header, cfg_payload)) {
        std::cerr << "[host] Failed to send config packet\n";
        return;
    }

    struct OutgoingPacket {
        std::array<uint8_t, twinscreen::kHeaderSize> header{};
        std::vector<uint8_t> payload;
        uint8_t flags = 0;
        bool is_video = false;
        Clock::time_point captured_at{};
    };

    struct SendQueue {
        std::mutex mtx;
        std::condition_variable cv;
        std::deque<OutgoingPacket> queue;
        bool closed = false;
        std::atomic<bool> failed{false};
        std::atomic<int> pending_video{0};

        std::mutex stats_mtx;
        uint64_t win_frames = 0;
        uint64_t win_bytes = 0;
        double sum_latency_ms = 0.0;
        double max_latency_ms = 0.0;
        uint64_t total_frames = 0;
        uint64_t total_bytes = 0;

        void push(OutgoingPacket pkt) {
            {
                std::lock_guard lock(mtx);
                if (closed) return;
                if (pkt.is_video) pending_video.fetch_add(1, std::memory_order_relaxed);
                queue.push_back(std::move(pkt));
            }
            cv.notify_one();
        }
        bool pop(OutgoingPacket& out) {
            std::unique_lock lock(mtx);
            cv.wait(lock, [&] { return closed || !queue.empty(); });
            if (closed || queue.empty()) return false;
            out = std::move(queue.front());
            queue.pop_front();
            return true;
        }
        void close() {
            {
                std::lock_guard lock(mtx);
                closed = true;
                queue.clear();
            }
            cv.notify_all();
        }
    };

    struct BufferPool {
        std::mutex mtx;
        std::vector<std::vector<uint8_t>> free_list;

        std::vector<uint8_t> acquire() {
            std::lock_guard lock(mtx);
            if (!free_list.empty()) {
                auto buf = std::move(free_list.back());
                free_list.pop_back();
                buf.clear();
                return buf;
            }
            std::vector<uint8_t> buf;
            buf.reserve(512 * 1024);
            return buf;
        }

        void release(std::vector<uint8_t> buf) {
            std::lock_guard lock(mtx);
            if (free_list.size() < 4) {
                buf.clear();
                free_list.push_back(std::move(buf));
            }
        }
    };

    BufferPool buffer_pool;
    SendQueue send_queue;
    std::atomic<bool> keyframe_requested{true};
    RateController rate(start_bitrate, max_bitrate);
    uint32_t last_applied_bitrate = start_bitrate;
    std::atomic<uint32_t> ctl_rx{0};          // control packets received from the tablet (telemetry)
    std::atomic<bool> frames_lost{false};     // Wi-Fi: lost frames since the last check
    std::atomic<bool> client_rendering{false}; // Wi-Fi: client reported decoded frames
    const auto session_start = Clock::now();
    std::atomic<int64_t> last_ctl_rx_ms{0};
    auto host_us = [&]() {
        return static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - session_start).count());
    };

    // Wakes the encode loop when the sender drains the queue (backpressure wait).
    std::mutex frame_mtx;
    std::condition_variable frame_cv;

    std::thread control_thread;
    std::thread sender_thread;

    struct SessionThreadGuard {
        std::condition_variable& frame_cv;
        SendQueue& send_queue;
        SOCKET sock;
        std::thread& control_t;
        std::thread& sender_t;
        ~SessionThreadGuard() {
            frame_cv.notify_all();
            send_queue.close();
            if (sock != INVALID_SOCKET) shutdown(sock, SD_BOTH);
            if (sender_t.joinable()) sender_t.join();
            if (control_t.joinable()) control_t.join();
        }
    } thread_guard{frame_cv, send_queue, client.get(), control_thread, sender_thread};

    std::stop_callback stop_cb(st, [&]() {
        frame_cv.notify_all();
        send_queue.failed.store(true, std::memory_order_release);
        send_queue.close();
        shutdown(client.get(), SD_BOTH);
    });

    control_thread = std::thread([&]() {
        std::vector<uint8_t> record;
        auto touch_display = display;
        // Si la tablet se va a mitad de un arrastre, nadie más suelta el botón.
        struct ButtonGuard {
            bool down = false;
            ~ButtonGuard() {
                if (!down) return;
                INPUT up{};
                up.type = INPUT_MOUSE;
                up.mi.dwFlags = MOUSEEVENTF_LEFTUP;
                SendInput(1, &up, sizeof(INPUT));
            }
        } button;
        while (!st.stop_requested() && !send_queue.failed.load(std::memory_order_acquire)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(client.get(), &rfds);
            timeval tv{};
            tv.tv_usec = 250000;
            const int sel = select(0, &rfds, nullptr, nullptr, &tv);
            if (sel == 0) continue;
            if (sel < 0) break;

            // A forged, repeated or altered record ends the session.
            twinscreen::PacketView view;
            if (!channel.recv(client.get(), record, kMaxControlPacket) || !twinscreen::parse_packet(record, view)) {
                break;
            }
            const auto ptype = view.type;
            const auto payload_buf = view.payload;
            const size_t plen = payload_buf.size();

            ctl_rx.fetch_add(1, std::memory_order_relaxed);
            last_ctl_rx_ms.store(
                std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - session_start).count(),
                std::memory_order_relaxed);
            if (ptype == twinscreen::PacketType::RequestKeyFrame) {
                keyframe_requested.store(true, std::memory_order_release);
            } else if (ptype == twinscreen::PacketType::Touch && plen >= 8) {
                const auto touch = twinscreen::decode_touch(payload_buf);
                if (touch.action == 0 || touch.action == 3) refresh_position(touch_display);
                inject_touch_event(touch_display, touch);
                if (touch.action == 0) button.down = true;
                else if (touch.action == 2) button.down = false;
            } else if (ptype == twinscreen::PacketType::Feedback && plen >= 10 && use_udp) {
                const auto fb = twinscreen::decode_feedback(payload_buf);
                if (fb.rendered_frames > 0) client_rendering.store(true, std::memory_order_release);
                if (fb.lost_frames > 0) frames_lost.store(true, std::memory_order_relaxed);
                rate.on_feedback(fb, Clock::now());
            }
        }
        send_queue.failed.store(true, std::memory_order_release);
        send_queue.close();
        frame_cv.notify_all();
    });

    sender_thread = std::thread([&]() {
        MmcssGuard mmcss(L"Pro Audio");
        OutgoingPacket pkt;
        uint32_t next_frame_id = 1;
        int consecutive_udp_errors = 0;
        std::vector<uint8_t> dgram(twinscreen::kUdpHeaderSize + twinscreen::kUdpMaxPayload);
        std::array<uint8_t, twinscreen::kUdpMaxPayload> parity_buf{};
        std::vector<uint8_t> wire(dgram.size() + twinscreen::kUdpOverhead);
        auto send_datagram = [&](size_t len) {
            const size_t sealed = udp_sealer.seal(std::span<const uint8_t>(dgram.data(), len), wire.data());
            if (sealed == 0) return SOCKET_ERROR;
            return sendto(udp_sock.get(), reinterpret_cast<const char*>(wire.data()), static_cast<int>(sealed), 0,
                          reinterpret_cast<const sockaddr*>(&udp_dest), sizeof(udp_dest));
        };

        UdpPacer pacer;

        while (send_queue.pop(pkt)) {
            bool ok = true;
            if (use_udp && pkt.is_video) {
                // Send at 2.2x the current video bitrate (clamped down to 2.5 Mbps so ABR cuts work):
                // pace every 2 datagrams to halve high-priority spin-wait overhead.
                pacer.set_rate_bps(std::clamp(rate.bitrate() * 2.2, 2.5e6, 60e6));
                const uint32_t frame_id = next_frame_id++;
                const uint32_t frame_size = static_cast<uint32_t>(pkt.payload.size());
                const uint16_t frag_count = static_cast<uint16_t>(
                    (frame_size + twinscreen::kUdpMaxPayload - 1) / twinscreen::kUdpMaxPayload);
                parity_buf.fill(0);
                uint16_t in_group = 0;
                uint16_t group_idx = 0;
                size_t unpaced_bytes = 0;

                for (uint16_t frag_idx = 0; frag_idx < frag_count; ++frag_idx) {
                    const size_t offset = static_cast<size_t>(frag_idx) * twinscreen::kUdpMaxPayload;
                    const size_t chunk_len = std::min(twinscreen::kUdpMaxPayload, pkt.payload.size() - offset);
                    const uint8_t* src = pkt.payload.data() + offset;
                    for (size_t b = 0; b < chunk_len; ++b) {
                        parity_buf[b] ^= src[b];
                    }
                    unpaced_bytes += twinscreen::kUdpHeaderSize + chunk_len + twinscreen::kUdpOverhead + 28;
                    if ((frag_idx & 1) == 0 || frag_idx + 1 == frag_count) {
                        pacer.wait_and_account(unpaced_bytes);
                        unpaced_bytes = 0;
                    }
                    const auto uhdr = twinscreen::encode_udp_header(
                        pkt.flags, frame_id, frag_idx, frag_count, frame_size, host_us());
                    std::memcpy(dgram.data(), uhdr.data(), twinscreen::kUdpHeaderSize);
                    std::memcpy(dgram.data() + twinscreen::kUdpHeaderSize, src, chunk_len);
                    const int sent = send_datagram(twinscreen::kUdpHeaderSize + chunk_len);
                    if (sent == SOCKET_ERROR) {
                        const int werr = WSAGetLastError();
                        if ((werr == WSAENETUNREACH || werr == WSAENETDOWN || werr == WSAEHOSTUNREACH) &&
                            ++consecutive_udp_errors > 30) {
                            ok = false;
                            break;
                        }
                    } else {
                        consecutive_udp_errors = 0;
                    }

                    ++in_group;
                    if (in_group == twinscreen::kFecGroupSize || frag_idx + 1 == frag_count) {
                        pacer.wait_and_account(twinscreen::kUdpHeaderSize + twinscreen::kUdpMaxPayload +
                                               twinscreen::kUdpOverhead + 28);
                        const auto phdr = twinscreen::encode_udp_header(
                            static_cast<uint8_t>(pkt.flags | twinscreen::kFrameFlagFecParity),
                            frame_id, group_idx, frag_count, frame_size, host_us());
                        std::memcpy(dgram.data(), phdr.data(), twinscreen::kUdpHeaderSize);
                        std::memcpy(dgram.data() + twinscreen::kUdpHeaderSize, parity_buf.data(),
                                    twinscreen::kUdpMaxPayload);
                        send_datagram(twinscreen::kUdpHeaderSize + twinscreen::kUdpMaxPayload);
                        parity_buf.fill(0);
                        in_group = 0;
                        ++group_idx;
                    }
                }
            } else {
                ok = channel.send(client.get(), pkt.header, pkt.payload);
            }

            if (pkt.is_video) {
                const int prev_pending = send_queue.pending_video.fetch_sub(1, std::memory_order_relaxed);
                if (prev_pending >= 2) {
                    std::lock_guard lock(frame_mtx);
                    frame_cv.notify_one();
                }
            }
            const size_t sent_bytes = pkt.payload.size();
            const bool was_video = pkt.is_video;
            const auto cap_at = pkt.captured_at;
            if (was_video) {
                buffer_pool.release(std::move(pkt.payload));
            }
            if (!ok) {
                send_queue.failed.store(true, std::memory_order_release);
                frame_cv.notify_all();
                break;
            }
            if (was_video) {
                const double lat = std::chrono::duration<double, std::milli>(Clock::now() - cap_at).count();
                std::lock_guard slock(send_queue.stats_mtx);
                ++send_queue.win_frames;
                send_queue.win_bytes += sent_bytes;
                send_queue.sum_latency_ms += lat;
                send_queue.max_latency_ms = std::max(send_queue.max_latency_ms, lat);
                ++send_queue.total_frames;
                send_queue.total_bytes += sent_bytes;
            }
        }
    });

    // 4. Capture -> encode on this thread, in order (like run_bench). Desktop Duplication and AMF
    //    share the D3D11 device: a capture thread blocked in AcquireNextFrame stalls AMF
    //    (measured: encode 4 ms in order vs ~60 ms with a separate capture thread).
    rate.arm(Clock::now() + std::chrono::seconds(2)); // grace period before the first report
    MmcssGuard mmcss(L"Capture");
    twinscreen::FrameScheduler sched(cfg.fps);
    const auto start_time = Clock::now();
    auto last_tcp_send = start_time;
    auto last_idr = start_time - std::chrono::seconds(10);

    twinscreen::keep_previous_log(app_data_dir() / "stats.log");
    std::ofstream stats_log(app_data_dir() / "stats.log", std::ios::trunc);
    stats_log << std::format("encoder={} {}x{} @ {}fps {:.1f}Mbps transport={}\n",
                             pipeline.encoder->name(), pipeline.width, pipeline.height, cfg.fps,
                             cfg.bitrate_bps / 1e6, use_udp ? "UDP" : "TCP");
    stats_log.flush();

    StageStats s;
    auto stat_window_start = start_time;
    constexpr int kMaxPendingVideo = 2;

    while (!st.stop_requested() && !send_queue.failed.load(std::memory_order_acquire)) {
        const auto t0 = Clock::now();
        bool is_new_frame = false;
        if (!pipeline.capture.acquire_frame(sched.acquire_timeout_ms(t0), is_new_frame)) {
            if (pipeline.capture.needs_reinit()) {
                send_queue.failed.store(true, std::memory_order_release);
                break;
            }
            // No frame captured yet: still keep the TCP link alive (the app times out reads).
            const auto now = Clock::now();
            if (now - last_tcp_send >= std::chrono::seconds(2)) {
                send_queue.push(OutgoingPacket{
                    .header = twinscreen::encode_header(twinscreen::PacketType::Ping, 0, 0),
                });
                last_tcp_send = now;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        const Clock::time_point t1 = Clock::now();
        if (is_new_frame) sched.mark_dirty(t1);
        if (frames_lost.exchange(false, std::memory_order_relaxed)) {
            sched.refine(t1);
            // El informe cubre los últimos 250 ms: si ya salió un cuadro completo, habla de una pérdida anterior.
            if (t1 - last_idr > std::chrono::milliseconds(600)) keyframe_requested.store(true, std::memory_order_release);
        }

        // Adaptive bitrate (Wi-Fi): apply what RateController decided, and close silent dead UDP peers.
        if (use_udp) {
            rate.on_tick(t1);
            const uint32_t target_bps = rate.bitrate();
            if (target_bps != last_applied_bitrate) {
                pipeline.encoder->set_bitrate(target_bps);
                last_applied_bitrate = target_bps;
            }
            const int64_t now_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(t1 - session_start).count();
            const int64_t last_ctl = last_ctl_rx_ms.load(std::memory_order_relaxed);
            if (now_ms > 10000 && now_ms - last_ctl > 10000) {
                std::cout << "[host] UDP client silent for >10s; closing session.\n";
                break;
            }
        }

        bool force_idr = false;
        const auto idr_gap = use_udp ? std::chrono::milliseconds(400) : std::chrono::milliseconds(200);
        if (keyframe_requested.load(std::memory_order_acquire) && t1 - last_idr >= idr_gap) {
            force_idr = true;
        }
        if (use_udp && !client_rendering.load(std::memory_order_acquire) &&
            t1 - last_idr >= std::chrono::milliseconds(1000)) {
            force_idr = true;
        }

        if (sched.should_encode(t1, force_idr)) {
            if (send_queue.pending_video.load(std::memory_order_relaxed) >= kMaxPendingVideo && !force_idr) {
                ++s.skipped_backpressure;
                std::unique_lock lock(frame_mtx);
                frame_cv.wait_for(lock, std::chrono::milliseconds(4), [&] {
                    return st.stop_requested() ||
                           send_queue.failed.load(std::memory_order_acquire) ||
                           send_queue.pending_video.load(std::memory_order_relaxed) < kMaxPendingVideo;
                });
            } else {
                ID3D11Texture2D* frame_tex = nullptr;
                pipeline.capture.acquire_read_slot(frame_tex);
                struct SlotLease {
                    twinscreen::DxgiCapture& cap;
                    ~SlotLease() { cap.release_read_slot(); }
                } slot_lease{pipeline.capture};

                bool produced = false;
                if (ID3D11Texture2D* input = pipeline.encoder_input(frame_tex)) {
                    const auto t2 = Clock::now();
                    const int64_t pts_100ns =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - start_time).count() / 100;
                    bool is_idr = false;
                    auto access_unit = buffer_pool.acquire();
                    // Consume the request before encoding: a request that arrives during encode()
                    // stays set instead of being wiped by the store(false) afterwards.
                    if (force_idr) keyframe_requested.store(false, std::memory_order_release);
                    const bool got = pipeline.encoder->encode(
                        input, pts_100ns, force_idr, access_unit, is_idr);
                    const auto t3 = Clock::now();
                    if (got && !access_unit.empty()) {
                        produced = true;
                        if (force_idr) last_idr = t3;
                        if (force_idr && !is_idr) {
                            keyframe_requested.store(true, std::memory_order_release); // retry
                        }
                        const double enc_ms = std::chrono::duration<double, std::milli>(t3 - t2).count();
                        s.sum_conv += std::chrono::duration<double, std::milli>(t2 - t1).count();
                        s.sum_enc += enc_ms;
                        s.max_enc = std::max(s.max_enc, enc_ms);
                        ++s.encodes;
                        s.idr += is_idr ? 1 : 0;
                        sched.on_encoded(t1);

                        const uint8_t flags = is_idr ? twinscreen::kFrameFlagKeyFrame : 0;
                        OutgoingPacket pkt;
                        pkt.header = twinscreen::encode_header(
                            twinscreen::PacketType::VideoFrame, static_cast<uint32_t>(access_unit.size()), flags);
                        pkt.payload = std::move(access_unit);
                        pkt.flags = flags;
                        pkt.is_video = true;
                        pkt.captured_at = t1;
                        send_queue.push(std::move(pkt));
                        if (!use_udp) last_tcp_send = t3;
                    } else {
                        buffer_pool.release(std::move(access_unit));
                        if (force_idr) keyframe_requested.store(true, std::memory_order_release);
                    }
                }
                if (!produced) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            }
        }

        if (t1 - last_tcp_send >= std::chrono::seconds(2)) {
            send_queue.push(OutgoingPacket{
                .header = twinscreen::encode_header(twinscreen::PacketType::Ping, 0, 0),
            });
            last_tcp_send = t1;
        }

        const auto t_now = Clock::now();
        const double stat_elapsed = std::chrono::duration<double>(t_now - stat_window_start).count();
        if (stat_elapsed >= 1.0) {
            uint64_t win_frames = 0, win_bytes = 0;
            double sum_lat = 0.0, max_lat = 0.0;
            {
                std::lock_guard slock(send_queue.stats_mtx);
                win_frames = send_queue.win_frames;
                win_bytes = send_queue.win_bytes;
                sum_lat = send_queue.sum_latency_ms;
                max_lat = send_queue.max_latency_ms;
                send_queue.win_frames = 0;
                send_queue.win_bytes = 0;
                send_queue.sum_latency_ms = 0.0;
                send_queue.max_latency_ms = 0.0;
            }
            const uint64_t enc = std::max<uint64_t>(1, s.encodes);
            const auto line = std::format(
                "[stats] {:.1f} fps | {:.2f} Mbps | conv={:.1f}ms enc={:.1f}ms (max {:.1f}) | "
                "capture->sent={:.1f}ms (max {:.1f}) | idr={} skip={} | {}{}",
                win_frames / stat_elapsed, (win_bytes * 8.0) / (stat_elapsed * 1e6),
                s.sum_conv / enc, s.sum_enc / enc, s.max_enc,
                win_frames ? sum_lat / win_frames : 0.0, max_lat,
                s.idr, s.skipped_backpressure, use_udp ? "UDP" : "TCP",
                use_udp ? std::format(" | target={:.1f}Mbps net_queue={}ms ctl_rx={}", rate.bitrate() / 1e6,
                                      rate.queue_delay(), ctl_rx.exchange(0))
                        : std::string{});
            std::cout << line << "\n";
            sink.update([&](LiveStats& ls) {
                ls.fps = win_frames / stat_elapsed;
                ls.mbps = (win_bytes * 8.0) / (stat_elapsed * 1e6);
                ls.enc_ms = s.sum_enc / enc;
                ls.latency_ms = win_frames ? sum_lat / win_frames : 0.0;
                ls.target_bps = use_udp ? rate.bitrate() : cfg.bitrate_bps;
                ls.net_queue_ms = use_udp ? rate.queue_delay() : 0;
                ls.skipped = s.skipped_backpressure;
                ++ls.sample_id;
            });
            stats_log << line << "\n";
            stats_log.flush();
            stat_window_start = t_now;
            s.reset();
        }
    }

    send_queue.close();
    shutdown(client.get(), SD_BOTH);
    if (sender_thread.joinable()) sender_thread.join();
    if (control_thread.joinable()) control_thread.join();

    sink.update([](LiveStats& ls) {
        ls.state = LiveStats::State::Waiting;
        ls.fps = ls.mbps = ls.enc_ms = ls.latency_ms = 0;
        ls.net_queue_ms = 0;
        ++ls.sample_id;
    });
    std::cout << std::format("[host] Client disconnected (sent {} frames, {:.2f} MB)\n",
                             send_queue.total_frames, send_queue.total_bytes / (1024.0 * 1024.0));
}

} // namespace

void apply_process_tuning() {
    disable_power_throttling();
    timeBeginPeriod(1); // released at process exit
}

struct HostServer::Impl {
    mutable std::mutex mtx;   // guards cfg + stats
    HostConfig cfg;
    LiveStats stats;
    std::jthread thread;

    void run(std::stop_token st, UniqueSocket server, uint16_t adv_w, uint16_t adv_h);
};

HostServer::HostServer() : impl_(std::make_unique<Impl>()) {}

HostServer::~HostServer() {
    stop();
}

bool HostServer::running() const {
    std::lock_guard lock(impl_->mtx);
    return impl_->stats.state != LiveStats::State::Stopped;
}

void HostServer::update_config(const HostConfig& cfg) {
    std::lock_guard lock(impl_->mtx);
    impl_->cfg = cfg;
}

LiveStats HostServer::stats() const {
    std::lock_guard lock(impl_->mtx);
    return impl_->stats;
}

void HostServer::wait() {
    if (impl_->thread.joinable()) impl_->thread.join();
}

void HostServer::stop() {
    if (impl_->thread.joinable()) {
        impl_->thread.request_stop();
        impl_->thread.join();
    }
    std::lock_guard lock(impl_->mtx);
    impl_->stats = LiveStats{};
}

bool HostServer::start(const HostConfig& cfg, std::string& err) {
    stop();
    // Winsock is reference counted: this keeps it alive for the whole process after the first start.
    static WinsockGuard wsa;

    const auto displays = enumerate_displays();
    print_displays(displays);
    const auto selected = pick_best_display(displays, cfg.requested_display, cfg.requested_display_id);
    VirtualDisplayStatus off; // turned off until a tablet connects
    if (cfg.manages_display()) off = query_virtual_display();
    const bool waits_off = off.driver_present && !off.active;
    if (!selected && !waits_off) {
        err = "No se encontro la pantalla elegida.";
        return false;
    }
    if (std::all_of(cfg.key.begin(), cfg.key.end(), [](uint8_t b) { return b == 0; })) {
        err = "Falta la clave de emparejamiento.";
        return false;
    }
    const bool may_stream = !waits_off && (selected->is_virtual || cfg.display_chosen());
    if (!may_stream && !waits_off) {
        std::cout << "[host] " << kNoDisplayAlert << "\n";
    }

    UniqueSocket server(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!server) {
        err = "No se pudo crear el socket TCP.";
        return false;
    }
    const BOOL exclusive = TRUE;
    setsockopt(server.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
               reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(cfg.port);
    bind_addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(server.get(), reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
        err = std::format("El puerto TCP {} está ocupado (¿otro SideGlass o TwinScreen abierto?).", cfg.port);
        return false;
    }
    if (listen(server.get(), 4) != 0) {
        err = "listen() fallo.";
        return false;
    }

    {
        std::lock_guard lock(impl_->mtx);
        impl_->cfg = cfg;
        impl_->stats = LiveStats{};
        impl_->stats.state = LiveStats::State::Waiting;
        if (may_stream) {
            impl_->stats.display = std::format("{} {}x{}", selected->device_name, selected->width, selected->height);
        }
    }
    const uint16_t adv_w = cfg.width ? cfg.width : (waits_off ? off.current.width : selected->width);
    const uint16_t adv_h = cfg.height ? cfg.height : (waits_off ? off.current.height : selected->height);
    impl_->thread = std::jthread([this, srv = std::move(server), adv_w, adv_h](std::stop_token st) mutable {
        impl_->run(st, std::move(srv), adv_w, adv_h);
    });
    return true;
}

void HostServer::Impl::run(std::stop_token st, UniqueSocket server, uint16_t adv_w, uint16_t adv_h) {
    ComGuard com;
    HostConfig start_cfg;
    {
        std::lock_guard lock(mtx);
        start_cfg = cfg;
    }
    DiscoveryBeacon beacon({
        .hostname = get_local_hostname(),
        .stream_port = start_cfg.port,
        .discovery_port = start_cfg.discovery_port,
        .width = adv_w,
        .height = adv_h,
        .fps = start_cfg.fps,
        .key_id = twinscreen::hex(twinscreen::key_id(start_cfg.key)),
    });
    std::cout << std::format(
        "[host] SideGlass listening on TCP :{} ({}x{} @ {}fps, max {:.1f} Mbps). Waiting for the tablet...\n",
        start_cfg.port, adv_w, adv_h, start_cfg.fps, start_cfg.bitrate_bps / 1e6);

    StatsSink sink{mtx, stats};

    // Handshakes run on their own short-lived threads, so an unpaired device that connects and stays
    // silent cannot block the paired tablet. Only authenticated clients reach the session thread.
    std::mutex ready_mtx;
    std::condition_variable_any ready_cv;
    std::optional<PairedClient> ready;

    std::jthread session_thread([&](std::stop_token session_st) {
        ComGuard session_com;
        // Margen para que la tablet se conecte al abrir, o vuelva tras un corte, sin apagar y prender el monitor.
        constexpr auto kDisplayOffAfter = std::chrono::seconds(10);
        auto idle_since = Clock::now();
        bool idle_checked = false;
        bool parked = false;
        auto swept = Clock::now();
        while (!session_st.stop_requested()) {
            PairedClient paired;
            bool connected = false;
            {
                std::unique_lock lock(ready_mtx);
                connected = ready_cv.wait_for(lock, session_st, std::chrono::milliseconds(parked ? 50 : 1000), [&] { return ready.has_value(); });
                if (connected) {
                    paired = std::move(*ready);
                    ready.reset();
                }
            }
            if (!connected) {
                if (session_st.stop_requested()) break;
                if (parked) {
                    bool still = false;
                    {
                        std::lock_guard lock(mtx);
                        still = cfg.manages_display();
                    }
                    if (!still) { // se destildó «Pausar el monitor virtual» o se eligió otra pantalla
                        std::string on_err;
                        if (!twinscreen::turn_on_virtual_display(on_err)) std::cerr << "[host] " << on_err << "\n";
                        parked = false;
                        continue;
                    }
                    twinscreen::hold_cursor();
                    if (Clock::now() - swept < std::chrono::seconds(1)) continue;
                    swept = Clock::now();
                    twinscreen::sweep_parked_windows();
                }
                if (idle_checked || Clock::now() - idle_since < kDisplayOffAfter) continue;
                bool manages = false;
                {
                    std::lock_guard lock(mtx);
                    manages = cfg.manages_display();
                }
                if (!manages) continue;
                idle_checked = true;
                std::string off_err;
                if (!twinscreen::query_virtual_display().active && !twinscreen::query_virtual_display().parked) continue;
                parked = twinscreen::park_virtual_display(off_err);
                if (parked) std::cout << "[host] Sin tablet: monitor virtual fuera de alcance.\n";
                else if (twinscreen::turn_off_virtual_display(off_err)) std::cout << "[host] Sin tablet: monitor virtual apagado.\n";
                else std::cout << "[host] " << off_err << "\n";
                continue;
            }
            struct IdleAgain { // however the session ends, the wait starts over
                Clock::time_point& since;
                bool& checked;
                ~IdleAgain() {
                    since = Clock::now();
                    checked = false;
                }
            } idle_again{idle_since, idle_checked};
            parked = false;
            // The configuration may have changed (GUI) and displays may have been added or re-arranged
            // since start-up (e.g. the virtual monitor was just extended): resolve both per session.
            HostConfig session_cfg;
            {
                std::lock_guard lock(mtx);
                session_cfg = cfg;
            }
            if (session_cfg.manages_display()) {
                std::string on_err;
                if (!twinscreen::turn_on_virtual_display(on_err)) std::cerr << "[host] " << on_err << "\n";
            } else {
                twinscreen::release_cursor();
            }
            const auto now_sel = pick_best_display(enumerate_displays(), session_cfg.requested_display,
                                                   session_cfg.requested_display_id);
            if (!now_sel) {
                std::cerr << "[host] Display not found; closing the session.\n";
                continue;
            }
            // Un monitor físico solo se transmite si el usuario lo eligió.
            if (!now_sel->is_virtual && !session_cfg.display_chosen()) {
                raise_alert(sink, kNoDisplayAlert);
                continue;
            }
            session_cfg.selected_display_index = now_sel->index;
            ensure_sdr_if_virtual(*now_sel, session_cfg);
            std::cout << std::format("[host] Streaming display [{}] {} {}x{}{}\n", now_sel->index,
                                     now_sel->device_name, now_sel->width, now_sel->height,
                                     now_sel->is_virtual ? " [VIRTUAL]" : "");
            try {
                serve_client(std::move(paired.socket), paired.addr, paired.keys, session_cfg, *now_sel, st, sink);
            } catch (const std::exception& ex) {
                std::cerr << "[host] Session error: " << ex.what() << "\n";
            }
            sink.update([](LiveStats& ls) { ls.state = LiveStats::State::Waiting; });
        }
    });

    struct Handshake {
        uint32_t ip = 0;
        std::shared_ptr<std::atomic<bool>> done;
        std::jthread thread;
    };
    std::vector<Handshake> handshakes;

    while (!st.stop_requested()) {
        std::erase_if(handshakes, [](const Handshake& h) { return h.done->load(); });
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(server.get(), &read_fds);
        timeval tv{};
        tv.tv_usec = 250000;
        if (select(0, &read_fds, nullptr, nullptr, &tv) <= 0) {
            continue;
        }
        sockaddr_in client_addr{};
        int addr_len = sizeof(client_addr);
        UniqueSocket client(accept(server.get(), reinterpret_cast<sockaddr*>(&client_addr), &addr_len));
        if (!client) {
            continue;
        }
        const uint32_t ip = client_addr.sin_addr.s_addr;
        if (std::count_if(handshakes.begin(), handshakes.end(),
                          [ip](const Handshake& h) { return h.ip == ip; }) >= kMaxHandshakesPerIp) {
            continue; // closes the socket
        }
        // Full: drop a pending one instead of the newcomer, which may be the paired tablet.
        if (handshakes.size() >= kMaxHandshakes) {
            std::vector<uint32_t> pending;
            for (const auto& h : handshakes) pending.push_back(h.ip);
            // erase() cancels and joins that thread.
            handshakes.erase(handshakes.begin() + static_cast<std::ptrdiff_t>(handshake_to_drop(pending)));
        }
        Key key;
        {
            std::lock_guard lock(mtx);
            key = cfg.key;
        }
        auto done = std::make_shared<std::atomic<bool>>(false);
        handshakes.push_back(Handshake{ip, done, std::jthread(
            [&, done, key, client_addr, sock = std::move(client)](std::stop_token cancel) mutable {
                char ip_buf[INET_ADDRSTRLEN]{};
                inet_ntop(AF_INET, &client_addr.sin_addr, ip_buf, sizeof(ip_buf));
                PairedClient paired;
                uint16_t version = 0;
                const auto result = twinscreen::server_handshake(sock.get(), key, kHandshakeTimeout,
                                                                 paired.keys, &version, cancel);
                if (result == twinscreen::HandshakeResult::Ok) {
                    std::cout << std::format("[host] Paired tablet connected from {}\n", ip_buf);
                    paired.socket = std::move(sock);
                    paired.addr = client_addr;
                    {
                        std::lock_guard lock(ready_mtx);
                        ready = std::move(paired);
                    }
                    ready_cv.notify_all();
                } else {
                    const std::string alert = twinscreen::handshake_alert(result, ip_buf, version);
                    if (!alert.empty()) raise_alert(sink, alert);
                }
                done->store(true);
            })});
    }
    handshakes.clear(); // joins them: each one ends within its own deadline
    session_thread.request_stop();
    session_thread.join();
    std::cout << "[host] Server stopped.\n";
}

} // namespace twinscreen

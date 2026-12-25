#include "pipeline.hpp"

#include "frame_scheduler.hpp"
#include "logic.hpp"
#include "session_guards.hpp"

#include <chrono>
#include <format>
#include <fstream>
#include <iostream>
#include <thread>
#include <vector>

namespace twinscreen {

bool Pipeline::init(const HostConfig& cfg, const ClientHello& hello, bool intra_refresh,
          uint32_t bitrate_bps, VideoCodec codec, std::string& err) {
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
        ClientHello limits = hello;
        if (limits.max_width == 0 || limits.max_height == 0) {
            limits.max_width = 1920;
            limits.max_height = 1088;
            limits.max_blocks_per_frame = 8160;
        }
        const auto fit = fit_stream_size(capture.width(), capture.height(), limits);
        width = fit.width;
        height = fit.height;
    }
    const bool native_size = width == capture.width() && height == capture.height();
    encoder = create_video_encoder(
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

ID3D11Texture2D* Pipeline::encoder_input(ID3D11Texture2D* frame_tex) {
    if (!frame_tex) return nullptr;
    if (encoder->wants_bgra()) {
        return frame_tex;
    }
    return converter.convert(frame_tex) ? converter.nv12_texture() : nullptr;
}

void ensure_sdr_if_virtual(const DisplayInfo& d, const HostConfig& cfg) {
    if (!d.is_virtual || !d.is_hdr) return;
    if (cfg.keep_hdr) {
        std::cout << "[host] WARNING: virtual display is in HDR mode (--keep-hdr): colours will look washed out.\n";
        return;
    }
    if (disable_advanced_color(d)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // let the mode change settle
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
    ClientHello no_limits{};
    no_limits.max_width = 8192;
    no_limits.max_height = 8192; // bench: native size unless --width/--height
    if (!p.init(bcfg, no_limits, intra, cfg.bitrate_bps,
                hevc ? VideoCodec::Hevc : VideoCodec::H264, err)) {
        std::cerr << "[bench] " << err << "\n";
        return 1;
    }
    MmcssGuard mmcss(L"Capture");
    FrameScheduler sched(cfg.fps);
    std::ofstream dump;
    if (!dump_path.empty()) dump.open(dump_path, std::ios::binary | std::ios::trunc);
    std::vector<uint8_t> au;
    StageStats s;
    auto window = std::chrono::steady_clock::now();
    const auto end = window + std::chrono::seconds(seconds);
    const auto t_start = window;
    bool first = true;
    while (std::chrono::steady_clock::now() < end) {
        const auto t0 = std::chrono::steady_clock::now();
        bool is_new = false;
        if (raw && !first) {
            is_new = true;
        } else if (!p.capture.acquire_frame(sched.acquire_timeout_ms(t0), is_new)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        const auto t1 = std::chrono::steady_clock::now();
        ++s.captures;
        s.sum_cap += std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (is_new) sched.mark_dirty(t1);
        if (!raw && !sched.should_encode(t1, first)) continue;
        ID3D11Texture2D* input = p.encoder_input(p.capture.frame_texture());
        if (!input) continue;
        const auto t2 = std::chrono::steady_clock::now();
        bool idr = false;
        const int64_t pts = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t_start).count() / 100;
        if (!p.encoder->encode(input, pts, first, au, idr)) continue;
        if (dump) dump.write(reinterpret_cast<const char*>(au.data()), static_cast<std::streamsize>(au.size()));
        const auto t3 = std::chrono::steady_clock::now();
        first = false;
        sched.on_encoded(t1);
        s.on_encoded(std::chrono::duration<double, std::milli>(t2 - t1).count(),
                     std::chrono::duration<double, std::milli>(t3 - t2).count(), idr);
        s.bytes += au.size();
        if (t3 - window >= std::chrono::seconds(1)) {
            const double el = std::chrono::duration<double>(t3 - window).count();
            std::cout << std::format(
                "[bench] {:.1f} enc/s | {:.2f} Mbps | conv={:.2f}ms enc={:.2f}ms (max {:.2f}) | idr={}\n",
                s.encodes / el, s.bytes * 8.0 / el / 1e6, s.conv_ms(), s.enc_ms(), s.max_enc, s.idr);
            s.reset();
            window = t3;
        }
    }
    return 0;
}

} // namespace twinscreen

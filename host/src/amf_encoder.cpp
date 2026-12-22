// Native AMD AMF H.264 / HEVC encoder (VCN). Mirrors Sunshine's ultra-low-latency tuning:
// usage=ultra-low-latency, latency-constrained VBR, 1-frame VBV, no B-frames, 1 reference frame,
// IDR only on demand, synchronous QueryOutput (async_depth=1).
#include "amf_encoder.hpp"

#include <core/Factory.h>
#include <components/ColorSpace.h>
#include <components/VideoEncoderVCE.h>
#include <components/VideoEncoderHEVC.h>

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <iostream>
#include <thread>

namespace twinscreen {

namespace {

class AmfRuntime {
public:
    static AmfRuntime& instance() {
        static AmfRuntime rt;
        return rt;
    }
    amf::AMFFactory* factory() const noexcept { return factory_; }
    uint64_t version() const noexcept { return version_; }

private:
    AmfRuntime() {
        dll_ = LoadLibraryW(AMF_DLL_NAME);
        if (!dll_) return;
        auto query_version = reinterpret_cast<AMFQueryVersion_Fn>(
            GetProcAddress(dll_, AMF_QUERY_VERSION_FUNCTION_NAME));
        auto init = reinterpret_cast<AMFInit_Fn>(GetProcAddress(dll_, AMF_INIT_FUNCTION_NAME));
        if (!query_version || !init) return;
        amf_uint64 runtime_version = 0;
        if (query_version(&runtime_version) != AMF_OK) return;
        version_ = runtime_version;
        const amf_uint64 requested = runtime_version < AMF_FULL_VERSION ? runtime_version : AMF_FULL_VERSION;
        if (init(requested, &factory_) != AMF_OK) {
            factory_ = nullptr;
        }
    }
    HMODULE dll_ = nullptr;
    amf::AMFFactory* factory_ = nullptr;
    uint64_t version_ = 0;
};

std::string amf_err(const char* what, AMF_RESULT r) {
    return std::format("{} failed (AMF_RESULT={})", what, static_cast<int>(r));
}

} // namespace

AmfH264Encoder::~AmfH264Encoder() {
    surface_cache_.clear();
    if (encoder_) {
        encoder_->Terminate();
        encoder_ = nullptr;
    }
    if (context_) {
        context_->Terminate();
        context_ = nullptr;
    }
}

bool AmfH264Encoder::init(ID3D11Device* device, const EncoderConfig& cfg, bool bgra_input, std::string& error_out) {
    if (cfg.fps == 0 || cfg.width == 0 || cfg.height == 0) {
        error_out = "Invalid encoder dimensions or FPS";
        return false;
    }
    cfg_ = cfg;
    auto& rt = AmfRuntime::instance();
    if (!rt.factory()) {
        error_out = "AMD AMF runtime (amfrt64.dll) not available";
        return false;
    }

    AMF_RESULT r = rt.factory()->CreateContext(&context_);
    if (r != AMF_OK) {
        error_out = amf_err("CreateContext", r);
        return false;
    }
    r = context_->InitDX11(device, amf::AMF_DX11_1);
    if (r != AMF_OK) {
        r = context_->InitDX11(device, amf::AMF_DX11_0);
    }
    if (r != AMF_OK) {
        error_out = amf_err("InitDX11", r);
        return false;
    }

    const bool is_hevc = (cfg.codec == VideoCodec::Hevc);
    r = rt.factory()->CreateComponent(
        context_, is_hevc ? AMFVideoEncoder_HEVC : AMFVideoEncoderVCE_AVC, &encoder_);
    if (r != AMF_OK) {
        error_out = amf_err(is_hevc ? "CreateComponent(HEVC)" : "CreateComponent(AVC)", r);
        return false;
    }

    const amf_int64 vbv = static_cast<amf_int64>(cfg.bitrate_bps) / cfg.fps;

    if (is_hevc) {
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_USAGE,
                              static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_PROFILE,
                              static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET,
                              static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_BALANCED));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true);
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_NUM_REFRAMES, static_cast<amf_int64>(1));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, AMFConstructSize(cfg.width, cfg.height));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, AMFConstructRate(cfg.fps, 1));

        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD,
                              static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_LATENCY_CONSTRAINED_VBR));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, static_cast<amf_int64>(cfg.bitrate_bps));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, static_cast<amf_int64>(cfg.bitrate_bps));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, vbv);
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_INITIAL_VBV_BUFFER_FULLNESS, static_cast<amf_int64>(64));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE, false);
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_ENFORCE_HRD, false);
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_ENABLE_VBAQ, true);

        if (cfg.intra_refresh) {
            const amf_int64 total_ctbs = ((cfg.width + 63) / 64) * ((cfg.height + 63) / 64);
            const amf_int64 frames = std::max<amf_int64>(1, cfg.fps / 2);
            intra_refresh_active_ = encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_INTRA_REFRESH_NUM_CTBS_PER_SLOT,
                                                          (total_ctbs + frames - 1) / frames) == AMF_OK;
            encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, static_cast<amf_int64>(0));
            encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR, static_cast<amf_int64>(0));
        } else {
            encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, static_cast<amf_int64>(cfg.fps) * 10);
            encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR, static_cast<amf_int64>(1));
        }
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE,
                              static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_DE_BLOCKING_FILTER_DISABLE, false);

        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PROFILE,
                              static_cast<amf_int64>(bgra_input ? AMF_VIDEO_CONVERTER_COLOR_PROFILE_FULL_709
                                                                : AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_INPUT_TRANSFER_CHARACTERISTIC,
                              static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PRIMARIES,
                              static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT709));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE,
                              static_cast<amf_int64>(AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC,
                              static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES,
                              static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT709));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_FULL_RANGE_COLOR, false);
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT, static_cast<amf_int64>(100));
    } else {
        // USAGE must go first: it resets every other property to the preset defaults.
        encoder_->SetProperty(AMF_VIDEO_ENCODER_USAGE, static_cast<amf_int64>(AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_PROFILE, static_cast<amf_int64>(AMF_VIDEO_ENCODER_PROFILE_HIGH));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_PROFILE_LEVEL, static_cast<amf_int64>(51));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_QUALITY_PRESET, static_cast<amf_int64>(AMF_VIDEO_ENCODER_QUALITY_PRESET_BALANCED));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
        encoder_->SetProperty(AMF_VIDEO_ENCODER_B_PIC_PATTERN, static_cast<amf_int64>(0));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_MAX_NUM_REFRAMES, static_cast<amf_int64>(1));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_FRAMESIZE, AMFConstructSize(cfg.width, cfg.height));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_FRAMERATE, AMFConstructRate(cfg.fps, 1));

        encoder_->SetProperty(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD,
                              static_cast<amf_int64>(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_LATENCY_CONSTRAINED_VBR));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, static_cast<amf_int64>(cfg.bitrate_bps));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_PEAK_BITRATE, static_cast<amf_int64>(cfg.bitrate_bps));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, vbv);
        encoder_->SetProperty(AMF_VIDEO_ENCODER_INITIAL_VBV_BUFFER_FULLNESS, static_cast<amf_int64>(64));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
        encoder_->SetProperty(AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE, false);
        encoder_->SetProperty(AMF_VIDEO_ENCODER_ENFORCE_HRD, false);
        encoder_->SetProperty(AMF_VIDEO_ENCODER_ENABLE_VBAQ, true);

        if (cfg.intra_refresh) {
            const amf_int64 total_mbs = ((cfg.width + 15) / 16) * ((cfg.height + 15) / 16);
            const amf_int64 frames = std::max<amf_int64>(1, cfg.fps / 2);
            intra_refresh_active_ = encoder_->SetProperty(AMF_VIDEO_ENCODER_INTRA_REFRESH_NUM_MBS_PER_SLOT,
                                                          (total_mbs + frames - 1) / frames) == AMF_OK;
            encoder_->SetProperty(AMF_VIDEO_ENCODER_IDR_PERIOD, static_cast<amf_int64>(0));
        } else {
            encoder_->SetProperty(AMF_VIDEO_ENCODER_IDR_PERIOD, static_cast<amf_int64>(cfg.fps) * 10);
        }
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEADER_INSERTION_SPACING, static_cast<amf_int64>(0));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_DE_BLOCKING_FILTER, true);

        encoder_->SetProperty(AMF_VIDEO_ENCODER_INPUT_COLOR_PROFILE,
                              static_cast<amf_int64>(bgra_input ? AMF_VIDEO_CONVERTER_COLOR_PROFILE_FULL_709
                                                                : AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_INPUT_TRANSFER_CHARACTERISTIC, static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_INPUT_COLOR_PRIMARIES, static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT709));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE, static_cast<amf_int64>(AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_TRANSFER_CHARACTERISTIC, static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PRIMARIES, static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT709));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_FULL_RANGE_COLOR, false);
        encoder_->SetProperty(AMF_VIDEO_ENCODER_QUERY_TIMEOUT, static_cast<amf_int64>(100));
    }

    input_format_ = bgra_input ? amf::AMF_SURFACE_BGRA : amf::AMF_SURFACE_NV12;
    r = encoder_->Init(input_format_, cfg.width, cfg.height);
    if (r != AMF_OK) {
        error_out = amf_err(bgra_input ? "Encoder Init(BGRA)" : "Encoder Init(NV12)", r);
        return false;
    }

    name_ = std::format("AMD AMF {} {}{} (runtime {}.{}.{})",
                        is_hevc ? "HEVC" : "H.264",
                        bgra_input ? "BGRA" : "NV12",
                        cfg.intra_refresh ? " +intra-refresh" : "",
                        AMF_GET_MAJOR_VERSION(rt.version()),
                        AMF_GET_MINOR_VERSION(rt.version()),
                        AMF_GET_SUBMINOR_VERSION(rt.version()));
    return true;
}

bool AmfH264Encoder::encode(ID3D11Texture2D* input, int64_t pts_100ns, bool force_idr,
                            std::vector<uint8_t>& out, bool& is_idr) {
    out.clear();
    is_idr = false;
    if (!encoder_ || !input) return false;

    const bool need_idr = force_idr || force_next_idr_;

    amf::AMFSurfacePtr surface;
    if (!need_idr) {
        for (const auto& entry : surface_cache_) {
            if (entry.first == input) {
                surface = entry.second;
                break;
            }
        }
    }
    AMF_RESULT r = AMF_OK;
    if (!surface) {
        r = context_->CreateSurfaceFromDX11Native(input, &surface, nullptr);
        if (r != AMF_OK) return false;
        if (!need_idr && surface_cache_.size() < 4) {
            surface_cache_.emplace_back(input, surface);
        }
    }
    surface->SetPts(pts_100ns);
    surface->SetDuration(10'000'000LL / cfg_.fps);

    const bool is_hevc = (cfg_.codec == VideoCodec::Hevc);
    if (need_idr) {
        if (is_hevc) {
            surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE,
                                 static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR));
            surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, true);
        } else {
            surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE,
                                 static_cast<amf_int64>(AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR));
            surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_SPS, true);
            surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, true);
        }
    }

    for (int tries = 0; tries < 50; ++tries) {
        r = encoder_->SubmitInput(surface);
        if (r != AMF_INPUT_FULL) break;
        amf::AMFDataPtr stale;
        if (encoder_->QueryOutput(&stale) == AMF_OK && stale) {
            if (late_outputs_ > 0) --late_outputs_;
            force_next_idr_ = true; // discarded frame may have been a reference
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    if (r != AMF_OK && r != AMF_NEED_MORE_INPUT) return false;

    amf::AMFDataPtr data;
    bool dropped_late = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    for (;;) {
        amf::AMFDataPtr got;
        r = encoder_->QueryOutput(&got);
        if (r == AMF_OK && got) {
            if (late_outputs_ > 0) {
                // Output of an earlier frame we already gave up on (no B-frames: outputs come in order).
                --late_outputs_;
                dropped_late = true;
                continue;
            }
            data = got;
            break;
        }
        if (r != AMF_REPEAT && r != AMF_NEED_MORE_INPUT) return false;
        if (std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    if (!data) {
        ++late_outputs_;
        force_next_idr_ = true;
        return false;
    }
    if (dropped_late) {
        // This frame references the one we discarded: drop it too and restart from an IDR.
        force_next_idr_ = true;
        return false;
    }

    amf::AMFBufferPtr buffer(data);
    if (!buffer) return false;

    const auto* bytes = static_cast<const uint8_t*>(buffer->GetNative());
    const size_t size = buffer->GetSize();
    if (!bytes || size == 0) return false;
    out.assign(bytes, bytes + size);

    amf_int64 type = -1;
    const bool type_known = is_hevc
        ? buffer->GetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE, &type) == AMF_OK
        : buffer->GetProperty(AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE, &type) == AMF_OK;
    if (type_known) {
        is_idr = is_hevc ? (type == AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_IDR)
                         : (type == AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE_IDR);
    }
    // Only an IDR that actually came out satisfies the request (if the driver doesn't report the
    // type, trust the forced picture type so we don't emit IDRs forever).
    if (is_idr || (!type_known && need_idr)) force_next_idr_ = false;
    return true;
}

bool AmfH264Encoder::set_bitrate(uint32_t bps) {
    if (!encoder_ || bps == 0) return false;
    cfg_.bitrate_bps = bps;
    const amf_int64 vbv = static_cast<amf_int64>(bps) / cfg_.fps;
    if (cfg_.codec == VideoCodec::Hevc) {
        const bool ok = encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, static_cast<amf_int64>(bps)) == AMF_OK;
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, static_cast<amf_int64>(bps));
        encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, vbv);
        return ok;
    }
    const bool ok = encoder_->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, static_cast<amf_int64>(bps)) == AMF_OK;
    encoder_->SetProperty(AMF_VIDEO_ENCODER_PEAK_BITRATE, static_cast<amf_int64>(bps));
    encoder_->SetProperty(AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, vbv);
    return ok;
}

} // namespace twinscreen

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

    if (is_hevc) {
        configure_hevc(bgra_input);
    } else {
        configure_avc(bgra_input);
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
                        intra_refresh_active_ ? " +intra-refresh" : "",
                        AMF_GET_MAJOR_VERSION(rt.version()),
                        AMF_GET_MINOR_VERSION(rt.version()),
                        AMF_GET_SUBMINOR_VERSION(rt.version()));
    return true;
}

void AmfH264Encoder::configure_hevc(bool bgra_input) {
    const amf_int64 vbv = static_cast<amf_int64>(cfg_.bitrate_bps) / cfg_.fps;
    set(AMF_VIDEO_ENCODER_HEVC_USAGE, AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY);
    set(AMF_VIDEO_ENCODER_HEVC_PROFILE, AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN);
    set(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET, AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_BALANCED);
    set(AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true);
    set(AMF_VIDEO_ENCODER_HEVC_MAX_NUM_REFRAMES, 1);
    set(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, AMFConstructSize(cfg_.width, cfg_.height));
    set(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, AMFConstructRate(cfg_.fps, 1));

    set(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_LATENCY_CONSTRAINED_VBR);
    set(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, cfg_.bitrate_bps);
    set(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, cfg_.bitrate_bps);
    set(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, vbv);
    set(AMF_VIDEO_ENCODER_HEVC_INITIAL_VBV_BUFFER_FULLNESS, 64);
    set(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
    set(AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE, false);
    set(AMF_VIDEO_ENCODER_HEVC_ENFORCE_HRD, false);
    set(AMF_VIDEO_ENCODER_HEVC_ENABLE_VBAQ, true);

    if (cfg_.intra_refresh) {
        // Sin INTRA_REFRESH_NUM_CTBS_PER_SLOT: la placa lo acepta y no refresca nada (medido en Renoir,
        // un cuadro dañado seguía igual 3 s después). La imagen se repara con un cuadro completo.
        set(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, 0);
        set(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR, 0);
    } else {
        set(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, cfg_.fps * 10);
        set(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR, 1);
    }
    set(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE, AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED);
    set(AMF_VIDEO_ENCODER_HEVC_DE_BLOCKING_FILTER_DISABLE, false);

    set(AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PROFILE, bgra_input ? AMF_VIDEO_CONVERTER_COLOR_PROFILE_FULL_709 : AMF_VIDEO_CONVERTER_COLOR_PROFILE_709);
    set(AMF_VIDEO_ENCODER_HEVC_INPUT_TRANSFER_CHARACTERISTIC, AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709);
    set(AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PRIMARIES, AMF_COLOR_PRIMARIES_BT709);
    set(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE, AMF_VIDEO_CONVERTER_COLOR_PROFILE_709);
    set(AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC, AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709);
    set(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES, AMF_COLOR_PRIMARIES_BT709);
    set(AMF_VIDEO_ENCODER_HEVC_OUTPUT_FULL_RANGE_COLOR, false);
    set(AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT, 100);
}

void AmfH264Encoder::configure_avc(bool bgra_input) {
    const amf_int64 vbv = static_cast<amf_int64>(cfg_.bitrate_bps) / cfg_.fps;
    // USAGE must go first: it resets every other property to the preset defaults.
    set(AMF_VIDEO_ENCODER_USAGE, AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY);
    set(AMF_VIDEO_ENCODER_PROFILE, AMF_VIDEO_ENCODER_PROFILE_HIGH);
    set(AMF_VIDEO_ENCODER_PROFILE_LEVEL, 51);
    set(AMF_VIDEO_ENCODER_QUALITY_PRESET, AMF_VIDEO_ENCODER_QUALITY_PRESET_BALANCED);
    set(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
    set(AMF_VIDEO_ENCODER_B_PIC_PATTERN, 0);
    set(AMF_VIDEO_ENCODER_MAX_NUM_REFRAMES, 1);
    set(AMF_VIDEO_ENCODER_FRAMESIZE, AMFConstructSize(cfg_.width, cfg_.height));
    set(AMF_VIDEO_ENCODER_FRAMERATE, AMFConstructRate(cfg_.fps, 1));

    set(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_LATENCY_CONSTRAINED_VBR);
    set(AMF_VIDEO_ENCODER_TARGET_BITRATE, cfg_.bitrate_bps);
    set(AMF_VIDEO_ENCODER_PEAK_BITRATE, cfg_.bitrate_bps);
    set(AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, vbv);
    set(AMF_VIDEO_ENCODER_INITIAL_VBV_BUFFER_FULLNESS, 64);
    set(AMF_VIDEO_ENCODER_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
    set(AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE, false);
    set(AMF_VIDEO_ENCODER_ENFORCE_HRD, false);
    set(AMF_VIDEO_ENCODER_ENABLE_VBAQ, true);

    if (cfg_.intra_refresh) {
        const amf_int64 total_mbs = ((cfg_.width + 15) / 16) * ((cfg_.height + 15) / 16);
        const amf_int64 frames = std::max<amf_int64>(1, cfg_.fps / 2);
        intra_refresh_active_ = encoder_->SetProperty(AMF_VIDEO_ENCODER_INTRA_REFRESH_NUM_MBS_PER_SLOT, (total_mbs + frames - 1) / frames) == AMF_OK;
        set(AMF_VIDEO_ENCODER_IDR_PERIOD, 0);
    } else {
        set(AMF_VIDEO_ENCODER_IDR_PERIOD, cfg_.fps * 10);
    }
    set(AMF_VIDEO_ENCODER_HEADER_INSERTION_SPACING, 0);
    set(AMF_VIDEO_ENCODER_DE_BLOCKING_FILTER, true);

    set(AMF_VIDEO_ENCODER_INPUT_COLOR_PROFILE, bgra_input ? AMF_VIDEO_CONVERTER_COLOR_PROFILE_FULL_709 : AMF_VIDEO_CONVERTER_COLOR_PROFILE_709);
    set(AMF_VIDEO_ENCODER_INPUT_TRANSFER_CHARACTERISTIC, AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709);
    set(AMF_VIDEO_ENCODER_INPUT_COLOR_PRIMARIES, AMF_COLOR_PRIMARIES_BT709);
    set(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE, AMF_VIDEO_CONVERTER_COLOR_PROFILE_709);
    set(AMF_VIDEO_ENCODER_OUTPUT_TRANSFER_CHARACTERISTIC, AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709);
    set(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PRIMARIES, AMF_COLOR_PRIMARIES_BT709);
    set(AMF_VIDEO_ENCODER_OUTPUT_FULL_RANGE_COLOR, false);
    set(AMF_VIDEO_ENCODER_QUERY_TIMEOUT, 100);
}

// The surfaces of the few textures in rotation are reused, except for a key frame: its properties would stick.
amf::AMFSurfacePtr AmfH264Encoder::surface_for(ID3D11Texture2D* input, bool key_frame) {
    if (!key_frame) {
        for (const auto& [texture, surface] : surface_cache_) {
            if (texture == input) return surface;
        }
    }
    amf::AMFSurfacePtr surface;
    if (context_->CreateSurfaceFromDX11Native(input, &surface, nullptr) != AMF_OK) return nullptr;
    if (!key_frame) {
        if (surface_cache_.size() < 4) surface_cache_.emplace_back(input, surface);
    } else if (cfg_.codec == VideoCodec::Hevc) {
        surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE, static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR));
        surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, true);
    } else {
        surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, static_cast<amf_int64>(AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR));
        surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_SPS, true);
        surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, true);
    }
    return surface;
}

bool AmfH264Encoder::submit(const amf::AMFSurfacePtr& surface) {
    AMF_RESULT r = AMF_INPUT_FULL;
    for (int tries = 0; tries < 50 && r == AMF_INPUT_FULL; ++tries) {
        r = encoder_->SubmitInput(surface);
        if (r != AMF_INPUT_FULL) break;
        amf::AMFDataPtr stale;
        if (encoder_->QueryOutput(&stale) == AMF_OK && stale) {
            if (late_outputs_ > 0) --late_outputs_;
            force_next_idr_ = true; // discarded frame may have been a reference
        }
        wait_.sleep(std::chrono::microseconds(200));
    }
    return r == AMF_OK || r == AMF_NEED_MORE_INPUT;
}

// The output of the frame just submitted, or null: then the stream restarts from a key frame.
amf::AMFBufferPtr AmfH264Encoder::wait_output() {
    bool dropped_late = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    for (;;) {
        amf::AMFDataPtr got;
        const AMF_RESULT r = encoder_->QueryOutput(&got);
        if (r == AMF_OK && got) {
            if (late_outputs_ > 0) {
                // Output of an earlier frame we already gave up on (no B-frames: outputs come in order).
                --late_outputs_;
                dropped_late = true;
                continue;
            }
            if (!dropped_late) return amf::AMFBufferPtr(got);
            // This frame references the one we discarded: drop it too and restart from an IDR.
            force_next_idr_ = true;
            return nullptr;
        }
        if (r != AMF_REPEAT && r != AMF_NEED_MORE_INPUT) return nullptr;
        if (std::chrono::steady_clock::now() >= deadline) {
            ++late_outputs_;
            force_next_idr_ = true;
            return nullptr;
        }
        wait_.sleep(std::chrono::microseconds(200));
    }
}

bool AmfH264Encoder::encode(ID3D11Texture2D* input, int64_t pts_100ns, bool force_idr,
                            std::vector<uint8_t>& out, bool& is_idr) {
    out.clear();
    is_idr = false;
    if (!encoder_ || !input) return false;

    const bool need_idr = force_idr || force_next_idr_;
    const auto surface = surface_for(input, need_idr);
    if (!surface) return false;
    surface->SetPts(pts_100ns);
    surface->SetDuration(10'000'000LL / cfg_.fps);
    if (!submit(surface)) return false;

    const auto buffer = wait_output();
    if (!buffer) return false;
    const auto* bytes = static_cast<const uint8_t*>(buffer->GetNative());
    const size_t size = buffer->GetSize();
    if (!bytes || size == 0) return false;
    out.assign(bytes, bytes + size);

    const bool is_hevc = (cfg_.codec == VideoCodec::Hevc);
    amf_int64 type = -1;
    const bool type_known =
        buffer->GetProperty(is_hevc ? AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE : AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE, &type) == AMF_OK;
    if (type_known) {
        is_idr = type == (is_hevc ? static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_IDR)
                                  : static_cast<amf_int64>(AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE_IDR));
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

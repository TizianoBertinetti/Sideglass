// NVENC en modo de latencia ultra baja, un cuadro por vez: sin cuadros B, sin lookahead y con un
// búfer de un solo cuadro. Parámetros según la guía de NVIDIA para transmisión de baja latencia.
#include "nvenc_encoder.hpp"

#include <dxgi.h>

#include <algorithm>
#include <cstring>
#include <format>

namespace twinscreen {

namespace {

constexpr int kFrameTimeoutMs = 100;
constexpr size_t kMaxInputs = 8;

struct NvencRuntime {
    NV_ENCODE_API_FUNCTION_LIST api{NV_ENCODE_API_FUNCTION_LIST_VER};
    std::string error;

    static const NvencRuntime& instance() {
        static const NvencRuntime rt;
        return rt;
    }

private:
    NvencRuntime() {
        // Queda cargada hasta el final del proceso, como hace el driver con sus otras DLL.
        const HMODULE dll = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) {
            error = "NVIDIA driver not found (nvEncodeAPI64.dll)";
            return;
        }
        using GetMaxVersion = NVENCSTATUS(NVENCAPI*)(uint32_t*);
        using CreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
        const auto max_version = reinterpret_cast<GetMaxVersion>(GetProcAddress(dll, "NvEncodeAPIGetMaxSupportedVersion"));
        const auto create = reinterpret_cast<CreateInstance>(GetProcAddress(dll, "NvEncodeAPICreateInstance"));
        uint32_t version = 0;
        if (!max_version || !create || max_version(&version) != NV_ENC_SUCCESS) {
            error = "nvEncodeAPI64.dll is not usable";
            return;
        }
        if (version < ((NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION)) {
            error = "NVIDIA driver too old: 471.41 or newer is needed";
            return;
        }
        if (const NVENCSTATUS s = create(&api); s != NV_ENC_SUCCESS) {
            error = std::format("NvEncodeAPICreateInstance failed ({})", static_cast<int>(s));
        }
    }
};

std::string nv_err(const char* what, NVENCSTATUS s) {
    return std::format("{} failed (NVENCSTATUS={})", what, static_cast<int>(s));
}

// Las VUI de H.264 y HEVC son la misma estructura: BT.709 de rango limitado, sin reordenar cuadros.
void set_vui(NV_ENC_CONFIG_H264_VUI_PARAMETERS& vui) {
    vui.videoSignalTypePresentFlag = 1;
    vui.videoFormat = 5; // sin especificar
    vui.videoFullRangeFlag = 0;
    vui.colourDescriptionPresentFlag = 1;
    vui.colourPrimaries = 1;
    vui.transferCharacteristics = 1;
    vui.colourMatrix = 1;
    vui.bitstreamRestrictionFlag = 1;
}

} // namespace

NvencEncoder::~NvencEncoder() {
    if (session_) {
        if (pending_) {
            bool idr = false;
            finish_frame(500, nullptr, idr);
        }
        if (mapped_) api_->nvEncUnmapInputResource(session_, mapped_);
        for (const auto& in : inputs_) api_->nvEncUnregisterResource(session_, in.registered);
        if (bitstream_) api_->nvEncDestroyBitstreamBuffer(session_, bitstream_);
        if (event_registered_) {
            NV_ENC_EVENT_PARAMS ev{NV_ENC_EVENT_PARAMS_VER};
            ev.completionEvent = event_;
            api_->nvEncUnregisterAsyncEvent(session_, &ev);
        }
        api_->nvEncDestroyEncoder(session_);
    }
    if (event_) CloseHandle(event_);
}

int NvencEncoder::cap(NV_ENC_CAPS which) const {
    NV_ENC_CAPS_PARAM param{NV_ENC_CAPS_PARAM_VER};
    param.capsToQuery = which;
    int value = 0;
    const GUID codec = cfg_.codec == VideoCodec::Hevc ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;
    return api_->nvEncGetEncodeCaps(session_, codec, &param, &value) == NV_ENC_SUCCESS ? value : 0;
}

void NvencEncoder::apply_bitrate(uint32_t bps) {
    auto& rc = config_.rcParams;
    rc.averageBitRate = bps;
    rc.maxBitRate = bps;
    rc.vbvBufferSize = bps / cfg_.fps;
    rc.vbvInitialDelay = rc.vbvBufferSize;
}

bool NvencEncoder::init(ID3D11Device* device, const EncoderConfig& cfg, std::string& error_out) {
    if (!device || cfg.fps == 0 || cfg.width == 0 || cfg.height == 0) {
        error_out = "Invalid encoder dimensions or FPS";
        return false;
    }
    // En una notebook con dos placas solo sirve si la pantalla capturada está en la NVIDIA.
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetDesc(&desc)) || desc.VendorId != kVendorNvidia) {
        error_out = "The captured display is not on an NVIDIA GPU";
        return false;
    }
    const auto& rt = NvencRuntime::instance();
    if (!rt.error.empty()) {
        error_out = rt.error;
        return false;
    }
    api_ = &rt.api;
    cfg_ = cfg;

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open{NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER};
    open.device = device;
    open.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    open.apiVersion = NVENCAPI_VERSION;
    NVENCSTATUS s = api_->nvEncOpenEncodeSessionEx(&open, &session_);
    if (s != NV_ENC_SUCCESS) {
        // La guía pide destruir la sesión aunque la apertura falle.
        if (session_) api_->nvEncDestroyEncoder(session_);
        session_ = nullptr;
        error_out = nv_err("OpenEncodeSession", s);
        return false;
    }

    const bool is_hevc = cfg.codec == VideoCodec::Hevc;
    const GUID codec = is_hevc ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;
    uint32_t count = 0;
    api_->nvEncGetEncodeGUIDCount(session_, &count);
    std::vector<GUID> guids(count);
    if (count == 0 || api_->nvEncGetEncodeGUIDs(session_, guids.data(), count, &count) != NV_ENC_SUCCESS ||
        std::find(guids.begin(), guids.end(), codec) == guids.end()) {
        error_out = is_hevc ? "This GPU has no HEVC encoder" : "This GPU has no H.264 encoder";
        return false;
    }
    if (cfg.width > cap(NV_ENC_CAPS_WIDTH_MAX) || cfg.height > cap(NV_ENC_CAPS_HEIGHT_MAX)) {
        error_out = "Resolution not supported by this GPU";
        return false;
    }

    NV_ENC_PRESET_CONFIG preset{NV_ENC_PRESET_CONFIG_VER};
    preset.presetCfg.version = NV_ENC_CONFIG_VER;
    s = api_->nvEncGetEncodePresetConfigEx(session_, codec, NV_ENC_PRESET_P3_GUID,
                                           NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &preset);
    if (s != NV_ENC_SUCCESS) {
        error_out = nv_err("GetEncodePresetConfigEx", s);
        return false;
    }

    config_ = preset.presetCfg;
    config_.version = NV_ENC_CONFIG_VER;
    config_.profileGUID = is_hevc ? NV_ENC_HEVC_PROFILE_MAIN_GUID : NV_ENC_H264_PROFILE_HIGH_GUID;
    config_.frameIntervalP = 1; // sin cuadros B

    const bool intra = cfg.intra_refresh && cap(NV_ENC_CAPS_SUPPORT_INTRA_REFRESH) != 0;
    const uint32_t gop = intra ? NVENC_INFINITE_GOPLENGTH : static_cast<uint32_t>(cfg.fps) * 10;
    config_.gopLength = gop;
    // La franja recorre la imagen en medio segundo, igual que con AMF.
    const uint32_t sweep = std::max<uint32_t>(2, cfg.fps / 2);

    auto& rc = config_.rcParams;
    rc.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    rc.multiPass = NV_ENC_TWO_PASS_QUARTER_RESOLUTION;
    rc.enableAQ = 1;
    rc.enableLookahead = 0;
    rc.lowDelayKeyFrameScale = 1; // cuadros clave chicos: entran mejor por Wi-Fi
    rc.zeroReorderDelay = intra ? 0 : 1; // NVIDIA no los admite juntos; sin cuadros B no hay reorden igual
    apply_bitrate(cfg.bitrate_bps);

    if (is_hevc) {
        auto& c = config_.encodeCodecConfig.hevcConfig;
        c.idrPeriod = gop;
        c.repeatSPSPPS = 1;
        c.maxNumRefFramesInDPB = 1;
        c.enableIntraRefresh = intra ? 1 : 0;
        c.intraRefreshPeriod = intra ? sweep + 1 : 0;
        c.intraRefreshCnt = intra ? sweep : 0;
        set_vui(c.hevcVUIParameters);
    } else {
        auto& c = config_.encodeCodecConfig.h264Config;
        c.idrPeriod = gop;
        c.repeatSPSPPS = 1;
        c.maxNumRefFrames = 1;
        c.entropyCodingMode = NV_ENC_H264_ENTROPY_CODING_MODE_CABAC;
        c.enableIntraRefresh = intra ? 1 : 0;
        c.intraRefreshPeriod = intra ? sweep + 1 : 0;
        c.intraRefreshCnt = intra ? sweep : 0;
        set_vui(c.h264VUIParameters);
    }

    const bool async = cap(NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT) != 0;
    init_params_ = {};
    init_params_.version = NV_ENC_INITIALIZE_PARAMS_VER;
    init_params_.encodeGUID = codec;
    init_params_.presetGUID = NV_ENC_PRESET_P3_GUID;
    init_params_.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    init_params_.encodeWidth = init_params_.darWidth = cfg.width;
    init_params_.encodeHeight = init_params_.darHeight = cfg.height;
    init_params_.frameRateNum = cfg.fps;
    init_params_.frameRateDen = 1;
    init_params_.enablePTD = 1;
    init_params_.enableEncodeAsync = async ? 1 : 0;
    init_params_.encodeConfig = &config_;
    s = api_->nvEncInitializeEncoder(session_, &init_params_);
    if (s != NV_ENC_SUCCESS) {
        error_out = nv_err("InitializeEncoder", s);
        return false;
    }

    if (async) {
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        NV_ENC_EVENT_PARAMS ev{NV_ENC_EVENT_PARAMS_VER};
        ev.completionEvent = event_;
        s = event_ ? api_->nvEncRegisterAsyncEvent(session_, &ev) : NV_ENC_ERR_OUT_OF_MEMORY;
        if (s != NV_ENC_SUCCESS) {
            error_out = nv_err("RegisterAsyncEvent", s);
            return false;
        }
        event_registered_ = true;
    }

    NV_ENC_CREATE_BITSTREAM_BUFFER buffer{NV_ENC_CREATE_BITSTREAM_BUFFER_VER};
    s = api_->nvEncCreateBitstreamBuffer(session_, &buffer);
    if (s != NV_ENC_SUCCESS) {
        error_out = nv_err("CreateBitstreamBuffer", s);
        return false;
    }
    bitstream_ = buffer.bitstreamBuffer;

    intra_refresh_active_ = intra;
    name_ = std::format("NVIDIA NVENC {} NV12{}", is_hevc ? "HEVC" : "H.264", intra ? " +intra-refresh" : "");
    return true;
}

NV_ENC_REGISTERED_PTR NvencEncoder::register_input(ID3D11Texture2D* texture) {
    for (const auto& in : inputs_) {
        if (in.texture.Get() == texture) return in.registered;
    }
    if (inputs_.size() >= kMaxInputs) {
        api_->nvEncUnregisterResource(session_, inputs_.front().registered);
        inputs_.erase(inputs_.begin());
    }
    NV_ENC_REGISTER_RESOURCE reg{NV_ENC_REGISTER_RESOURCE_VER};
    reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    reg.resourceToRegister = texture;
    reg.width = cfg_.width;
    reg.height = cfg_.height;
    reg.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    reg.bufferUsage = NV_ENC_INPUT_IMAGE;
    if (api_->nvEncRegisterResource(session_, &reg) != NV_ENC_SUCCESS) return nullptr;
    inputs_.push_back({texture, reg.registeredResource});
    return reg.registeredResource;
}

bool NvencEncoder::finish_frame(int timeout_ms, std::vector<uint8_t>* out, bool& is_idr) {
    // Con el evento, un driver trabado cuesta un cuadro y no congela el hilo de captura.
    if (event_ && WaitForSingleObject(event_, static_cast<DWORD>(timeout_ms)) != WAIT_OBJECT_0) return false;
    pending_ = false;

    NV_ENC_LOCK_BITSTREAM lock{NV_ENC_LOCK_BITSTREAM_VER};
    lock.outputBitstream = bitstream_;
    const bool ok = api_->nvEncLockBitstream(session_, &lock) == NV_ENC_SUCCESS;
    if (ok) {
        is_idr = lock.pictureType == NV_ENC_PIC_TYPE_IDR;
        if (out) {
            const auto* bytes = static_cast<const uint8_t*>(lock.bitstreamBufferPtr);
            out->assign(bytes, bytes + lock.bitstreamSizeInBytes);
        }
        api_->nvEncUnlockBitstream(session_, bitstream_);
    }
    if (mapped_) {
        api_->nvEncUnmapInputResource(session_, mapped_);
        mapped_ = nullptr;
    }
    return ok;
}

bool NvencEncoder::encode(ID3D11Texture2D* nv12, int64_t pts_100ns, bool force_idr,
                          std::vector<uint8_t>& out, bool& is_idr) {
    out.clear();
    is_idr = false;
    if (!session_ || !nv12) return false;

    if (pending_) {
        // Un cuadro anterior no llegó a tiempo: se descarta, y como pudo ser referencia, sigue un IDR.
        bool ignored = false;
        if (!finish_frame(kFrameTimeoutMs, nullptr, ignored) && pending_) return false;
    }

    const NV_ENC_REGISTERED_PTR registered = register_input(nv12);
    if (!registered) return false;
    NV_ENC_MAP_INPUT_RESOURCE map{NV_ENC_MAP_INPUT_RESOURCE_VER};
    map.registeredResource = registered;
    if (api_->nvEncMapInputResource(session_, &map) != NV_ENC_SUCCESS) return false;
    mapped_ = map.mappedResource;

    const bool need_idr = force_idr || force_next_idr_;
    NV_ENC_PIC_PARAMS pic{NV_ENC_PIC_PARAMS_VER};
    pic.inputBuffer = mapped_;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.inputWidth = cfg_.width;
    pic.inputHeight = cfg_.height;
    pic.inputTimeStamp = static_cast<uint64_t>(pts_100ns);
    pic.outputBitstream = bitstream_;
    pic.completionEvent = event_;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.encodePicFlags = need_idr ? (NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS) : 0;
    if (api_->nvEncEncodePicture(session_, &pic) != NV_ENC_SUCCESS) {
        api_->nvEncUnmapInputResource(session_, mapped_);
        mapped_ = nullptr;
        force_next_idr_ = true;
        return false;
    }
    pending_ = true;

    if (!finish_frame(kFrameTimeoutMs, &out, is_idr) || out.empty()) {
        force_next_idr_ = true;
        return false;
    }
    if (is_idr) force_next_idr_ = false;
    return true;
}

bool NvencEncoder::set_bitrate(uint32_t bps) {
    if (!session_ || bps == 0 || pending_) return false;
    const uint32_t previous = config_.rcParams.averageBitRate;
    apply_bitrate(bps);
    NV_ENC_RECONFIGURE_PARAMS re{NV_ENC_RECONFIGURE_PARAMS_VER};
    re.reInitEncodeParams = init_params_;
    if (api_->nvEncReconfigureEncoder(session_, &re) != NV_ENC_SUCCESS) {
        apply_bitrate(previous);
        return false;
    }
    cfg_.bitrate_bps = bps;
    return true;
}

} // namespace twinscreen

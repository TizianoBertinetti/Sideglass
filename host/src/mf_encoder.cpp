#include "mf_encoder.hpp"

#include "annexb.hpp"

#include <codecapi.h>
#include <mferror.h>
#include <propvarutil.h>
#include <strmif.h>

#include <chrono>
#include <cstring>
#include <format>
#include <iostream>
#include <thread>

namespace twinscreen {

namespace {

std::string wide_to_utf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed - 1, nullptr, nullptr);
    return out;
}

void set_codec_u32(ICodecAPI* api, const GUID& key, UINT32 val) {
    VARIANT v{};
    v.vt = VT_UI4;
    v.ulVal = val;
    api->SetValue(&key, &v);
}

void set_codec_bool(ICodecAPI* api, const GUID& key, BOOL val) {
    VARIANT v{};
    v.vt = VT_BOOL;
    v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
    api->SetValue(&key, &v);
}

} // namespace

MfH264Encoder::~MfH264Encoder() {
    if (mft_ && started_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    }
    if (mft_) {
        Microsoft::WRL::ComPtr<IMFShutdown> sd;
        if (SUCCEEDED(mft_.As(&sd))) {
            sd->Shutdown();
        }
    }
    event_gen_.Reset();
    mft_.Reset();
    dxgi_manager_.Reset();
    if (mf_started_) {
        MFShutdown();
    }
}

bool MfH264Encoder::init(ID3D11Device* d3d11_device, const EncoderConfig& cfg, std::string& error_out) {
    if (cfg.fps == 0 || cfg.width == 0 || cfg.height == 0) {
        error_out = "Invalid encoder dimensions or FPS";
        return false;
    }
    cfg_ = cfg;

    // Windows N no trae Media Foundation: se cargan a demanda para que el programa abra igual.
    if (!LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) ||
        !LoadLibraryExW(L"mf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        error_out = "Media Foundation is not installed (Windows N needs the Media Feature Pack)";
        return false;
    }
    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        error_out = std::format("MFStartup failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }
    mf_started_ = true;

    const bool is_hevc = (cfg.codec == VideoCodec::Hevc);
    MFT_REGISTER_TYPE_INFO out_info{};
    out_info.guidMajorType = MFMediaType_Video;
    out_info.guidSubtype = is_hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264;

    // The graphics card first (AMD VCN / Intel QSV / NVIDIA NVENC); then the one that runs on the CPU.
    for (const UINT32 kind : {MFT_ENUM_FLAG_HARDWARE, MFT_ENUM_FLAG_SYNCMFT}) {
        IMFActivate** found = nullptr;
        UINT32 count = 0;
        hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kind | MFT_ENUM_FLAG_SORTANDFILTER, nullptr, &out_info, &found, &count);
        if (FAILED(hr)) continue;
        std::vector<Microsoft::WRL::ComPtr<IMFActivate>> candidates(count);
        for (UINT32 i = 0; i < count; ++i) candidates[i].Attach(found[i]);
        CoTaskMemFree(found);
        for (const auto& candidate : candidates) {
            if (try_encoder(candidate.Get(), d3d11_device)) return true;
        }
    }

    error_out = "No compatible Media Foundation H.264 encoder MFT could be initialized";
    return false;
}

bool MfH264Encoder::try_encoder(IMFActivate* candidate, ID3D11Device* d3d11_device) {
    encoder_name_ = "MF H.264 Encoder";
    wchar_t* friendly = nullptr;
    UINT32 friendly_len = 0;
    if (SUCCEEDED(candidate->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendly, &friendly_len))) {
        encoder_name_ = wide_to_utf8(friendly);
        CoTaskMemFree(friendly);
    }
    is_async_ = false;
    pending_need_input_ = false;
    if (FAILED(candidate->ActivateObject(IID_PPV_ARGS(&mft_)))) return false;

    std::string error;
    if (configure_mft(d3d11_device, error)) {
        std::cout << std::format(
            "[encoder] Media Foundation ready: {} (async={}, {}x{} @ {}fps, {} Mbps)\n",
            encoder_name_, is_async_ ? "yes" : "no", cfg_.width, cfg_.height, cfg_.fps, cfg_.bitrate_bps / 1'000'000.0);
        return true;
    }
    std::cerr << std::format("[encoder] Skipping '{}' ({})\n", encoder_name_, error);
    event_gen_.Reset();
    mft_.Reset();
    dxgi_manager_.Reset();
    candidate->ShutdownObject();
    return false;
}

bool MfH264Encoder::configure_mft(ID3D11Device* d3d11_device, std::string& error_out) {
    Microsoft::WRL::ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(mft_->GetAttributes(&attrs))) {
        UINT32 async_flag = 0;
        if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async_flag)) && async_flag != 0) {
            is_async_ = true;
            attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        }
        attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    }

    if (is_async_) {
        HRESULT hr = mft_.As(&event_gen_);
        if (FAILED(hr)) {
            error_out = "Async MFT missing IMFMediaEventGenerator";
            return false;
        }
    }

    if (d3d11_device && !share_device(d3d11_device, error_out)) return false;
    set_low_latency();
    return set_types(error_out) && start_streaming(error_out);
}

// Zero-copy NV12 input: the encoder reads the textures straight from our device.
bool MfH264Encoder::share_device(ID3D11Device* d3d11_device, std::string& error_out) {
    UINT reset_token = 0;
    HRESULT hr = MFCreateDXGIDeviceManager(&reset_token, &dxgi_manager_);
    if (SUCCEEDED(hr)) {
        hr = dxgi_manager_->ResetDevice(d3d11_device, reset_token);
    }
    if (SUCCEEDED(hr)) {
        hr = mft_->ProcessMessage(
            MFT_MESSAGE_SET_D3D_MANAGER,
            reinterpret_cast<ULONG_PTR>(dxgi_manager_.Get())
        );
    }
    if (FAILED(hr)) {
        error_out = std::format("MFT_MESSAGE_SET_D3D_MANAGER failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }
    return true;
}

// Must run before the media types are set.
void MfH264Encoder::set_low_latency() {
    Microsoft::WRL::ComPtr<ICodecAPI> codec_api;
    if (SUCCEEDED(mft_.As(&codec_api))) {
        set_codec_bool(codec_api.Get(), CODECAPI_AVLowLatencyMode, TRUE);
        set_codec_u32(codec_api.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
        set_codec_u32(codec_api.Get(), CODECAPI_AVEncCommonMeanBitRate, cfg_.bitrate_bps);
        set_codec_u32(codec_api.Get(), CODECAPI_AVEncMPVGOPSize, static_cast<UINT32>(cfg_.fps) * 10);
        set_codec_u32(codec_api.Get(), CODECAPI_AVEncCommonBufferSize, (cfg_.bitrate_bps / 8) / cfg_.fps);
        set_codec_u32(codec_api.Get(), CODECAPI_AVEncNumWorkerThreads, 0);
        if (cfg_.codec == VideoCodec::H264) {
            set_codec_bool(codec_api.Get(), CODECAPI_AVEncH264CABACEnable, TRUE);
        }
        set_codec_u32(codec_api.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0);
        set_codec_u32(codec_api.Get(), CODECAPI_AVEncCommonQualityVsSpeed, 0); // max speed
    }

}

// The output type goes first: the encoder only accepts an input type once it knows what it has to produce.
bool MfH264Encoder::set_types(std::string& error_out) {
    const bool is_hevc = (cfg_.codec == VideoCodec::Hevc);
    Microsoft::WRL::ComPtr<IMFMediaType> out_type;
    HRESULT hr = MFCreateMediaType(&out_type);
    if (FAILED(hr)) {
        error_out = "MFCreateMediaType (output) failed";
        return false;
    }
    out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out_type->SetGUID(MF_MT_SUBTYPE, is_hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264);
    out_type->SetUINT32(MF_MT_AVG_BITRATE, cfg_.bitrate_bps);
    out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    out_type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    out_type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    out_type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    out_type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    if (!is_hevc) {
        out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
    }
    MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, cfg_.width, cfg_.height);
    MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, cfg_.fps, 1);
    MFSetAttributeRatio(out_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    hr = mft_->SetOutputType(0, out_type.Get(), 0);
    if (FAILED(hr)) {
        error_out = std::format("SetOutputType({}) failed (0x{:08X})",
                                is_hevc ? "HEVC" : "H264", static_cast<uint32_t>(hr));
        return false;
    }

    Microsoft::WRL::ComPtr<IMFMediaType> in_type;
    hr = MFCreateMediaType(&in_type);
    if (FAILED(hr)) {
        error_out = "MFCreateMediaType (input) failed";
        return false;
    }
    in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    in_type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    in_type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    in_type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    in_type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, cfg_.width, cfg_.height);
    MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, cfg_.fps, 1);
    MFSetAttributeRatio(in_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    hr = mft_->SetInputType(0, in_type.Get(), 0);
    if (FAILED(hr)) {
        error_out = std::format("SetInputType(NV12) failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }

    return true;
}

bool MfH264Encoder::start_streaming(std::string& error_out) {
    output_buf_size_ = static_cast<DWORD>(cfg_.width) * static_cast<DWORD>(cfg_.height);
    MFT_OUTPUT_STREAM_INFO stream_info{};
    if (SUCCEEDED(mft_->GetOutputStreamInfo(0, &stream_info))) {
        mft_provides_samples_ =
            (stream_info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        if (stream_info.cbSize > 0) {
            output_buf_size_ = stream_info.cbSize;
        }
    }

    HRESULT hr = mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr)) {
        error_out = std::format("BEGIN_STREAMING failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }
    hr = mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) {
        error_out = std::format("START_OF_STREAM failed (0x{:08X})", static_cast<uint32_t>(hr));
        return false;
    }

    started_ = true;
    return true;
}

void MfH264Encoder::request_keyframe() {
    if (!mft_) return;
    Microsoft::WRL::ComPtr<ICodecAPI> codec_api;
    if (SUCCEEDED(mft_.As(&codec_api))) {
        set_codec_u32(codec_api.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
    }
}

// One buffer for every frame: asking for a couple of megabytes 60 times a second is slow.
bool MfH264Encoder::prepare_output() {
    if (mft_provides_samples_) return true;
    if (output_sample_) return SUCCEEDED(output_buffer_->SetCurrentLength(0));
    Microsoft::WRL::ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample)) || FAILED(MFCreateMemoryBuffer(output_buf_size_, &output_buffer_)) ||
        FAILED(sample->AddBuffer(output_buffer_.Get()))) {
        return false;
    }
    output_sample_ = sample;
    return true;
}

HRESULT MfH264Encoder::process_output(Microsoft::WRL::ComPtr<IMFSample>& sample) {
    if (!prepare_output()) return E_OUTOFMEMORY;
    MFT_OUTPUT_DATA_BUFFER out_buf{};
    if (!mft_provides_samples_) out_buf.pSample = output_sample_.Get();
    DWORD status = 0;
    const HRESULT hr = mft_->ProcessOutput(0, 1, &out_buf, &status);
    if (out_buf.pEvents) out_buf.pEvents->Release();
    if (mft_provides_samples_) {
        sample.Attach(out_buf.pSample); // ours to release
    } else {
        sample = output_sample_;
    }
    return hr;
}

bool MfH264Encoder::drain_one_output(std::vector<uint8_t>& out_access_unit, bool& is_keyframe) {
    Microsoft::WRL::ComPtr<IMFSample> sample;
    HRESULT hr = process_output(sample);
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        // Re-negotiate the output type and retry at once, so the first IDR is not dropped.
        Microsoft::WRL::ComPtr<IMFMediaType> new_type;
        if (FAILED(mft_->GetOutputAvailableType(0, 0, &new_type)) || FAILED(mft_->SetOutputType(0, new_type.Get(), 0))) {
            return false;
        }
        hr = process_output(sample);
    }
    if (FAILED(hr) || !sample) return false;

    Microsoft::WRL::ComPtr<IMFMediaBuffer> contiguous;
    if (FAILED(sample->ConvertToContiguousBuffer(&contiguous))) return false;
    BYTE* data = nullptr;
    DWORD len = 0;
    if (FAILED(contiguous->Lock(&data, nullptr, &len))) return false;
    out_access_unit.assign(data, data + len);
    contiguous->Unlock();
    if (len == 0) return false;

    // Not every encoder marks its key frames.
    is_keyframe = MFGetAttributeUINT32(sample.Get(), MFSampleExtension_CleanPoint, 0) != 0 ||
                  starts_picture(out_access_unit, cfg_.codec == VideoCodec::Hevc);
    return true;
}

bool MfH264Encoder::set_bitrate(uint32_t bps) {
    Microsoft::WRL::ComPtr<ICodecAPI> codec_api;
    if (!mft_ || bps == 0 || FAILED(mft_.As(&codec_api))) return false;
    VARIANT v{};
    v.vt = VT_UI4;
    v.ulVal = bps;
    return SUCCEEDED(codec_api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v));
}

bool MfH264Encoder::wait_event(MediaEventType& type, int timeout_ms) {
    // Poll with MF_EVENT_FLAG_NO_WAIT so a misbehaving MFT can never block the capture loop forever.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        Microsoft::WRL::ComPtr<IMFMediaEvent> ev;
        const HRESULT hr = event_gen_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
        if (SUCCEEDED(hr) && ev) {
            ev->GetType(&type);
            return true;
        }
        if (hr != MF_E_NO_EVENTS_AVAILABLE) return false;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        wait_.sleep(std::chrono::microseconds(250));
    }
}

bool MfH264Encoder::encode(
    ID3D11Texture2D* nv12_tex,
    int64_t pts_100ns,
    bool force_idr,
    std::vector<uint8_t>& out_access_unit,
    bool& is_keyframe
) {
    out_access_unit.clear();
    is_keyframe = false;
    if (!mft_ || !nv12_tex) return false;
    if (force_idr) request_keyframe();

    Microsoft::WRL::ComPtr<IMFMediaBuffer> dxgi_buf;
    HRESULT hr = MFCreateDXGISurfaceBuffer(
        __uuidof(ID3D11Texture2D), nv12_tex, 0, FALSE, &dxgi_buf);
    if (FAILED(hr)) {
        return false;
    }

    Microsoft::WRL::ComPtr<IMF2DBuffer> buf2d;
    if (SUCCEEDED(dxgi_buf.As(&buf2d))) {
        DWORD len2d = 0;
        if (SUCCEEDED(buf2d->GetContiguousLength(&len2d))) {
            dxgi_buf->SetCurrentLength(len2d);
        }
    }

    Microsoft::WRL::ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample))) return false;
    sample->AddBuffer(dxgi_buf.Get());
    sample->SetSampleTime(pts_100ns);
    sample->SetSampleDuration(10'000'000LL / cfg_.fps);

    if (!is_async_) {
        hr = mft_->ProcessInput(0, sample.Get(), 0);
        if (FAILED(hr)) return false;
        return drain_one_output(out_access_unit, is_keyframe);
    }

    // Async MFT: wait until it accepts input. Drain any stale older output into a discard buffer
    // (and request a keyframe if we had to drop one) so we never return a stale frame on timeout.
    while (!pending_need_input_) {
        MediaEventType type = MEUnknown;
        if (!wait_event(type, 100)) return false;
        if (type == METransformNeedInput) {
            pending_need_input_ = true;
        } else if (type == METransformHaveOutput) {
            std::vector<uint8_t> stale_au;
            bool stale_kf = false;
            if (drain_one_output(stale_au, stale_kf)) {
                request_keyframe();
            }
        } else if (type == MEError) {
            return false;
        }
    }

    hr = mft_->ProcessInput(0, sample.Get(), 0);
    pending_need_input_ = false;
    if (FAILED(hr)) return false;

    out_access_unit.clear();
    is_keyframe = false;

    // Wait for the output of *this* frame. NeedInput may arrive before HaveOutput: remember it
    // and keep waiting instead of returning.
    for (;;) {
        MediaEventType type = MEUnknown;
        if (!wait_event(type, 100)) {
            // Output of this frame didn't arrive in time; drain it on the next call and request IDR.
            // Keep pending_need_input_ as is: if NeedInput already arrived, the MFT won't send it
            // again, and clearing it would block every later encode() forever.
            request_keyframe();
            return false;
        }
        if (type == METransformHaveOutput) {
            return drain_one_output(out_access_unit, is_keyframe);
        }
        if (type == METransformNeedInput) {
            pending_need_input_ = true;
        } else if (type == MEError) {
            return false;
        }
    }
}

} // namespace twinscreen

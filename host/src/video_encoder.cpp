#include "video_encoder.hpp"

#include "amf_encoder.hpp"
#include "mf_encoder.hpp"
#include "nvenc_encoder.hpp"

#include <iostream>

namespace twinscreen {

std::unique_ptr<VideoEncoder> create_video_encoder(
    EncoderBackend backend,
    ID3D11Device* device,
    const EncoderConfig& cfg,
    bool allow_bgra_input,
    std::string& error_out) {
    if (backend == EncoderBackend::Auto || backend == EncoderBackend::Nvenc) {
        std::string nv_error;
        EncoderConfig nv_cfg = cfg;
        for (;;) {
            auto nvenc = std::make_unique<NvencEncoder>();
            if (nvenc->init(device, nv_cfg, nv_error)) return nvenc;
            if (nv_cfg.codec != VideoCodec::Hevc) break;
            nv_cfg.codec = VideoCodec::H264;
        }
        std::cerr << "[encoder] NVENC unavailable: " << nv_error << "\n";
        if (backend == EncoderBackend::Nvenc) {
            error_out = nv_error;
            return nullptr;
        }
    }

    std::string amf_error;
    if (backend == EncoderBackend::Auto || backend == EncoderBackend::Amf) {
        if (cfg.codec == VideoCodec::Hevc) {
            auto amf_hevc = std::make_unique<AmfH264Encoder>();
            if (allow_bgra_input && amf_hevc->init(device, cfg, true, amf_error)) {
                return amf_hevc;
            }
            amf_hevc = std::make_unique<AmfH264Encoder>();
            if (amf_hevc->init(device, cfg, false, amf_error)) {
                return amf_hevc;
            }
            std::cerr << "[encoder] AMF HEVC unavailable, falling back to H.264: " << amf_error << "\n";
        }

        EncoderConfig h264_cfg = cfg;
        h264_cfg.codec = VideoCodec::H264;
        auto amf = std::make_unique<AmfH264Encoder>();
        if (allow_bgra_input && amf->init(device, h264_cfg, true, amf_error)) {
            return amf;
        }
        amf = std::make_unique<AmfH264Encoder>();
        if (amf->init(device, h264_cfg, false, amf_error)) {
            return amf;
        }
        std::cerr << "[encoder] AMF unavailable: " << amf_error << "\n";
        if (backend == EncoderBackend::Amf) {
            error_out = amf_error;
            return nullptr;
        }
    }

    std::string mf_error;
    if (cfg.codec == VideoCodec::Hevc) {
        auto mf_hevc = std::make_unique<MfH264Encoder>();
        if (mf_hevc->init(device, cfg, mf_error)) {
            return mf_hevc;
        }
        std::cerr << "[encoder] Media Foundation HEVC unavailable, falling back to H.264: " << mf_error << "\n";
    }

    EncoderConfig h264_cfg = cfg;
    h264_cfg.codec = VideoCodec::H264;
    auto mf = std::make_unique<MfH264Encoder>();
    if (mf->init(device, h264_cfg, mf_error)) {
        return mf;
    }
    error_out = amf_error.empty() ? mf_error : (amf_error + " / " + mf_error);
    return nullptr;
}

} // namespace twinscreen

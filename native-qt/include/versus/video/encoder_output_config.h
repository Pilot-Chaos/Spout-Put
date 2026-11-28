#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <utility>

#include "versus/video/sbs_alpha_pack.h"
#include "versus/video/video_encoder.h"

namespace versus::video {

// Derivation of the concrete EncoderConfig handed to a VideoEncoder, kept free so
// the rules are testable rather than reasoned about in versus_app.cpp.
//
// This is the ONE boundary where alpha packing is applied. Callers keep BASE
// dimensions; only the returned primary config carries the doubled width. Other
// wire-geometry sites ask packedFrameWidth()/packedFrameHeight(), never
// packedWidth() (which doubles any int, including a height).

// Reports whether `codec` is a codec the dual-track alpha path can carry alpha
// for. VP8, H265 and AV1 have no alpha track here.
inline bool supportsVp9AlphaTrack(VideoCodec codec) {
    return codec == VideoCodec::H264 || codec == VideoCodec::VP9;
}

// On-the-wire width for `config` when the effective (pre-pack) width is given.
// Separate argument because callers hold base dimensions, and a runtime
// resolution change makes config.width stale.
inline int packedFrameWidth(const EncoderConfig &config, int effectiveWidth) {
    return packedWidth(effectiveWidth, config.alphaPacking);
}

// On-the-wire height. SideBySideHorizontal packs along X only; packedWidth()
// doubles any int, so a height site using it would wrongly get 2H.
inline int packedFrameHeight(const EncoderConfig &config, int effectiveHeight) {
    (void)config;
    return effectiveHeight;
}

// The widest frame H.264 NVENC was measured to accept. h264_nvenc encoded
// 3840x1080 and rejected 5120x1440 with "No capable devices found", while
// hevc_nvenc and av1_nvenc both accepted 5120x1440 on the same machine.
//
// This matters because packing doubles the width: a 2560x1418 Warudo sender
// packs to 5120x1418, so packing at that source's native size rules H.264 NVENC
// out entirely. Callers refuse that combination before initialising, because
// the encoder's own refusal names neither the width nor the cause.
inline bool packedWidthFitsEncoder(int packedW, VideoCodec codec, HardwareEncoder hw) {
    constexpr int kMaxH264NvencWidth = 4096;
    if (codec == VideoCodec::H264 && hw == HardwareEncoder::NVENC) {
        return packedW <= kMaxH264NvencWidth;
    }
    return true;
}

// Reports whether this config asks for the dual-track alpha workflow at all:
// alpha must be wanted AND the codec must be able to carry it.
inline bool usesVp9AlphaTrack(const EncoderConfig &config) {
    return config.enableAlpha && supportsVp9AlphaTrack(config.codec);
}

// Dimensions for the alpha track, derived from the PRIMARY (base) dimensions
// rather than from config.width, because the caller may be asking before or
// after packing has been applied to a config.
//
// Both dimensions are forced even and at least 2, which the 4:2:0 chroma
// layouts of the alpha encoders require. The H.264-with-alpha "recovery" cases
// additionally shrink the alpha track, since H.264 needs a separate encoder
// there and full-resolution alpha would cost more than it carries.
inline std::pair<int, int> alphaTrackDimensions(const EncoderConfig &config,
                                                int primaryWidth,
                                                int primaryHeight) {
    int width = std::max(2, primaryWidth & ~1);
    int height = std::max(2, primaryHeight & ~1);
    const int64_t pixels = static_cast<int64_t>(width) * static_cast<int64_t>(height);
    if (config.codec == VideoCodec::H264 &&
        config.enableAlpha &&
        pixels >= (3840LL * 2160LL)) {
        width = std::max(2, (width / 4) & ~1);
        height = std::max(2, (height / 4) & ~1);
    } else if (config.codec == VideoCodec::H264 &&
        config.enableAlpha &&
        config.frameRate >= 50 &&
        pixels > (1280LL * 720LL)) {
        width = std::max(2, (width / 2) & ~1);
        height = std::max(2, (height / 2) & ~1);
    }
    return {width, height};
}

// Whether MF should ask for RGB32 rather than NV12. The vendor rule (Intel/NVIDIA)
// avoided a CPU BGRA->NV12 conversion and was correct while frames were BGRA. It is
// wrong once frames are NV12: prepareInputBuffer refuses every non-BGRA frame when
// packing is RGB32, giving 0 bitrate (measured 13,318 refusals on H.264). So the
// rule applies only while frames are BGRA; framesArePackedNv12 comes from where
// packing is applied because no frame exists at initialisation. Not inferred from
// the doubled width.
inline bool mfInputPrefersRgb32(bool hardwareEncoderActive,
                               const std::string &encoderName,
                               bool framesArePackedNv12) {
    if (!hardwareEncoderActive) {
        // A software encoder takes whatever is cheapest to hand it; the
        // conversion it would avoid is not the vendor-MFT case this rule exists
        // for.
        return false;
    }
    const auto lowercased = [&encoderName]() {
        std::string lower = encoderName;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        return lower;
    }();
    const bool vendorPrefersRgb =
        lowercased.find("intel") != std::string::npos ||
        lowercased.find("quick sync") != std::string::npos ||
        lowercased.find("qsv") != std::string::npos ||
        lowercased.find("nvidia") != std::string::npos ||
        lowercased.find("nvenc") != std::string::npos ||
        lowercased.find("geforce") != std::string::npos;
    if (!vendorPrefersRgb) {
        return false;
    }
    // The frames decide. A packed run hands the encoder NV12, so asking for
    // ARGB32 would negotiate a subtype the ingest path refuses on every frame.
    return !framesArePackedNv12;
}

// The primary (colour) config. Packing is applied here and only here, then the
// request is cleared, so running this twice cannot produce a 4W frame. It is the
// only config carrying the doubled width. prefersNv12Frames is derived here (the
// one place that knows packing was requested) because the MF input-type choice
// needs the frame format before a frame exists.
inline EncoderConfig primaryVideoEncoderConfig(EncoderConfig config) {
    config.prefersNv12Frames = config.alphaPacking != AlphaPacking::None;
    config.width = packedWidth(config.width, config.alphaPacking);
    config.alphaPacking = AlphaPacking::None;

    // In-process MF measured equal or better than the FFmpeg child on the same
    // frames, with a bit-exact zero-copy hand-off. Auto keeps the child fallback.
    config.preferInProcessMf =
        config.codec == VideoCodec::AV1 || config.codec == VideoCodec::H265;

    if (usesVp9AlphaTrack(config)) {
        // Dual-track alpha sends color and alpha through separate encoders.
        // The primary can be VP9 or H.264; the alpha mask is always VP9.
        config.requireEveryFrameKeyframe = config.codec == VideoCodec::VP9;
        config.enableAlpha = false;
    }
    return config;
}

// Alpha-track config. Never packed (it IS transparency), always VP9 (packets
// independently decodable), software (hardware VP9 alpha unreliable), and
// every-frame-keyframe so startup/recovery never depends on a missed packet.
inline EncoderConfig alphaVideoEncoderConfig(EncoderConfig config) {
    const auto [alphaWidth, alphaHeight] = alphaTrackDimensions(config, config.width, config.height);
    config.codec = VideoCodec::VP9;
    config.enableAlpha = true;
    config.requireEveryFrameKeyframe = true;
    config.width = alphaWidth;
    config.height = alphaHeight;
    config.bitrate = std::max(500, config.bitrate / 4);
    config.minBitrate = std::max(250, config.bitrate / 2);
    config.maxBitrate = std::max(config.bitrate + 1000, (config.bitrate * 3) / 2);
    config.preferredHardware = HardwareEncoder::None;
    // Derived flags never inherited: the alpha track is fed Gray, and a base
    // config from primaryVideoEncoderConfig would claim packed NV12 / an
    // in-process MFT this stream does not have.
    config.prefersNv12Frames = false;
    config.preferInProcessMf = false;
    return config;
}

// LQ config: H.264, no packing, no alpha. Only the fields below are overridden;
// the rest is inherited. enableAlpha is cleared deliberately: the alpha workflow
// belongs to the HQ stream alone.
inline EncoderConfig lqVideoEncoderConfig(const EncoderConfig &baseConfig,
                                          int lqWidth,
                                          int lqHeight,
                                          int lqFps,
                                          int lqBitrateKbps) {
    EncoderConfig config = baseConfig;
    config.codec = VideoCodec::H264;
    config.preferredHardware = HardwareEncoder::None;
    config.forceFfmpegNvenc = false;
    config.ffmpegPath.clear();
    config.ffmpegOptions.clear();
    config.width = lqWidth;
    config.height = lqHeight;
    config.frameRate = lqFps;
    config.bitrate = lqBitrateKbps;
    config.minBitrate = 1000;
    config.maxBitrate = 3000;
    config.gopSize = 30;
    config.bFrames = 0;
    config.lowLatency = true;
    config.alphaPacking = AlphaPacking::None;
    config.enableAlpha = false;
    // Derived flags cleared: inheriting packed NV12 or an in-process route would
    // misdescribe this BGRA H.264 stream.
    config.prefersNv12Frames = false;
    config.preferInProcessMf = false;
    return config;
}

}  // namespace versus::video

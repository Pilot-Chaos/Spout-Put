#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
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

// The packed geometry each codec's encoder accepts, on BOTH axes.
//
// Measured (technology/encoders/NVENC encoding constraints.md): h264_nvenc encoded 3840x1080,
// 4096x1080 and 4096x4096, and rejected 4160x1080, 5120x1440 and 4096x4352 with "No capable
// devices found"; hevc_nvenc and av1_nvenc accepted 5120x1440 and 8192x8192 on the same machine.
// H.264 is the constrained one because every H.264 level tops out at 4096 per axis - which is also
// why the limit applies to every backend, not only NVENC: a software H.264 encoder hits the same
// level ceiling, and silently falling back to it for an oversized packed frame only moves the
// failure somewhere the operator cannot see it.
struct PackedGeometryLimits {
    int maxWidth = 4096;
    int maxHeight = 4096;
};

inline PackedGeometryLimits packedGeometryLimits(VideoCodec codec) {
    switch (codec) {
        case VideoCodec::H264:
            return {4096, 4096};
        case VideoCodec::H265:
        case VideoCodec::AV1:
            return {8192, 8192};
        case VideoCodec::VP8:
        case VideoCodec::VP9:
        default:
            // VP8/VP9 have no packed path (the alpha workflow is rejected for them elsewhere), so
            // they inherit the widest limit rather than a made-up one.
            return {8192, 8192};
    }
}

// Whether an encoder for `codec` can take this packed frame. Both axes: the old check looked only at
// the width, so a 3840x4352 packed frame passed here and then failed inside the encoder with a
// message that names neither axis.
inline bool packedGeometryFitsEncoder(int packedW, int packedH, VideoCodec codec) {
    const PackedGeometryLimits limits = packedGeometryLimits(codec);
    return packedW <= limits.maxWidth && packedH <= limits.maxHeight;
}

// Width-only probe, kept for callers with no height at hand. It says nothing about the height; new
// call sites should ask packedGeometryFitsEncoder().
inline bool packedWidthFitsEncoder(int packedW, VideoCodec codec, HardwareEncoder hw) {
    (void)hw;
    return packedW <= packedGeometryLimits(codec).maxWidth;
}

inline const char *packedCodecLabel(VideoCodec codec) {
    switch (codec) {
        case VideoCodec::H264:
            return "H.264";
        case VideoCodec::H265:
            return "HEVC";
        case VideoCodec::VP8:
            return "VP8";
        case VideoCodec::VP9:
            return "VP9";
        case VideoCodec::AV1:
            return "AV1";
    }
    return "unknown";
}

inline const char *packedBackendLabel(HardwareEncoder hw) {
    switch (hw) {
        case HardwareEncoder::NVENC:
            return "NVENC";
        case HardwareEncoder::QuickSync:
            return "Quick Sync";
        case HardwareEncoder::AMF:
            return "AMF";
        case HardwareEncoder::None:
        default:
            return "software";
    }
}

// The refusal an operator can act on: which packed geometry, which codec, which backend, and the
// ways out. Naming all of them matters because the encoder's own "No capable devices found" names
// none of them.
inline std::string packedGeometryWarning(int packedW, int packedH, VideoCodec codec,
                                         HardwareEncoder hw) {
    const PackedGeometryLimits limits = packedGeometryLimits(codec);
    std::string text = "Packed frame " + std::to_string(packedW) + "x" + std::to_string(packedH) +
                       " exceeds the " + std::to_string(limits.maxWidth) + "x" +
                       std::to_string(limits.maxHeight) + "-pixel limit of the selected " +
                       packedCodecLabel(codec) + " " + packedBackendLabel(hw) +
                       " encoder. Lower the resolution, turn alpha packing off, or switch to ";
    if (codec == VideoCodec::H264) {
        text += "HEVC or AV1, whose hardware encoders accept the packed size.";
    } else {
        text += "a lower resolution - this codec is already at its maximum.";
    }
    return text;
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

// Effective encoded FPS for Camera / Webcam capture: never encode faster than
// the camera is capturing, so selecting 60 fps on a 30 fps webcam does not
// halve the per-frame bit budget with duplicate frames.
inline int effectiveCameraEncodeFps(int requestedEncodeFps,
                                    int requestedCameraFps,
                                    double negotiatedCameraFps = 0.0) {
    int cap = requestedCameraFps > 0 ? requestedCameraFps : 0;
    if (negotiatedCameraFps >= 5.0) {
        const int negotiatedRounded = static_cast<int>(std::lround(negotiatedCameraFps));
        cap = cap > 0 ? std::min(cap, negotiatedRounded) : negotiatedRounded;
    }
    if (requestedEncodeFps <= 0) {
        return cap > 0 ? cap : 30;
    }
    return (cap > 0 && requestedEncodeFps > cap) ? cap : requestedEncodeFps;
}

}  // namespace versus::video

#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <utility>

#include "versus/video/sbs_alpha_pack.h"
#include "versus/video/video_encoder.h"

namespace versus::video {

// Derivation of the concrete EncoderConfig handed to a VideoEncoder, kept as a
// free function so the rules below can be gated by tests rather than reasoned
// about inside versus_app.cpp.
//
// This is the ONE boundary where alpha packing is applied. Callers keep BASE
// (unpacked) dimensions in their own state - videoConfig_.width/height and
// activeHqWidth_/activeHqHeight_ are always base - and only the returned
// primaryVideoEncoderConfig carries the doubled width. Every other site that
// needs on-the-wire geometry (peer reporting, receiver geometry) asks
// packedFrameWidth() for the width and packedFrameHeight() for the height -
// never packedWidth(), whose one int argument it doubles unconditionally and
// which therefore cannot be handed a height at all.

// Reports whether `codec` is a codec the dual-track alpha path can carry alpha
// for. VP8, H265 and AV1 have no alpha track here.
inline bool supportsVp9AlphaTrack(VideoCodec codec) {
    return codec == VideoCodec::H264 || codec == VideoCodec::VP9;
}

// The on-the-wire width of the primary frame for `config` when the effective
// (pre-pack) width is `effectiveWidth`.
//
// The effective width is a separate argument on purpose. Callers hold BASE
// dimensions in their own state, so a signature that read config.width would
// answer the wrong number after a runtime resolution change - and its shape
// would invite a caller to pass a base width where an on-the-wire width is
// meant. Only packing is applied here; the height is not affected by
// SideBySideHorizontal, so that axis is answered by packedFrameHeight().
inline int packedFrameWidth(const EncoderConfig &config, int effectiveWidth) {
    return packedWidth(effectiveWidth, config.alphaPacking);
}

// The on-the-wire HEIGHT of the primary frame for `config` when the effective
// (pre-pack) height is `effectiveHeight`.
//
// This exists so the width-only asymmetry has a name and a home instead of
// living in a comment. SideBySideHorizontal packs along X alone - the encoded
// frame is 2W x H - but packedWidth() doubles ANY positive int it is given, so
// a caller holding a height had no honest way to ask "what is the wire height?"
// except by calling the one function that would answer 2H. That is not
// hypothetical: every height site in versus_app.cpp did exactly that. This
// entry point cannot.
//
// The effective height is a separate argument for the same reason it is on
// packedFrameWidth: callers hold BASE dimensions in their own state, so a
// signature that read config.height would answer the wrong number after a
// runtime resolution change. `config` is taken - rather than dropped - so both
// axes have the same shape and a future vertical packing mode has the field it
// would branch on.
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

// Whether the Media Foundation backend should ask the encoder for an ARGB32
// input type rather than NV12.
//
// The historical answer was "yes for any Intel- or NVIDIA-named encoder": it
// saved the CPU BGRA-to-NV12 conversion `prepareInputBuffer` would otherwise run
// on the hot path, and it was correct while every frame handed to the encoder
// was BGRA.
//
// It is wrong once the frames ARE NV12, and that is not a preference: a terminal
// branch in `prepareInputBuffer` refuses every non-BGRA frame when the
// negotiated packing is RGB32, so the encoder returns false for every frame of
// the run, the UI reports an unstable encoder, and the bitstream is empty. That
// was measured at 13 318 refusals and 0 bitrate on H.264 - the codec that always
// resolves to the Media Foundation path, since `Impl::initialize` routes every
// non-H.264 codec through FFmpeg.
//
// So the vendor rule holds only while the frames are BGRA. `framesArePackedNv12`
// is the caller's statement that they will not be, and it comes from the same
// place the packing is applied, because the encoder cannot inspect a frame at
// initialisation: no frame exists yet.
//
// Deliberately NOT decided from the doubled width. `primaryVideoEncoderConfig`
// doubles it exactly when packing is on, so that is a usable signal today, but it
// is a silent assumption about a number nobody re-reads, and any other reason a
// width ends up above the base geometry would flip this rule with it.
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

// The config for the primary (colour) encoder.
//
// Packing is applied HERE and only here, and the request is then cleared, so
// running this function twice can never produce a 4W-wide frame. The returned
// config is what the encoder sees; it is the only config that carries the
// doubled width.
//
// `prefersNv12Frames` is derived here rather than left for the encoder to infer,
// for the same reason the width is: this is the one function that knows packing
// was requested, and it is about to clear the evidence. It states the INPUT
// FORMAT the encoder will be handed, which is a different fact from the width it
// will emit, and the Media Foundation input-type choice needs it before any frame
// exists.
inline EncoderConfig primaryVideoEncoderConfig(EncoderConfig config) {
    config.prefersNv12Frames = config.alphaPacking != AlphaPacking::None;
    config.width = packedWidth(config.width, config.alphaPacking);
    config.alphaPacking = AlphaPacking::None;

    // The codecs whose in-process MF encoder was measured against the FFmpeg
    // child on the same frames (docs/mf-quality-ab-2026-11-01.md): equal or better
    // quality at equal delivered bitrate, and bit-exact zero-copy hand-off
    // (docs/mft-av1-hevc-probe-2026-11-01.md). Auto keeps the child as the
    // fallback when no such MFT exists, so a driver without one loses nothing.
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

// The config for the dedicated VP9 alpha-track encoder.
//
// The alpha track is never packed: it IS the transparency channel, so packing
// it would be meaningless. It is always VP9 (the only codec here whose every
// packet the receiver can decode independently), always software (hardware VP9
// alpha is not reliably available), and always every-frame-keyframe so that
// startup and recovery never depend on a packet the viewer missed.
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
    // Never inherited. The alpha track is fed Gray whatever the primary stream
    // does, and `prefersNv12Frames` is derived state, so a base config that has
    // already been through primaryVideoEncoderConfig would otherwise tell this
    // encoder's Media Foundation input-type choice that its frames are packed NV12.
    // The gate caught the leak; both constructors that build a second stream need
    // the line, for the same reason they clear alphaPacking.
    config.prefersNv12Frames = false;
    // The alpha track is always VP9 software in the child; an in-process
    // preference inherited from an AV1/H265 base would send this encoder to an MFT
    // it does not have.
    config.preferInProcessMf = false;
    return config;
}

// The config for the low-quality room-quality tier.
//
// Every field the old inline construction left alone is inherited from
// `baseConfig` unchanged; only the fields below are overridden. LQ is a
// separate H.264 stream, so it neither packs nor carries alpha: enableAlpha is
// cleared deliberately rather than inherited, because an LQ stream must never
// be asked to carry transparency it cannot encode and the alpha workflow is a
// property of the HQ stream alone.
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
    // Cleared for the same reason alphaPacking and enableAlpha are, and it is not
    // cosmetic: `prefersNv12Frames` is derived state, so inheriting it from a base
    // config that has already been through primaryVideoEncoderConfig would tell the
    // LQ encoder's Media Foundation input-type choice that its frames are packed
    // NV12 when they are BGRA frames at their own geometry - the same wrong-subtype
    // mistake this flag exists to prevent, on a second stream. The new gate caught
    // the leak; without this line the LQ config inherits `true`.
    config.prefersNv12Frames = false;
    // LQ is H.264 by construction; the field is cleared so a base config that
    // carries it cannot make this config claim an in-process route it will not use.
    config.preferInProcessMf = false;
    return config;
}

}  // namespace versus::video

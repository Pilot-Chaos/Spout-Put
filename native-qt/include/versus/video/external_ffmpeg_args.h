#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "versus/video/video_encoder.h"

namespace versus::video {
namespace detail {

// The VBV buffer depth, in kbps, for an external-FFmpeg encoder whose ceiling is
// `maxRateKbps`: twice that ceiling. This is the historical depth, restored.
//
// Buffer depth is a latency/stability trade, not a quality dial. Two seconds of
// ceiling bounds how far the encoder may burst ahead of the target, which is
// what the network and the receiver's jitter buffer have to absorb. A narrower
// rule - 1.5x the requested bitrate at or below 3000 kbps and 1x above it,
// roughly one second - was briefly in place and has been backed out: it was
// implicated on a long-haul, high-latency path (Canada to New Zealand). Do not
// re-tune this without reading
// .superpowers/sdd/sbs-alpha-packing-plan-2026-10-08/rate-control-revert-report.md
// first: those values were already tried and reverted pending investigation.
int externalFfmpegBufferSizeKbps(int maxRateKbps);

// The maxrate, in kbps, for an external-FFmpeg encoder asked for
// `requestedBitrateKbps`: max(requestedBitrateKbps + 4000,
// (requestedBitrateKbps * 3) / 2), in truncating integer arithmetic.
//
// This is the restored historical formula, and it is deliberately the same
// expression the three EncoderConfig callers compute for config_.maxBitrate
// (native-qt/src/ui/main_window.cpp, native-qt/src/app/versus_app.cpp,
// native-qt/src/main.cpp), so the external-FFmpeg ceiling and the native Media
// Foundation CODECAPI_AVEncCommonMaxBitRate path agree exactly at every
// requested bitrate at or above the encoder's own 250 kbps floor. The `+4000`
// term governs below 8000 kbps and the `1.5x` term above it; 8000 kbps is the
// exact tie, where both terms yield 12000.
//
// It replaces, for now, a headroom of a third of the requested bitrate capped at
// 4000 kbps, which tightened the ceiling as the bitrate fell. That rule and the
// narrower buffer above were tried together over a long-haul, high-latency path
// (Canada to New Zealand) and reverted together to restore known-good behaviour
// while the real cause is investigated. This is not a finding that the
// proportional values were wrong in principle. Read
// .superpowers/sdd/sbs-alpha-packing-plan-2026-10-08/rate-control-revert-report.md
// before re-tuning either number.
int externalFfmpegMaxRateKbps(int requestedBitrateKbps);

// Every input the external-FFmpeg command line depends on, so that the
// argument vector itself is reachable from a test instead of only from a
// running encoder process. Fields carry already-derived values - the caller
// owns clamping the EncoderConfig and choosing the encoder name, exactly as
// before this seam existed - so the vector this produces is the same vector the
// encoder used to assemble inline.
struct ExternalFfmpegArgsRequest {
    VideoCodec codec = VideoCodec::H264;
    bool enableAlpha = false;
    bool lowLatency = false;
    bool requireEveryFrameKeyframe = false;
    int width = 1;
    int height = 1;
    int frameRate = 1;
    int bitrateKbps = 250;
    int maxBitrateKbps = 250;
    int gop = 1;
    int bFrames = 0;
    int handoverPrimingFrames = 0;
    std::string encoderName;
    // The rawvideo input side. nv12 is the unpacked capture path; gray is the
    // VP9 alpha mask; bgra is the software-AV1 alpha path.
    bool inputIsNv12 = true;
    bool inputIsGray = false;
    // True for any vendor hardware encoder (NVENC/QSV/AMF). The NVENC-only
    // options below test the encoder name instead, so this only selects the
    // pixel format the hardware accepts.
    bool hardwareEncoder = false;
    // Already split by the caller; the protected-VP9 policy and the
    // custom-video-pipeline check both consume these tokens.
    std::vector<std::string> customOptions;
};

// The full argv placed after the ffmpeg executable and before the trailing "-"
// output target. Split out of VideoEncoder::Impl::initializeExternalFfmpegNvenc
// so the low-latency, adaptive-quantisation, pixel-format and rate-control
// guarantees can be pinned by a test.
std::vector<std::string> buildExternalFfmpegArgs(const ExternalFfmpegArgsRequest &request);

// Total bytes of one IVF frame packet: a 12-byte frame header plus the payload.
// The 32-bit payload length comes from the external encoder's stream, so this
// must be computed in size_t: `12 + frameSize` in unsigned int wraps mod 2^32
// for frameSize >= 0xFFFFFFF4, which would make the reader's bounds check pass
// and hand ~4 GiB out-of-bounds iterators to assign()/erase().
inline std::size_t externalIvfPacketBytes(std::uint32_t frameSize) {
    return std::size_t{12} + static_cast<std::size_t>(frameSize);
}

}  // namespace detail
}  // namespace versus::video

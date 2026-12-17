#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "versus/video/video_encoder.h"

namespace versus::video {
namespace detail {

// VBV buffer depth in kbps: twice the ceiling. Depth is a latency/stability
// trade, not a quality dial. The narrower 1.5x/then-1x rule was reverted after a
// long-haul regression; do not retune without the rate-control revert report
// (knowledge note "External FFmpeg rate control").
int externalFfmpegBufferSizeKbps(int maxRateKbps);

// Maxrate in kbps: max(requested + 4000, requested * 3 / 2), truncating integer
// arithmetic. Matches the EncoderConfig callers' config_.maxBitrate formula, so
// the external-FFmpeg ceiling and Media Foundation's CODECAPI_AVEncCommonMaxBitRate
// agree. The proportional headroom this replaced was reverted after a long-haul
// regression; read the revert report before retuning.
int externalFfmpegMaxRateKbps(int requestedBitrateKbps);

// Every input the external-FFmpeg command line depends on, so the argv is
// reachable from a test. Fields carry already-derived values; the caller owns
// clamping the EncoderConfig and choosing the encoder name.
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

// A test model of the external-FFmpeg argv placed after the ffmpeg executable and
// before the trailing "-" output target. The live argv is assembled in
// VideoEncoder::Impl (video_encoder.cpp) and does not call this function; this
// mirrors the options the low-latency, adaptive-quantisation, pixel-format and
// rate-control gates pin, so a production-argument change must update the model
// by hand or the gates stop describing the shipped command.
std::vector<std::string> buildExternalFfmpegArgs(const ExternalFfmpegArgsRequest &request);

// Total bytes of one IVF frame packet: 12-byte header plus payload. Compute in
// size_t: the 32-bit payload length wraps mod 2^32 for frameSize >= 0xFFFFFFF4,
// which would pass the bounds check and hand ~4 GiB out-of-bounds to assign/erase.
inline std::size_t externalIvfPacketBytes(std::uint32_t frameSize) {
    return std::size_t{12} + static_cast<std::size_t>(frameSize);
}

}  // namespace detail
}  // namespace versus::video

#pragma once

#include <string>
#include <vector>

#include "versus/video/video_encoder.h"

namespace versus::video {
namespace detail {

// The requested-bitrate ceiling below which the rate-control buffer is given
// extra depth. It is the REQUESTED/user bitrate that is compared against this
// threshold, never the derived maxrate: a low target is what a poor connection
// lands on, and maxrate there is already a small number.
constexpr int kLowBitrateBufsizeThresholdKbps = 300;

// The VBV buffer depth, in kbps, for an external-FFmpeg encoder asked for
// `requestedBitrateKbps` with a ceiling of `maxBitrateKbps`.
//
// Buffer depth is a latency/stability trade, not a quality dial. At normal
// bitrates roughly one second of VBV bounds how much the encoder may burst
// ahead of the target, which is what the network and the receiver's jitter
// buffer have to absorb; the historical 2x maxrate bought quality stability
// across scene cuts in exchange for bursts measured in seconds. At very low
// bitrates - where poor connections land - a little extra depth (1.5x) buys
// stability without meaningfully adding latency in absolute terms, because the
// absolute size of the buffer is small.
int externalFfmpegBufferSizeKbps(int requestedBitrateKbps, int maxBitrateKbps);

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

}  // namespace detail
}  // namespace versus::video

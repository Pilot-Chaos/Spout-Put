#pragma once

#include <string>
#include <vector>

#include "versus/video/video_encoder.h"

namespace versus::video {
namespace detail {

// The requested-bitrate ceiling, inclusive, at or below which the rate-control
// buffer is given extra depth: at or below 3000 kbps the buffer is 1.5x the
// requested bitrate, and above it the buffer is 1x the requested bitrate. 3000
// kbps is where the bitrate-starved band actually sits, and a poor connection is
// what lands there.
constexpr int kLowBitrateBufsizeThresholdKbps = 3000;

// The VBV buffer depth, in kbps, for an external-FFmpeg encoder asked for
// `requestedBitrateKbps`. The ceiling takes no part in it: what the buffer is
// sizing for is the receiver-side jitter of the rate the stream is actually
// being sent at.
//
// Buffer depth is a latency/stability trade, not a quality dial. Above
// kLowBitrateBufsizeThresholdKbps roughly one second of video bounds how much
// the encoder may burst ahead of the target, which is what the network and the
// receiver's jitter buffer have to absorb; the historical 2x maxrate bought
// quality stability across scene cuts in exchange for bursts measured in
// seconds. At or below kLowBitrateBufsizeThresholdKbps - the band where a
// connection is bitrate-starved - a little extra depth (1.5x) buys encoding
// stability without materially adding latency in absolute terms, because the
// absolute size of the buffer is small.
int externalFfmpegBufferSizeKbps(int requestedBitrateKbps);

// The largest headroom, in kbps, the ceiling may hold above the requested
// bitrate. The headroom is a third of the requested bitrate - proportional, so
// that a bitrate-starved connection gets the tightest ceiling - and this caps
// that proportion at 4000 kbps. Above 12000 kbps the request is generous
// enough that a larger relative headroom buys nothing.
constexpr int kMaxRateHeadroomCapKbps = 4000;

// The maxrate, in kbps, for an external-FFmpeg encoder asked for
// `requestedBitrateKbps`: the requested bitrate plus
// min(requestedBitrateKbps / 3, kMaxRateHeadroomCapKbps).
//
// The rule this replaces grew its headroom as the connection got worse, which
// is backwards: a bitrate-starved connection is exactly where an uncontrolled
// burst does the most damage. The old `requestedBitrateKbps + 4000` term put
// the 3000 kbps ceiling at 7000 kbps - 2.33x the target - and the old
// `(requestedBitrateKbps * 3) / 2` term took over from 8000 kbps upwards. Both
// are gone: a proportional headroom tightens as the bitrate falls, and the cap
// keeps the top of the custom range (50000 kbps) from opening a
// proportionally huge one.
//
// Do not re-add the `std::max(requestedBitrateKbps + 4000,
// (requestedBitrateKbps * 3) / 2)` form. `(bitrate * 3) / 2` is strictly larger
// than `bitrate + bitrate / 3` at every positive bitrate, so it would silently
// override the proportional term rather than combine with it, and the three
// named points (3k -> 4000, 6k -> 8000, 12k -> 16000) would never be reached.
//
// Integer arithmetic throughout, truncating: `requestedBitrateKbps / 3` rounds
// down, so 3000 -> +1000 exactly while 250 -> +83. There is deliberately no
// floor on the headroom; one would only loosen the bottom end that this rule
// tightens.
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

}  // namespace detail
}  // namespace versus::video

#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <type_traits>

namespace versus::webrtc {

// Timer tick; credits the bytes the configured rate would carry in that time.
inline constexpr std::chrono::milliseconds kSendPacingInterval{5};

// The pacer may run a little above the configured rate so a stream at its own
// ceiling is not throttled by a pacer at the same figure.
inline constexpr double kSendPacingBitrateHeadroom = 1.25;

// Floor for a zero/unset rate, in kbps.
inline constexpr int kSendPacingMinBitrateKbps = 1000;

// Whether a video codec may be paced. One definition for both codec enums.
//
// Positive list, not a negation: only codecs with a real packetizer in the chain
// are paced (H264/H265/AV1 via libdatachannel). VP9 hand-builds complete RTP
// packets and has no packetizer, so it is refused; VP8 and any new codec are
// unpaceable until added here. A `!= VP9` test wrongly declared VP8 paceable.
template <typename Codec>
    requires std::is_enum_v<Codec>
[[nodiscard]] constexpr bool sendPacingSupported(Codec codec) {
    return codec == Codec::H264 || codec == Codec::H265 || codec == Codec::AV1;
}

// Default added latency bound for the send queue. 50 ms smooths short jitter;
// larger packets (1080p keyframes) are released unpaced rather than smoothed,
// because smoothing them adds their whole transmission time as latency. Raising
// it is the operator's choice.
inline constexpr double kSendPacingMaxQueueSeconds = 0.05;

// The rate the pacer may credit, in kbps. Units are load-bearing: the public
// surface is kbps, and the byte-rate form exists only inside credit arithmetic.
// Headroom applies to the higher of maxBitrate/bitrate so pacing never becomes
// the tighter constraint; the floor is applied last. The return is load-bearing:
// discarding it leaves a stale or zero rate.
[[nodiscard]] inline int sendPacingKbps(int configuredMaxBitrateKbps,
                                        int configuredBitrateKbps) {
    const int configuredKbps = std::max(configuredMaxBitrateKbps, configuredBitrateKbps);
    const int withHeadroomKbps =
        static_cast<int>(std::lround(configuredKbps * kSendPacingBitrateHeadroom));
    return std::max(kSendPacingMinBitrateKbps, withHeadroomKbps);
}

// Credit, in bytes, after `elapsed` at `bytesPerSecond`, capped at one
// interval's worth. The cap prevents a stall from banking unsent bytes and
// releasing them as one burst; the worst case on resume is one interval.
[[nodiscard]] inline double sendPacingCreditAfter(double creditBytes,
                                                 std::chrono::nanoseconds elapsed,
                                                 double bytesPerSecond,
                                                 std::chrono::milliseconds interval) {
    const double elapsedSeconds =
        std::chrono::duration<double>(elapsed).count();
    const double intervalSeconds = std::chrono::duration<double>(interval).count();
    const double earnedBytes = creditBytes + elapsedSeconds * bytesPerSecond;
    return std::min(earnedBytes, intervalSeconds * bytesPerSecond);
}

// Whether a packet may go out. Credit must be strictly positive (an exhausted
// pacer never sends just because the packet is small) and the packet non-zero.
// Packet size is not compared with credit: an oversized packet must still go out,
// or a low-enough rate would deadlock the stream.
[[nodiscard]] inline bool sendPacingAllowsSend(double creditBytes, std::size_t packetBytes) {
    return creditBytes > 0.0 && packetBytes > 0;
}

// The queue bound in bytes at this rate. A latency bound, not a packet count, so
// added delay stays roughly constant across bitrates. The default preserves the
// historical behaviour for callers that do not set the operator bound.
[[nodiscard]] inline double sendPacingMaxQueuedBytes(
    double bytesPerSecond, double maxQueueSeconds = kSendPacingMaxQueueSeconds) {
    return bytesPerSecond * maxQueueSeconds;
}

}  // namespace versus::webrtc

#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <type_traits>

namespace versus::webrtc {

// The pacer wakes on this interval and credits itself the bytes that the
// configured rate would have carried in that time. Five milliseconds keeps the
// burst window small while staying well inside the cost of a timer tick.
inline constexpr std::chrono::milliseconds kSendPacingInterval{5};

// The pacer is allowed to run a little above the configured rate so that a stream
// sitting at its own ceiling is not throttled by a pacer running at exactly the
// same figure. The allowance is multiplicative on the rate, so it stays
// proportional at every bitrate.
inline constexpr double kSendPacingBitrateHeadroom = 1.25;

// A floor, in kbps, for a configuration that is zero, unset or otherwise unusable.
// Without it a missing rate would pace the stream to a standstill.
inline constexpr int kSendPacingMinBitrateKbps = 1000;

// Whether a video codec may be paced.
//
// This is the ONE definition of the rule. It used to be written three times as
// `codec != VP9` -- once for the UI's enable control, once for the track-build
// gate and once, implicitly, for the (dead) alpha pacer -- and three copies is how
// the latent VP8 divergence appeared: versus::video::VideoCodec has a VP8
// enumerator and PeerConfig::VideoCodec has none, so a `!= VP9` test said "paceable"
// for a codec that has no packetizer and no counterpart here.
//
// The rule is stated as a positive list, not as a negation. Only codecs with a
// real packetizer in the media chain are paced: libdatachannel's RTP packetizer
// handles H264, H265 and AV1. VP9 has none -- the app hand-builds complete RTP
// packets and the chain is a bare NACK responder, so a pacer there would be handed
// whole encoded frames. Everything else, including VP8 and any codec added later,
// is refused by default: a new codec is unpaceable until this list says otherwise,
// rather than paceable-by-default with no packetizer behind it.
//
// The function is a template so that both enums can be *checked by this one
// definition* -- the UI holds versus::video::VideoCodec, this layer holds
// PeerConfig::VideoCodec -- without either layer including the other's header and
// without a second copy of the list. It is constrained to enums so a stray integer
// cannot silently take the "not in the list" branch.
template <typename Codec>
    requires std::is_enum_v<Codec>
[[nodiscard]] constexpr bool sendPacingSupported(Codec codec) {
    return codec == Codec::H264 || codec == Codec::H265 || codec == Codec::AV1;
}

// How much added latency the send queue is allowed to represent, by default.
// The queue bound below is this duration expressed in bytes at the current rate.
//
// The default is the operator's choice made for them, and it is deliberately
// small. It smooths jitter shorter than ~50 ms and releases anything larger
// unpaced, so a 1080p keyframe -- routinely several hundred kB -- is NOT smoothed
// at this setting. Smoothing one costs its transmission time as added latency
// (~160 ms for 300 kB at 15 Mbps), which is why raising it is the operator's call
// and not a new default: every existing session's added latency stays as it is.
inline constexpr double kSendPacingMaxQueueSeconds = 0.05;

// The rate the pacer is allowed to credit itself, in kbps.
//
// Units are deliberate and load-bearing here: this function speaks kbps, like
// every other bitrate on the public surface, and it returns kbps. The byte-rate
// form exists only inside the credit arithmetic below. A kbps figure taken as
// bits per second and fed to a byte-per-second calculation stalls the stream by a
// factor of about eight thousand.
//
// The headroom is taken from the higher of the two configured rates. The ceiling
// is what the encoder was told not to exceed, so pacing below it would throttle a
// stream that is already inside its own limit; taking the higher figure means the
// pacer never becomes the tighter of the two constraints.
//
// Discarding the result is a silent no-op that would leave a pacer at a stale or
// zero rate, so the return value is load-bearing and marked as such.
[[nodiscard]] inline int sendPacingKbps(int configuredMaxBitrateKbps,
                                        int configuredBitrateKbps) {
    const int configuredKbps = std::max(configuredMaxBitrateKbps, configuredBitrateKbps);
    const int withHeadroomKbps =
        static_cast<int>(std::lround(configuredKbps * kSendPacingBitrateHeadroom));
    return std::max(kSendPacingMinBitrateKbps, withHeadroomKbps);
}

// Credit, in bytes, after `elapsed` at `bytesPerSecond`, accumulated onto
// `creditBytes` and capped at one interval's worth.
//
// The cap is the whole point of the function. A stall -- a slow encoder, a
// scheduler hiccup, a paused capture -- would otherwise bank every byte that went
// unsent and then release them in one burst, which is precisely the congestion the
// pacer exists to avoid. Capping at a single interval means the worst case on
// resume is one interval's worth of bytes, so a long stall cannot authorise a
// burst any larger than a short one.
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

// Whether there is credit to send a packet of this size.
//
// Credit must be strictly positive, so an exhausted pacer never sends merely
// because the packet is small. A packet of zero bytes is not a send at all and is
// always refused, which keeps an empty frame from consuming the pacer's attention.
// The packet size itself is deliberately not compared against the credit: a packet
// larger than a single interval's worth of bytes must still be able to go out, or
// a rate low enough to make that true would deadlock the stream.
[[nodiscard]] inline bool sendPacingAllowsSend(double creditBytes, std::size_t packetBytes) {
    return creditBytes > 0.0 && packetBytes > 0;
}

// The largest number of bytes the send queue may hold at this rate, for an
// operator-configured latency bound.
//
// The bound is a latency bound, not a packet count: it is what the rate can carry
// in `maxQueueSeconds`, so it scales with the rate and keeps added queue delay at
// roughly that duration regardless of bitrate. The argument defaults to
// kSendPacingMaxQueueSeconds, so a caller that does not care about the setting --
// every caller before it existed -- gets exactly the behaviour it always had.
[[nodiscard]] inline double sendPacingMaxQueuedBytes(
    double bytesPerSecond, double maxQueueSeconds = kSendPacingMaxQueueSeconds) {
    return bytesPerSecond * maxQueueSeconds;
}

}  // namespace versus::webrtc

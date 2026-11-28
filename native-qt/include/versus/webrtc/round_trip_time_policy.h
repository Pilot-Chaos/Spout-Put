#pragma once

#include <optional>
#include <vector>

namespace versus::webrtc {

// A zero RTT is reported as NO MEASUREMENT, not as sub-millisecond latency.
// usrsctp truncates microseconds to whole milliseconds, so a real sub-ms path
// reports 0; but 0 also means nothing was measured (srtt zeroed per destination,
// handshake sample skipped on error, or no primary destination). libdatachannel
// exposes no "measured" flag, so the two cannot be distinguished. Reporting 0 as
// latency would claim a healthy path when nothing was measured. Accepted cost: a
// genuine loopback path reads unmeasured for the session.
inline std::optional<int> measuredRoundTripTimeMs(std::optional<int> rawSample) {
    if (!rawSample || *rawSample <= 0) {
        return std::nullopt;
    }
    return rawSample;
}

// The headline latency is the worst measured viewer path. Averaging would let one
// distant viewer hide behind a crowd of nearby ones, which is precisely the case
// the operator needs to see.
inline std::optional<int> worstMeasuredRoundTripTimeMs(
    const std::vector<std::optional<int>> &samples) {
    std::optional<int> worst;
    for (const auto &sample : samples) {
        const std::optional<int> measured = measuredRoundTripTimeMs(sample);
        if (!measured) {
            continue;
        }
        if (!worst || *measured > *worst) {
            worst = measured;
        }
    }
    return worst;
}

}  // namespace versus::webrtc

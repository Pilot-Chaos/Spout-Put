#pragma once

#include <optional>
#include <vector>

namespace versus::webrtc {

// libdatachannel reports nothing at all until the SCTP association is connected
// and the SCTP_STATUS query succeeds, so an absent sample means nothing has been
// measured. A PRESENT zero is not a usable reading either, and the reason is worth
// stating precisely because it is not the obvious one. usrsctp keeps its RTT in
// microseconds and truncates it to whole milliseconds (`sctputil.c`: `rtt_us` ->
// `rtt = rtt_us / 1000`, exposed as `lastsa >> SCTP_RTT_SHIFT`, which is 3, in
// `sctp_usrreq.c`), so a genuinely sub-millisecond path reports 0. But 0 is ALSO,
// and more commonly, what comes back when nothing has been measured at all -- in
// two ways that must not be read as a fast path. First, `spinfo_srtt` is
// `primary_destination->lastsa >> 3`, and `lastsa` is zeroed per destination when
// that destination is created (`sctp_pcb.c`) and is written only by
// `sctp_calculate_rto`; the handshake's own sample is SKIPPED when
// `overall_error_count` is non-zero (`sctp_input.c`), so an association can be up
// and connected with no accepted RTT sample, leaving srtt at 0. Second,
// `SCTP_STATUS` memsets `sstat_primary` to zero outright when there is no primary
// destination (`sctp_usrreq.c`). libdatachannel exposes no "an RTT has been
// measured" signal, so at this layer a zero genuinely cannot be told apart from an
// unmeasured association.
//
// The consequence is accepted deliberately: a zero is reported as NO MEASUREMENT
// rather than as "under a millisecond". Presenting it as sub-millisecond latency
// would tell the operator of a distant, slow viewer that the path is healthy at
// the very moment nothing has been measured, which is the class of fabricated
// reading this policy exists to prevent. The accepted cost is that a truly
// sub-millisecond path (a loopback or same-machine viewer) reads as unmeasured for
// its whole session, because this data source cannot distinguish the two cases.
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

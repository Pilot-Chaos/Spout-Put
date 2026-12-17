#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "versus/receiver/rtp_reorder.h"

// The receive side of one video track: RTP in, Annex B access units out.
//
// Everything above the reorder buffer belongs to libdatachannel (the SDP track, its RTP messages,
// the H.264/H.265 depacketizer), so this class owns the track callbacks and the feedback that a
// receiver must send back: NACK for a gap it can still repair and PLI when it needs a keyframe.
// The output queue is bounded because a decoder that falls behind must cost frames, not memory.
//
// Threading: pushRtp (through attach(), on libdatachannel's RTC worker thread) and popAccessUnit
// (from the worker's decode thread) may run concurrently. Every entry point serialises on one mutex,
// so the queue and the counters are consistent and each access unit is handed out whole and once.
// A feedback sink must not call back into the pipeline from inside itself.

namespace rtc {
class Track;
}

namespace versus::receiver {

enum class ReceiveCodec {
    H264,
    H265,
    // AV1 rides this enum so a caller can carry one codec value for all three streams. It has no
    // libdatachannel depacketizer: Av1Depacketizer owns the aggregation header and the OBU size
    // field, and the pipeline's depacketize() drives it directly, so AV1 is fully supported.
    AV1,
};

struct AccessUnit {
    std::vector<std::uint8_t> data;  // Annex B, 4-byte start codes, exactly as libavcodec wants it
    std::uint32_t timestamp = 0;     // RTP timestamp, 90 kHz
    std::uint8_t payloadType = 0;
    bool keyframe = false;           // best effort, from the NAL types in the access unit
    std::int64_t arrivalMs = 0;      // when the first packet of the frame arrived
};

class ReceiveMediaPipeline {
  public:
    explicit ReceiveMediaPipeline(ReceiveCodec codec, std::size_t maxQueuedAccessUnits = 48);
    ~ReceiveMediaPipeline();
    ReceiveMediaPipeline(const ReceiveMediaPipeline &) = delete;
    ReceiveMediaPipeline &operator=(const ReceiveMediaPipeline &) = delete;

    // Installs the RTP handler on a receive track and keeps it alive. The track's previous media
    // handler is chained behind this one rather than dropped, and restored by detach(); dispatch
    // runs the chain tail first, so a session handler the track already had still sees the raw RTP
    // and RTCP. Feedback is sent through the handler's own send callback, so NACK/PLI travel the
    // path the track already authorises.
    void attach(const std::shared_ptr<rtc::Track> &track);
    void detach();

    // The single entry point for RTP, also used by tests. Takes the bytes the track delivered and
    // the monotonic arrival time the caller stamps on them.
    void pushRtp(const std::uint8_t *data, std::size_t size, std::int64_t arrivalMs);

    std::optional<AccessUnit> popAccessUnit();
    std::optional<AccessUnit> popAccessUnitAt(std::int64_t nowMs);
    [[nodiscard]] std::optional<std::int64_t> nextReleaseDelayMs(std::int64_t nowMs) const;
    [[nodiscard]] double estimatedFrameIntervalMs() const;

    void setBufferMs(int ms);
    int bufferMs() const;

    void setRttMs(int rttMs);
    void setRecoveryFloorEnabled(bool enabled);
    [[nodiscard]] int effectiveRecoveryWindowMs() const;
    [[nodiscard]] std::int64_t lastRtpArrivalMs() const;
    void requestKeyframe();

    // Every ReceiveCodec value has a depacketizer (AV1 via Av1Depacketizer), so both always answer
    // supported/empty. They remain as a query seam for callers that ask before constructing.
    [[nodiscard]] bool codecSupported() const;
    [[nodiscard]] std::string codecRefusal() const;

    void setRtxPayloadType(std::uint8_t rtxPayloadType, std::uint8_t mediaPayloadType);

    // Where feedback bytes (RTCP) go. attach() installs the track's sender; tests install a
    // collector. Without a sink the pipeline still counts what it wanted to send.
    void setFeedbackSink(std::function<void(std::vector<std::uint8_t>)> sink);

    std::uint64_t keyframeRequests() const;
    std::uint64_t nackPacketsSent() const;
    std::uint64_t droppedAccessUnits() const;
    std::uint64_t lateDropped() const;
    // Buffer counters, forwarded so the worker can fill WorkerStats without reaching into the
    // reorder buffer: frames released incomplete, packets dropped as duplicates, RTX packets
    // restored to a media packet.
    std::uint64_t framesLost() const;
    std::uint64_t duplicatesDropped() const;
    std::uint64_t rtxPacketsRestored() const;
    // How often the depacketizer had to be rebuilt after it threw on a malformed access unit. Each
    // restart costs one frame and one keyframe request. The pipeline counts it; the worker does not
    // publish it in WorkerStats yet, so today only tests read it.
    std::uint64_t depacketizerRestarts() const;
    // How often the transport's send callback threw while delivering one RTCP packet. Feedback is
    // best effort, so the burst continues; this counter tells a caller it happened. The worker does
    // not publish it in WorkerStats yet, so today only tests read it.
    std::uint64_t feedbackDeliveryFailures() const;

    // Test seams. Run one burst exactly as the track handler does, binding and releasing the send
    // callback the same way, so the release is testable without a live peer connection.
    void pushBurstForTesting(const std::vector<std::vector<std::uint8_t>> &packets,
                             std::function<void(std::vector<std::uint8_t>)> feedbackSender,
                             std::int64_t arrivalMs);
    bool feedbackSenderBound() const;

  private:
    // Shared with the track handler, whose lambdas outlive any single call and must not dangle if
    // the track outlives the pipeline.
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace versus::receiver

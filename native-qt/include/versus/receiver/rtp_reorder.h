#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <vector>

// Reordering and loss handling for the receive side of a video track.
//
// libdatachannel's depacketizers reassemble a frame but never wait for a missing packet: one that
// arrives a millisecond after the marker becomes a second, truncated access unit. This buffer sits
// in front of them, holds a frame open for a bounded time, asks for the gaps it still can (NACK),
// and hands the depacketizer packets in sequence order.
//
// It parses no media beyond what restoring an RFC 4588 retransmission needs, so it is testable with
// synthetic RTP and carries no libdatachannel types in its interface.

namespace versus::receiver {

// One received RTP packet. `data` is the packet exactly as it arrived, header included, because
// libdatachannel's depacketizers parse the header themselves. The parsed fields beside it exist so
// the buffer never re-parses the same bytes.
struct RtpPacket {
    std::uint16_t sequenceNumber = 0;
    std::uint32_t timestamp = 0;
    std::uint8_t payloadType = 0;
    std::uint32_t ssrc = 0;
    bool marker = false;
    std::int64_t arrivalMs = 0;
    std::vector<std::uint8_t> data;
    // Where the payload starts in `data`, and how many trailing padding bytes the sender declared. Both
    // are zero for a packet built by hand (the depacketizer tests do that), so "data[0] is the payload"
    // is only true when payloadOffset is 0 - a payload reader must skip payloadOffset and drop
    // paddingBytes, which is what Av1Depacketizer::push does. parseRtpPacket() fills both from the
    // header, so a packet straight off the wire is never mistaken for a headerless one.
    std::size_t payloadOffset = 0;
    std::size_t paddingBytes = 0;
    // The payload view a codec parser should read: `data` minus header and padding.
    [[nodiscard]] std::vector<std::uint8_t>::const_iterator payloadBegin() const {
        return data.begin() + static_cast<std::ptrdiff_t>(payloadOffset);
    }
    [[nodiscard]] std::size_t payloadSize() const {
        const std::size_t end = payloadOffset + paddingBytes;
        return end <= data.size() ? data.size() - end : 0;
    }
};

// Parses the fixed RTP header. Returns nullopt for anything shorter than a 12-byte header or for a
// packet that is not version 2, so malformed input never reaches the depacketizer.
std::optional<RtpPacket> parseRtpPacket(const std::uint8_t *data, std::size_t size,
                                        std::int64_t arrivalMs);

// One frame's packets in sequence order. `complete` is false for a frame whose gap outlived the
// buffer: the buffer reports it and counts it in framesLost(), but the pipeline does not feed it to
// the depacketizer (libdatachannel would emit a truncated NAL, and its own buffer emits a partial
// frame when the timestamp changes), so it costs that frame and nothing more. The keyframe request
// raised at the same moment is the repair path; the next whole frame decodes normally.
struct RtpFrame {
    std::uint32_t timestamp = 0;
    std::uint8_t payloadType = 0;
    bool complete = true;
    std::vector<RtpPacket> packets;
};

class RtpReorderBuffer {
  public:
    // How long a missing packet may hold its frame back, 0-250 ms. The operator buffer is the
    // effective value of that setting; 0 releases a frame as soon as a newer packet arrives unless
    // adaptive recovery is enabled.
    void setBufferMs(int ms);
    int bufferMs() const;

    void setRttMs(int rttMs);
    [[nodiscard]] int rttMs() const;
    void setRecoveryFloorEnabled(bool enabled);
    [[nodiscard]] bool recoveryFloorEnabled() const;
    [[nodiscard]] int effectiveRecoveryWindowMs() const;

    // The RTX payload type and the media payload type it repairs, from the negotiated SDP. Without
    // the mapping pushRtx() leaves the packet alone: guessing would feed a decoder a retransmission
    // header as if it were video.
    void setRtxPayloadType(std::uint8_t rtxPayloadType, std::uint8_t mediaPayloadType);

    void push(RtpPacket packet);

    // RFC 4588 retransmission: the first two payload bytes are the original sequence number. The
    // packet is rewritten to the media payload type and the original sequence number before it is
    // ordered, so the depacketizer sees an ordinary packet.
    void pushRtx(RtpPacket packet);

    // Frames in timestamp order. Incomplete frames appear only after they expire.
    std::vector<RtpFrame> takeFrames();

    // Expire any timed-out incomplete frames against `nowMs` even when no new RTP packet arrived.
    void expire(std::int64_t nowMs);

    // Missing sequence numbers to ask for now, each reported once until it arrives.
    std::vector<std::uint16_t> takeNackSequenceNumbers();

    // True at most once per pending request. The caller paces the PLI it sends; the buffer only
    // records that one is wanted (first packet of a stream, or a frame lost to a gap).
    bool takeKeyframeRequest();

    // Raise the same request from outside: the pipeline asks for a keyframe when a depacketizer
    // throws, because the frame it was holding can never be recovered.
    void requestKeyframe();

    std::uint64_t lateDropped() const;
    std::uint64_t duplicatesDropped() const;
    std::uint64_t framesLost() const;
    std::uint64_t rtxPacketsRestored() const;

    // Drops all state except the settings. Used on stop and between tests.
    void reset();

  private:
    struct FrameState {
        std::vector<std::int64_t> sequences;  // extended sequence numbers, arrival order
        std::int64_t firstArrivalMs = 0;
        std::int64_t waitStartMs = -1;
        bool markerSeen = false;
    };
    struct MissingPacket {
        std::int64_t firstNackMs = 0;
        std::int64_t lastNackMs = 0;
        int retries = 0;
    };

    // Sequence numbers are unwrapped into a monotonic 64-bit space. Signed, because a packet that is
    // a little late is a negative difference, not a wrap.
    std::int64_t extend(std::uint16_t sequenceNumber);
    // RTP timestamps are 32-bit and wrap every ~13 hours at 90 kHz; the frame map is keyed by an
    // unwrapped 64-bit value so a wrapped frame is later, not earlier.
    std::int64_t unwrapTimestamp(std::uint32_t timestamp);

    // True when the packet was stored: false for a late or duplicate one. pushRtx() counts a restored
    // packet only on true, so the counter means "restored into a frame", not "seen on the wire".
    bool accept(RtpPacket packet);
    void noteGap(std::int64_t from, std::int64_t to, std::int64_t nowMs);
    void collect(std::int64_t nowMs);
    bool isComplete(const FrameState &state) const;
    std::int64_t frameHighest(const FrameState &state) const;
    // True when the packet is not a continuation fragment, i.e. it can begin an access unit.
    bool packetStartsNalUnit(const RtpPacket &packet) const;

    int bufferMs_ = 0;
    int rttMs_ = 0;
    int observedRtxRttMs_ = 0;
    bool recoveryFloorEnabled_ = false;
    std::uint8_t rtxPayloadType_ = 0;
    std::uint8_t mediaPayloadType_ = 0;

    bool hasHighest_ = false;
    std::int64_t highestExtended_ = 0;
    // Where the next frame must start to be whole. Set by the first packet, then advanced to the
    // highest sequence of every frame that leaves (complete or expired), so a frame with a missing
    // head is never mistaken for a short, complete one.
    bool hasNextExpected_ = false;
    std::int64_t nextExpectedExtended_ = 0;
    bool hasTimestamp_ = false;
    std::int64_t lastTimestamp_ = 0;

    std::map<std::int64_t, FrameState> frames_;  // unwrapped timestamp -> frame being assembled
    std::map<std::int64_t, RtpPacket> packets_;  // extended sequence -> unemitted packet
    std::deque<RtpFrame> ready_;                 // completed frames awaiting takeFrames()
    std::map<std::int64_t, MissingPacket> missing_;  // extended sequence -> asked for, not arrived
    std::deque<std::uint16_t> nacks_;

    bool keyframeWanted_ = false;
    std::uint64_t lateDropped_ = 0;
    std::uint64_t duplicatesDropped_ = 0;
    std::uint64_t framesLost_ = 0;
    std::uint64_t rtxPacketsRestored_ = 0;
};

}  // namespace versus::receiver

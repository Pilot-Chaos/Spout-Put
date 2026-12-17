#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "versus/receiver/rtp_reorder.h"

// AV1 over RTP for the viewer side.
//
// There is no AV1 payload descriptor. The RTP payload is one aggregation header byte followed by
// OBU elements, and that header "MUST NOT be presented to an AV1 decoder". The depacketizer consumes
// it and emits AV1 OBUs, each carrying obu_has_size_field, in one access unit per temporal unit.
//
// The dependency descriptor is an RTP header extension, not payload: libdatachannel's depacketizer
// path strips extensions, and this class therefore never sees one. Frame dependency information, if
// wanted, belongs to the pipeline that owns raw RTP.
//
// Frame boundary: the marker bit, a changed RTP timestamp, or an explicit flush() timeout. The spec
// requires receivers to handle a missing marker, with the next packet's incremented timestamp as the
// fallback signal.

namespace versus::receiver {

struct Av1AccessUnit {
    std::uint32_t timestamp = 0;
    // The unit started a coded video sequence (aggregation header N bit on its first packet).
    bool keyframe = false;
    // Concatenated OBUs, each with obu_has_size_field set and a leb128 size.
    std::vector<std::uint8_t> data;
};

class Av1Depacketizer {
  public:
    // Appends one packet. A rejected packet poisons the temporal unit it belongs to: the unit is
    // dropped when it ends, droppedAccessUnits() increments and takeKeyframeRequest() latches.
    void push(const RtpPacket &packet);

    // Ready access units, oldest first. Returns nullopt when none is complete yet.
    std::optional<Av1AccessUnit> pop();

    // Closes the pending temporal unit as if its marker had arrived. Call it on a receive timeout;
    // without it a unit whose marker packet was lost would sit until the next timestamp.
    void flush();

    // Forgets the pending unit and the Z/Y continuity expectation, e.g. on a transport reset.
    void reset();

    [[nodiscard]] std::uint64_t droppedAccessUnits() const;
    [[nodiscard]] std::uint64_t assembledAccessUnits() const;
    [[nodiscard]] std::uint64_t wCountMismatches() const;
    // True once if a keyframe should be requested since the last take. A rejected unit asks for one.
    [[nodiscard]] bool takeKeyframeRequest();

  private:
    // Validates and normalises the accumulated OBU into the pending unit. False means malformed.
    // True while the packet belongs to a poisoned temporal unit; the caller drops it.
    [[nodiscard]] bool unitIsPoisoned(const RtpPacket &packet) const;
    bool finalizeObu(Av1AccessUnit &unit);
    void finalizeUnit();
    void rejectPending();

    std::vector<std::uint8_t> pending_;      // OBU bytes reassembled for the current unit
    std::optional<Av1AccessUnit> pendingUnit_;
    std::vector<Av1AccessUnit> ready_;
    // The temporal unit a rejected packet belonged to. While it is set, packets for that timestamp are
    // consumed and dropped (a unit poisoned mid-way must not leak its tail), until the unit ends on its
    // marker, a new timestamp arrives, or flush()/reset() is called.
    std::optional<std::uint32_t> poisonedTimestamp_;
    // The unit currently being accumulated, kept even after pendingUnit_ is cleared so a rejection can
    // still name the unit it belongs to.
    std::uint32_t pendingTimestampHint_ = 0;
    bool expectContinuesObu_ = false;        // previous packet's Y bit
    bool obuOpen_ = false;                   // bytes have been accumulated for an OBU
    bool keyframeRequested_ = false;
    std::uint64_t dropped_ = 0;
    std::uint64_t assembled_ = 0;
    std::uint64_t wMismatches_ = 0;
};

}  // namespace versus::receiver

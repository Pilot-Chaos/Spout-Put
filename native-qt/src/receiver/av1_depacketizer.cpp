#include "versus/receiver/av1_depacketizer.h"

#include <string>
#include <utility>

namespace versus::receiver {

namespace {

constexpr std::uint8_t kObuExtensionBit = 0x04;
constexpr std::uint8_t kObuSizePresentBit = 0x02;
// A leb128 size field that runs past eight bytes is malformed by construction.
constexpr int kMaxLeb128Bytes = 8;

bool readLeb128(const std::uint8_t *buffer, std::size_t length, std::size_t &position,
                std::uint64_t &value)
{
    value = 0;
    int shift = 0;
    int count = 0;
    while (true) {
        if (position >= length || count >= kMaxLeb128Bytes) {
            return false;
        }
        const std::uint8_t byte = buffer[position++];
        value |= static_cast<std::uint64_t>(byte & 0x7F) << shift;
        shift += 7;
        ++count;
        if ((byte & 0x80) == 0) {
            return true;
        }
    }
}

void appendLeb128(std::vector<std::uint8_t> &out, std::uint64_t value)
{
    do {
        std::uint8_t byte = static_cast<std::uint8_t>(value & 0x7F);
        value >>= 7;
        if (value != 0) {
            byte |= 0x80;
        }
        out.push_back(byte);
    } while (value != 0);
}

}  // namespace

void Av1Depacketizer::reset()
{
    pending_.clear();
    pendingUnit_.reset();
    ready_.clear();
    expectContinuesObu_ = false;
    obuOpen_ = false;
    poisonedTimestamp_.reset();
}

void Av1Depacketizer::rejectPending()
{
    // The unit is already lost; count it once and start clean. The pipeline asks for a keyframe so
    // the next unit is decodable regardless of what the drop left behind.
    ++dropped_;
    keyframeRequested_ = true;
    pending_.clear();
    pendingUnit_.reset();
    expectContinuesObu_ = false;
    obuOpen_ = false;
    // The contract on this class: a rejected packet poisons the temporal unit it belongs to, and the
    // unit is dropped when it ends. Remembering the timestamp is what makes that true - without it a
    // trailing packet of the same unit (Z=0, no marker) saw no pending unit, started a fresh one and
    // emitted the partial tail as a valid access unit.
    poisonedTimestamp_ = poisonedTimestamp_.has_value() ? poisonedTimestamp_ : pendingTimestampHint_;
}

bool Av1Depacketizer::unitIsPoisoned(const RtpPacket &packet) const
{
    if (!poisonedTimestamp_.has_value()) {
        return false;
    }
    if (*poisonedTimestamp_ != packet.timestamp) {
        return false;  // a new temporal unit; the poison died with the old one
    }
    // Same unit. Drop the packet, and let the unit end here when this packet carries the marker: a
    // unit that ends is finished, so the next one starts clean.
    return true;
}

void Av1Depacketizer::push(const RtpPacket &packet)
{
    // A new timestamp closes the previous temporal unit before this packet is validated, which is
    // the documented fallback when the marker packet was lost. It also ends any poison: a poisoned
    // unit cannot outlive its own timestamp, and an empty/padding-only packet on a new timestamp
    // must not drop the previous complete unit or poison the wrong timestamp.
    if (poisonedTimestamp_.has_value() && *poisonedTimestamp_ != packet.timestamp) {
        poisonedTimestamp_.reset();
    }
    if (pendingUnit_.has_value() && pendingUnit_->timestamp != packet.timestamp) {
        finalizeUnit();
    }

    if (unitIsPoisoned(packet)) {
        // Inside the poisoned unit: consume the packet so its bytes cannot become a tail, and stop
        // when the unit ends. Nothing more is counted or requested - the one drop already is.
        if (packet.marker) {
            poisonedTimestamp_.reset();
        }
        pendingTimestampHint_ = packet.timestamp;
        return;
    }
    // Remember which unit we are in, so a rejection later can name it even after the state is cleared.
    pendingTimestampHint_ = packet.timestamp;

    if (packet.data.empty()) {
        rejectPending();
        return;
    }
    // RtpPacket::data is the packet as it arrived - RTP header included, and with the sender's trailing
    // padding - so the AV1 payload starts at payloadOffset and stops paddingBytes early. A hand-built
    // packet leaves both at zero, which is why the two input styles now agree (review 02#7).
    const std::size_t payloadOffset =
        packet.payloadOffset <= packet.data.size() ? packet.payloadOffset : packet.data.size();
    const std::size_t available = packet.data.size() - payloadOffset;
    const std::size_t payloadLength =
        available - std::min(packet.paddingBytes, available);
    if (payloadLength == 0) {
        rejectPending();
        return;
    }
    const std::uint8_t *payload = packet.data.data() + payloadOffset;

    const std::uint8_t aggregationHeader = payload[0];
    const bool startsFragment = (aggregationHeader & 0x80) != 0;  // Z
    const bool endsFragment = (aggregationHeader & 0x40) != 0;    // Y
    const int numObus = (aggregationHeader & 0x30) >> 4;           // W
    const bool newCodedVideoSequence = (aggregationHeader & 0x08) != 0;  // N

    if (newCodedVideoSequence && startsFragment) {
        rejectPending();  // a coded video sequence cannot start inside a fragment
        return;
    }
    if (startsFragment != expectContinuesObu_) {
        rejectPending();  // the previous packet's Y bit disagrees with this packet's Z bit
        return;
    }

    if (!pendingUnit_.has_value()) {
        Av1AccessUnit unit;
        unit.timestamp = packet.timestamp;
        unit.keyframe = newCodedVideoSequence;
        pendingUnit_ = std::move(unit);
    }

    if (payloadLength == 1) {
        // A header-only packet declares an empty OBU. That is malformed on its own, and it is also how a
        // unit that already holds OBUs gets finished off: returning early here let the marker emit those
        // OBUs as if the unit were complete (review 02#6). Poison the unit regardless of what it holds.
        rejectPending();
        return;
    }

    std::size_t position = 1;
    int index = 1;
    while (position < payloadLength) {
        std::uint64_t fragmentSize = 0;
        // With W counted, the last element carries no length field.
        const bool hasFragmentSize = numObus == 0 || index != numObus;
        if (hasFragmentSize) {
            if (!readLeb128(payload, payloadLength, position, fragmentSize)) {
                rejectPending();
                return;
            }
            if (fragmentSize > payloadLength - position) {
                rejectPending();
                return;
            }
        } else {
            fragmentSize = payloadLength - position;
        }

        if (obuOpen_ && (index > 1 || !startsFragment)) {
            // A new OBU begins: the accumulated one is complete, so validate and normalise it.
            if (!finalizeObu(*pendingUnit_)) {
                rejectPending();
                return;
            }
        }
        obuOpen_ = true;
        pending_.insert(pending_.end(), payload + position, payload + position + fragmentSize);
        position += static_cast<std::size_t>(fragmentSize);
        ++index;
    }
    if (numObus != 0 && index - 1 != numObus) {
        // WebRTC stops at the end of the payload instead of rejecting here; a third-party encoder
        // disagreeing about W must not kill a decodable unit, so it is counted and tolerated.
        ++wMismatches_;
    }

    expectContinuesObu_ = endsFragment;
    if (packet.marker && !expectContinuesObu_) {
        finalizeUnit();
    }
}

bool Av1Depacketizer::finalizeObu(Av1AccessUnit &unit)
{
    if (pending_.empty()) {
        return false;  // an OBU element with no bytes cannot become an OBU
    }
    std::size_t position = 0;
    const std::uint8_t obuHeader = pending_[position++];
    if ((obuHeader & kObuExtensionBit) != 0) {
        if (position >= pending_.size()) {
            return false;  // extension flag without the extension byte
        }
        ++position;
    }
    const std::size_t payloadStart = position;
    std::size_t payloadSize = 0;
    if ((obuHeader & kObuSizePresentBit) != 0) {
        std::uint64_t declared = 0;
        if (!readLeb128(pending_.data(), pending_.size(), position, declared)) {
            return false;
        }
        if (declared != pending_.size() - position) {
            return false;  // the sender's size disagrees with the bytes it sent
        }
        payloadSize = static_cast<std::size_t>(declared);
    } else {
        payloadSize = pending_.size() - payloadStart;
    }

    // Normalised output: the size field is always present, so the decoder never has to guess where
    // an OBU ends. The sender was told to clear it (spec 4.5).
    unit.data.push_back(static_cast<std::uint8_t>(obuHeader | kObuSizePresentBit));
    if ((obuHeader & kObuExtensionBit) != 0) {
        unit.data.push_back(pending_[1]);
    }
    appendLeb128(unit.data, payloadSize);
    unit.data.insert(unit.data.end(),
                     pending_.begin() + static_cast<std::ptrdiff_t>(position), pending_.end());
    pending_.clear();
    obuOpen_ = false;
    return true;
}

void Av1Depacketizer::finalizeUnit()
{
    if (!pendingUnit_.has_value()) {
        return;
    }
    Av1AccessUnit &unit = *pendingUnit_;
    const bool obuValid = obuOpen_ ? finalizeObu(unit) : true;
    // One drop path: a malformed OBU, a unit that ended mid-fragment, and a unit with nothing but an
    // aggregation header are all "not decodable", and all three ask for a keyframe.
    const bool complete = obuValid && !expectContinuesObu_ && !unit.data.empty();
    if (!complete) {
        ++dropped_;
        keyframeRequested_ = true;
    } else {
        ready_.push_back(std::move(unit));
        ++assembled_;
    }
    pendingUnit_.reset();
    pending_.clear();
    obuOpen_ = false;
    expectContinuesObu_ = false;
}

std::optional<Av1AccessUnit> Av1Depacketizer::pop()
{
    if (ready_.empty()) {
        return std::nullopt;
    }
    Av1AccessUnit unit = std::move(ready_.front());
    ready_.erase(ready_.begin());
    return unit;
}

void Av1Depacketizer::flush()
{
    finalizeUnit();
    poisonedTimestamp_.reset();
}

std::uint64_t Av1Depacketizer::droppedAccessUnits() const
{
    return dropped_;
}

std::uint64_t Av1Depacketizer::assembledAccessUnits() const
{
    return assembled_;
}

std::uint64_t Av1Depacketizer::wCountMismatches() const
{
    return wMismatches_;
}

bool Av1Depacketizer::takeKeyframeRequest()
{
    const bool requested = keyframeRequested_;
    keyframeRequested_ = false;
    return requested;
}

}  // namespace versus::receiver

#include "versus/receiver/av1_depacketizer.h"

#include <string>
#include <utility>

namespace versus::receiver {

namespace {

constexpr std::uint8_t kObuExtensionBit = 0x04;
constexpr std::uint8_t kObuSizePresentBit = 0x02;
// A leb128 size field that runs past eight bytes is malformed by construction.
constexpr int kMaxLeb128Bytes = 8;

bool readLeb128(const std::vector<std::uint8_t> &buffer, std::size_t &position, std::uint64_t &value)
{
    value = 0;
    int shift = 0;
    int count = 0;
    while (true) {
        if (position >= buffer.size() || count >= kMaxLeb128Bytes) {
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
}

void Av1Depacketizer::push(const RtpPacket &packet)
{
    if (packet.data.empty()) {
        rejectPending();
        return;
    }
    // A new timestamp closes the previous temporal unit before this packet is parsed, which is the
    // documented fallback when the marker packet was lost.
    if (pendingUnit_.has_value() && pendingUnit_->timestamp != packet.timestamp) {
        finalizeUnit();
    }

    const std::vector<std::uint8_t> &payload = packet.data;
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

    if (payload.size() == 1) {
        if (numObus != 1) {
            rejectPending();
            return;
        }
        expectContinuesObu_ = endsFragment;
        // An empty declaration: no OBU bytes were accumulated, so the unit is caught at assembly.
        if (packet.marker && !expectContinuesObu_) {
            finalizeUnit();
        }
        return;
    }

    std::size_t position = 1;
    int index = 1;
    while (position < payload.size()) {
        std::uint64_t fragmentSize = 0;
        // With W counted, the last element carries no length field.
        const bool hasFragmentSize = numObus == 0 || index != numObus;
        if (hasFragmentSize) {
            if (!readLeb128(payload, position, fragmentSize)) {
                rejectPending();
                return;
            }
            if (fragmentSize > payload.size() - position) {
                rejectPending();
                return;
            }
        } else {
            fragmentSize = payload.size() - position;
        }

        if (obuOpen_ && (index > 1 || !startsFragment)) {
            // A new OBU begins: the accumulated one is complete, so validate and normalise it.
            if (!finalizeObu(*pendingUnit_)) {
                rejectPending();
                return;
            }
        }
        obuOpen_ = true;
        pending_.insert(pending_.end(), payload.begin() + static_cast<std::ptrdiff_t>(position),
                        payload.begin() + static_cast<std::ptrdiff_t>(position + fragmentSize));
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
        if (!readLeb128(pending_, position, declared)) {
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

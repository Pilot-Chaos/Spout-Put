#include "versus/receiver/rtp_reorder.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace versus::receiver {

namespace {

// The operator setting ranges over 0-250 ms; clamping here keeps a bad value from either stalling
// the stream or turning the window into a truncation machine.
constexpr int kMaxBufferMs = 250;

// A lost burst can leave thousands of sequence numbers missing. Asking for a few hundred is enough
// to recover a keyframe-sized frame; asking for all of them floods the return path with RTCP.
constexpr std::int64_t kMaxNackPerGap = 64;

// Internal: only this file parses a header offset (the parser, the RTX rewrite and the NAL-start
// test). Nothing outside the buffer needs it, so it stays out of the header.
std::size_t rtpHeaderLength(const std::uint8_t *data, std::size_t size)
{
    if (size < 12) {
        return 0;
    }
    std::size_t headerSize = 12 + 4 * std::size_t(data[0] & 0x0F);
    if ((data[0] & 0x10) != 0) {  // header extension
        if (size < headerSize + 4) {
            return 0;
        }
        const std::size_t words =
            (std::size_t(data[headerSize + 2]) << 8) | std::size_t(data[headerSize + 3]);
        headerSize += 4 + 4 * words;
    }
    return headerSize <= size ? headerSize : 0;
}

}  // namespace

std::optional<RtpPacket> parseRtpPacket(const std::uint8_t *data, std::size_t size,
                                        std::int64_t arrivalMs)
{
    if (data == nullptr || size < 12) {
        return std::nullopt;
    }
    if ((data[0] >> 6) != 2) {  // version must be 2
        return std::nullopt;
    }
    const std::size_t headerSize = rtpHeaderLength(data, size);
    if (headerSize == 0) {
        return std::nullopt;
    }

    RtpPacket packet;
    packet.sequenceNumber = static_cast<std::uint16_t>((std::uint16_t(data[2]) << 8) | data[3]);
    packet.timestamp = (std::uint32_t(data[4]) << 24) | (std::uint32_t(data[5]) << 16) |
                       (std::uint32_t(data[6]) << 8) | std::uint32_t(data[7]);
    packet.ssrc = (std::uint32_t(data[8]) << 24) | (std::uint32_t(data[9]) << 16) |
                  (std::uint32_t(data[10]) << 8) | std::uint32_t(data[11]);
    packet.marker = (data[1] & 0x80) != 0;
    packet.payloadType = static_cast<std::uint8_t>(data[1] & 0x7F);
    packet.arrivalMs = arrivalMs;
    packet.data.assign(data, data + size);

    // The payload is not `data`: it starts after the header and, when the P bit is set, ends padding
    // bytes early (RFC 3550: the last byte counts how many trailing bytes, that byte included, are
    // padding). Recording both here is what lets a payload parser treat a wire packet and a hand-built
    // one the same way.
    packet.payloadOffset = headerSize;
    if ((data[0] & 0x20) != 0) {  // P bit
        const std::size_t padding = packet.data.back();
        const std::size_t payload = size - headerSize;
        if (padding == 0 || padding > payload) {
            return std::nullopt;
        }
        packet.paddingBytes = padding;
    }
    return packet;
}

void RtpReorderBuffer::setBufferMs(int ms)
{
    bufferMs_ = std::clamp(ms, 0, kMaxBufferMs);
}

int RtpReorderBuffer::bufferMs() const { return bufferMs_; }

void RtpReorderBuffer::setRttMs(int rttMs)
{
    rttMs_ = std::clamp(rttMs, 0, 5000);
}

int RtpReorderBuffer::rttMs() const { return rttMs_; }

void RtpReorderBuffer::setRecoveryFloorEnabled(bool enabled)
{
    recoveryFloorEnabled_ = enabled;
}

bool RtpReorderBuffer::recoveryFloorEnabled() const { return recoveryFloorEnabled_; }

int RtpReorderBuffer::effectiveRecoveryWindowMs() const
{
    if (!recoveryFloorEnabled_ && rttMs_ <= 0) {
        return bufferMs_;
    }
    const int rtt = rttMs_ > 0 ? rttMs_ : observedRtxRttMs_;
    const int floor = rtt > 0 ? std::clamp((rtt * 5) / 2 + 150, 150, 1400) : 450;
    return std::max(bufferMs_, floor);
}

void RtpReorderBuffer::setRtxPayloadType(std::uint8_t rtxPayloadType,
                                         std::uint8_t mediaPayloadType)
{
    rtxPayloadType_ = rtxPayloadType;
    mediaPayloadType_ = mediaPayloadType;
}

void RtpReorderBuffer::push(RtpPacket packet) { accept(std::move(packet)); }

void RtpReorderBuffer::pushRtx(RtpPacket packet)
{
    // Without the negotiated mapping an RTX packet cannot be turned back into a media packet, and
    // accepting it as-is would inject a sequence number from the retransmission stream into the
    // media stream. Drop it instead.
    if (rtxPayloadType_ == 0 || mediaPayloadType_ == 0 ||
        packet.payloadType != rtxPayloadType_) {
        return;
    }
    const std::size_t headerSize = rtpHeaderLength(packet.data.data(), packet.data.size());
    if (headerSize == 0) {
        return;
    }
    // Padding is part of the packet but not part of the payload; a probe may consist of nothing but
    // padding, and it carries no media to restore.
    std::size_t paddingSize = 0;
    if ((packet.data[0] & 0x20) != 0) {
        paddingSize = packet.data.back();
        if (paddingSize == 0 || headerSize + paddingSize > packet.data.size()) {
            return;
        }
    }
    const std::size_t payloadSize = packet.data.size() - headerSize - paddingSize;
    if (payloadSize <= 2) {
        // Only the original sequence number: a keepalive or a padding-only probe, never a frame.
        return;
    }

    const std::uint16_t original = static_cast<std::uint16_t>(
        (std::uint16_t(packet.data[headerSize]) << 8) | packet.data[headerSize + 1]);
    const std::int64_t originalExtended =
        hasHighest_ ? extend(original) : std::int64_t(original);
    std::optional<std::int64_t> firstNackMs;
    if (const auto missingIt = missing_.find(originalExtended); missingIt != missing_.end()) {
        firstNackMs = missingIt->second.firstNackMs;
    }
    const std::int64_t rtxArrivalMs = packet.arrivalMs;

    packet.sequenceNumber = original;
    packet.payloadType = mediaPayloadType_;
    packet.data[1] = static_cast<std::uint8_t>((packet.data[1] & 0x80) | mediaPayloadType_);
    packet.data[2] = static_cast<std::uint8_t>(original >> 8);
    packet.data[3] = static_cast<std::uint8_t>(original & 0xFF);

    // Drop the two-byte original sequence number, which is an RTX header, not media payload. The
    // padding tail stays where it is, so the P bit and its length byte still agree.
    packet.data.erase(packet.data.begin() + std::ptrdiff_t(headerSize),
                      packet.data.begin() + std::ptrdiff_t(headerSize + 2));
    // Count only what the frame actually took. A late or duplicate RTX packet used to inflate this
    // before accept() had a say (review 02#16).
    if (accept(std::move(packet))) {
        ++rtxPacketsRestored_;
        if (firstNackMs.has_value()) {
            const std::int64_t sample = rtxArrivalMs - *firstNackMs;
            if (sample >= 5 && sample <= 2500) {
                observedRtxRttMs_ =
                    observedRtxRttMs_ <= 0
                        ? static_cast<int>(sample)
                        : static_cast<int>(std::llround(0.7 * observedRtxRttMs_ +
                                                        0.3 * static_cast<double>(sample)));
            }
        }
    }
}

std::int64_t RtpReorderBuffer::extend(std::uint16_t sequenceNumber)
{
    // The 16-bit difference makes a rollover and a small reordering look the same, which is what the
    // RTP sequence space promises. Signed, because a late packet is a negative difference.
    const auto base = static_cast<std::uint16_t>(highestExtended_ & 0xFFFF);
    const auto delta = static_cast<std::int16_t>(std::uint16_t(sequenceNumber - base));
    return highestExtended_ + delta;
}

std::int64_t RtpReorderBuffer::unwrapTimestamp(std::uint32_t timestamp)
{
    if (!hasTimestamp_) {
        hasTimestamp_ = true;
        lastTimestamp_ = timestamp;
        return lastTimestamp_;
    }
    // Unwrap against the previous timestamp: the 32-bit difference covers the 13-hour wrap.
    const auto delta = static_cast<std::int32_t>(timestamp - std::uint32_t(lastTimestamp_));
    const std::int64_t extended = lastTimestamp_ + delta;
    if (extended > lastTimestamp_) {
        lastTimestamp_ = extended;
    }
    return extended;
}

bool RtpReorderBuffer::accept(RtpPacket packet)
{
    const bool first = !hasHighest_;
    const std::int64_t extended =
        first ? std::int64_t(packet.sequenceNumber) : extend(packet.sequenceNumber);

    // A packet for a frame that is already gone is late, and one we still hold is a duplicate.
    // Neither may be pushed into a frame twice: the depacketizer would produce a longer NAL than the
    // encoder did.
    if (hasNextExpected_ && extended < nextExpectedExtended_) {
        ++lateDropped_;
        return false;
    }
    if (packets_.find(extended) != packets_.end()) {
        ++duplicatesDropped_;
        return false;
    }

    if (first) {
        // The stream starts mid-GOP or at a keyframe; either way nothing is decodable until an IDR
        // arrives, so ask for one. The first packet also settles where the next frame must start.
        hasHighest_ = true;
        highestExtended_ = extended;
        hasNextExpected_ = true;
        nextExpectedExtended_ = extended;
        requestKeyframe();
    } else {
        if (extended - highestExtended_ > 1) {
            noteGap(highestExtended_ + 1, extended - 1, packet.arrivalMs);
        }
        if (extended > highestExtended_) {
            highestExtended_ = extended;
        }
    }
    missing_.erase(extended);

    const std::int64_t timestamp = unwrapTimestamp(packet.timestamp);
    auto [frame, inserted] = frames_.try_emplace(timestamp);
    if (inserted) {
        frame->second.firstArrivalMs = packet.arrivalMs;
    }
    frame->second.sequences.push_back(extended);
    if (packet.marker) {
        frame->second.markerSeen = true;
    }
    const std::int64_t nowMs = packet.arrivalMs;
    packets_.emplace(extended, std::move(packet));

    collect(nowMs);
    return true;
}

void RtpReorderBuffer::noteGap(std::int64_t from, std::int64_t to, std::int64_t nowMs)
{
    const std::int64_t last = std::min<std::int64_t>(to, from + kMaxNackPerGap - 1);
    for (std::int64_t sequence = from; sequence <= last; ++sequence) {
        if (missing_.try_emplace(sequence, MissingPacket{nowMs, nowMs, 0}).second) {
            nacks_.push_back(static_cast<std::uint16_t>(sequence & 0xFFFF));
        }
    }
}

std::int64_t RtpReorderBuffer::frameHighest(const FrameState &state) const
{
    return state.sequences.empty()
               ? nextExpectedExtended_ - 1
               : *std::max_element(state.sequences.begin(), state.sequences.end());
}

bool RtpReorderBuffer::packetStartsNalUnit(const RtpPacket &packet) const
{
    // Codec-agnostic test: a packet that is a *continuation* fragment in either H.264 or H.265
    // cannot begin an access unit. A real fragment always matches its own codec's pattern, so a
    // frame whose first received packet is a continuation is provably missing its head. A unit start
    // that happens to match the other codec's continuation pattern is held conservatively and
    // repaired by a keyframe, which is the safe direction.
    const std::size_t headerSize = rtpHeaderLength(packet.data.data(), packet.data.size());
    if (headerSize == 0 || packet.data.size() <= headerSize) {
        return false;
    }
    const std::uint8_t *payload = packet.data.data() + headerSize;
    const std::size_t size = packet.data.size() - headerSize;

    // H.264 FU-A/FU-B: the start bit is bit 7 of the second payload byte.
    const std::uint8_t h264Type = static_cast<std::uint8_t>(payload[0] & 0x1F);
    if (h264Type == 28 || h264Type == 29) {
        return size >= 2 && (payload[1] & 0x80) != 0;
    }
    // H.265 FU: NAL type 49, start bit in the third payload byte (after the two-byte NAL header).
    const std::uint8_t h265Type = static_cast<std::uint8_t>((payload[0] >> 1) & 0x3F);
    if (h265Type == 49) {
        return size >= 3 && (payload[2] & 0x80) != 0;
    }
    return true;
}

bool RtpReorderBuffer::isComplete(const FrameState &state) const
{
    if (!state.markerSeen || state.sequences.empty()) {
        return false;
    }
    const auto [lowest, highest] =
        std::minmax_element(state.sequences.begin(), state.sequences.end());
    if (*highest - *lowest + 1 != std::int64_t(state.sequences.size())) {
        return false;  // a hole inside the frame
    }
    // Strict: a frame that does not start where the previous one ended waits for its head. This runs
    // on arrival, so deciding a re-anchor here would bypass bufferMs_ - packets still in flight would
    // be dropped as late. collect() applies the NAL-start re-anchor once the window has expired.
    return !hasNextExpected_ || *lowest == nextExpectedExtended_;
}

void RtpReorderBuffer::collect(std::int64_t nowMs)
{
    for (;;) {
        if (frames_.empty()) {
            return;
        }
        auto frame = frames_.begin();  // lowest timestamp: frames leave in presentation order
        const bool complete = isComplete(frame->second);
        // A frame is only ever expired by a LATER FRAME, never by another packet of its own: with a
        // zero buffer the very next packet of the same frame would otherwise expire it mid-frame
        // (its arrivalMs is already 1 ms past the first packet's), losing the tail and raising a PLI
        // for a frame that was arriving normally. With a window, a packet that arrives bufferMs after
        // the frame started also counts as "later".
        const int recoveryWindowMs = effectiveRecoveryWindowMs();
        const bool adaptive = recoveryFloorEnabled_ || rttMs_ > 0;
        const bool zeroWindow = recoveryWindowMs <= 0;
        const bool newerFrameWaiting = std::next(frame) != frames_.end();
        // A frame that has neither seen its marker nor been superseded by a newer frame is still
        // actively arriving (e.g. a paced keyframe taking longer than bufferMs_ on the wire). Never
        // let a frame's own in-flight packets expire it before its marker arrives.
        const bool canExpire = newerFrameWaiting || frame->second.markerSeen;
        if (!complete && canExpire && frame->second.waitStartMs < 0) {
            frame->second.waitStartMs = adaptive ? nowMs : frame->second.firstArrivalMs;
        }
        const bool expired =
            !complete && canExpire &&
            (zeroWindow ? newerFrameWaiting
                        : (nowMs > frame->second.waitStartMs &&
                           (nowMs - frame->second.waitStartMs) >= recoveryWindowMs));
        if (!complete && !expired) {
            if (adaptive && !missing_.empty()) {
                const int rtt = rttMs_ > 0 ? rttMs_ : observedRtxRttMs_;
                const std::int64_t reNackIntervalMs =
                    std::clamp(rtt > 0 ? rtt + 50 : 140, 80, 350);
                std::int64_t limit = frameHighest(frame->second);
                if (newerFrameWaiting) {
                    const auto &nextSeqs = std::next(frame)->second.sequences;
                    if (!nextSeqs.empty()) {
                        const std::int64_t nextMin =
                            *std::min_element(nextSeqs.begin(), nextSeqs.end());
                        limit = std::max(limit, nextMin - 1);
                    }
                }
                for (auto &[seq, entry] : missing_) {
                    if (seq > limit) {
                        break;
                    }
                    if (entry.retries < 3 && nowMs - entry.lastNackMs >= reNackIntervalMs &&
                        nacks_.size() < static_cast<std::size_t>(kMaxNackPerGap)) {
                        nacks_.push_back(static_cast<std::uint16_t>(seq & 0xFFFF));
                        entry.lastNackMs = nowMs;
                        ++entry.retries;
                    }
                }
            }
            return;
        }

        // The frame has waited out the window, or is whole. If it was held only because it does not
        // start at the anchor, the first packet decides whether the missing sequences were this
        // frame's head or an earlier frame lost whole (including its marker): a packet that begins a
        // NAL unit begins an access unit, so the frame is whole and may re-anchor. A continuation
        // fragment means the head is gone and the frame really is truncated.
        bool reanchored = false;
        if (expired && frame->second.markerSeen) {
            const auto [lowest, highest] =
                std::minmax_element(frame->second.sequences.begin(), frame->second.sequences.end());
            const bool contiguous =
                *highest - *lowest + 1 == std::int64_t(frame->second.sequences.size());
            const auto first = packets_.find(*lowest);
            reanchored = contiguous && first != packets_.end() &&
                         packetStartsNalUnit(first->second);
        }
        const bool whole = complete || reanchored;

        RtpFrame ready;
        ready.timestamp = 0;
        ready.complete = whole;
        std::vector<std::pair<std::int64_t, RtpPacket>> ordered;
        for (const std::int64_t sequence : frame->second.sequences) {
            const auto packet = packets_.find(sequence);
            if (packet == packets_.end()) {
                continue;
            }
            ordered.emplace_back(sequence, std::move(packet->second));
            packets_.erase(packet);
        }
        std::sort(ordered.begin(), ordered.end(),
                  [](const auto &left, const auto &right) { return left.first < right.first; });
        for (auto &entry : ordered) {
            if (ready.packets.empty()) {
                ready.payloadType = entry.second.payloadType;
                ready.timestamp = entry.second.timestamp;
            }
            ready.packets.push_back(std::move(entry.second));
        }

        if (!whole) {
            ++framesLost_;
            requestKeyframe();
        }
        if (!ready.packets.empty()) {
            // Everything up to the end of this frame is settled: the next frame must start after it.
            nextExpectedExtended_ = frameHighest(frame->second) + 1;
            hasNextExpected_ = true;
            missing_.erase(missing_.begin(), missing_.lower_bound(nextExpectedExtended_));
            ready_.push_back(std::move(ready));
        }
        frames_.erase(frame);
    }
}

std::vector<RtpFrame> RtpReorderBuffer::takeFrames()
{
    std::vector<RtpFrame> frames;
    frames.reserve(ready_.size());
    while (!ready_.empty()) {
        frames.push_back(std::move(ready_.front()));
        ready_.pop_front();
    }
    return frames;
}

void RtpReorderBuffer::expire(std::int64_t nowMs)
{
    collect(nowMs);
}

std::vector<std::uint16_t> RtpReorderBuffer::takeNackSequenceNumbers()
{
    std::vector<std::uint16_t> nacks(nacks_.begin(), nacks_.end());
    nacks_.clear();
    return nacks;
}

bool RtpReorderBuffer::takeKeyframeRequest()
{
    if (!keyframeWanted_) {
        return false;
    }
    keyframeWanted_ = false;
    return true;
}

void RtpReorderBuffer::requestKeyframe() { keyframeWanted_ = true; }

std::uint64_t RtpReorderBuffer::lateDropped() const { return lateDropped_; }

std::uint64_t RtpReorderBuffer::duplicatesDropped() const { return duplicatesDropped_; }

std::uint64_t RtpReorderBuffer::framesLost() const { return framesLost_; }

std::uint64_t RtpReorderBuffer::rtxPacketsRestored() const { return rtxPacketsRestored_; }

void RtpReorderBuffer::reset()
{
    hasHighest_ = false;
    highestExtended_ = 0;
    hasNextExpected_ = false;
    nextExpectedExtended_ = 0;
    hasTimestamp_ = false;
    lastTimestamp_ = 0;
    frames_.clear();
    packets_.clear();
    ready_.clear();
    missing_.clear();
    nacks_.clear();
    keyframeWanted_ = false;
    lateDropped_ = 0;
    duplicatesDropped_ = 0;
    framesLost_ = 0;
    rtxPacketsRestored_ = 0;
    observedRtxRttMs_ = 0;
}

}  // namespace versus::receiver
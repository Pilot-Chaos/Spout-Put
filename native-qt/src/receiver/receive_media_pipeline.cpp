#include "versus/receiver/receive_media_pipeline.h"

#include <rtc/h264rtpdepacketizer.hpp>
#include <rtc/h265rtpdepacketizer.hpp>
#include <rtc/mediahandler.hpp>
#include <rtc/message.hpp>
#include <rtc/rtp.hpp>
#include <rtc/track.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <utility>

namespace versus::receiver {

namespace {

// One keyframe request per window: two frames lost inside it are one repair problem, and a burst of
// PLIs only asks the sender for keyframes it cannot deliver any faster.
constexpr std::int64_t kPliIntervalMs = 300;

// One RTCP packet carries at most this many sequence numbers. Beyond it the return path is the
// bottleneck, and a couple of hundred candidates already cover a keyframe-sized frame.
constexpr std::size_t kMaxNackPerRtcp = 128;

std::int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Walks the Annex B start codes and reports whether any NAL in the access unit starts a new
// sequence. H.264: IDR slice (5) or SPS (7). H.265: an IRAP VCL slice, whose NAL types are 16-23;
// the check accepts 16-21 and leaves the reserved 22-23 alone, and the parameter sets 32-34 are not
// counted here.
bool h264ContainsKeyframe(const std::vector<std::uint8_t> &data)
{
    for (std::size_t i = 0; i + 3 < data.size(); ++i) {
        if (data[i] != 0 || data[i + 1] != 0) {
            continue;
        }
        if (data[i + 2] == 1) {
            const std::uint8_t type = static_cast<std::uint8_t>(data[i + 3] & 0x1F);
            if (type == 5 || type == 7) {
                return true;
            }
        } else if (i + 4 < data.size() && data[i + 2] == 0 && data[i + 3] == 1) {
            const std::uint8_t type = static_cast<std::uint8_t>(data[i + 4] & 0x1F);
            if (type == 5 || type == 7) {
                return true;
            }
        }
    }
    return false;
}

bool h265ContainsKeyframe(const std::vector<std::uint8_t> &data)
{
    for (std::size_t i = 0; i + 3 < data.size(); ++i) {
        if (data[i] != 0 || data[i + 1] != 0) {
            continue;
        }
        std::size_t header = 0;
        if (data[i + 2] == 1) {
            header = i + 3;
        } else if (i + 4 < data.size() && data[i + 2] == 0 && data[i + 3] == 1) {
            header = i + 4;
        } else {
            continue;
        }
        if (header < data.size()) {
            const std::uint8_t type = static_cast<std::uint8_t>((data[header] >> 1) & 0x3F);
            if (type >= 16 && type <= 21) {
                return true;
            }
        }
    }
    return false;
}

}  // namespace

struct ReceiveMediaPipeline::Impl {
    Impl(ReceiveCodec codec, std::size_t maxQueuedAccessUnits)
        : codec(codec), maxQueued(maxQueuedAccessUnits)
    {
        depacketizer = makeDepacketizer();
    }

    std::shared_ptr<rtc::MediaHandler> makeDepacketizer() const;

    void push(const std::uint8_t *data, std::size_t size, std::int64_t arrivalMs);
    void depacketize(RtpFrame &frame);
    // Feedback is collected while the state is locked and delivered after the lock is released, so a
    // sink may call back into the pipeline without deadlocking on a non-recursive mutex.
    void flushFeedback(std::vector<rtc::message_ptr> &outbox);
    void sendPli(std::vector<rtc::message_ptr> &outbox);
    void sendNack(const std::vector<std::uint16_t> &sequences,
                  std::vector<rtc::message_ptr> &outbox);
    void deliverAll(const std::vector<rtc::message_ptr> &outbox);
    void deliver(const rtc::message_ptr &message);
    void beginBurst(const rtc::message_callback &send);
    void endBurst();
    std::uint32_t ssrc() const;

    ReceiveCodec codec;
    std::size_t maxQueued;
    RtpReorderBuffer buffer;
    std::shared_ptr<rtc::MediaHandler> depacketizer;
    std::deque<AccessUnit> queue;
    std::function<void(std::vector<std::uint8_t>)> sink;
    rtc::message_callback feedbackSender;  // valid only inside a track callback
    std::weak_ptr<rtc::Track> track;
    std::shared_ptr<rtc::MediaHandler> handler;
    std::shared_ptr<rtc::MediaHandler> previousHandler;  // the track's handler before attach()
    std::uint32_t lastSsrc = 0;

    // pushRtp runs on libdatachannel's RTC thread while popAccessUnit and the metric getters run on
    // the worker's decode thread. One lock per frame is irrelevant next to a decode, so the whole
    // pipeline state is serialised rather than reasoned about.
    mutable std::mutex mutex;
    std::uint8_t rtxPayloadType = 0;
    std::int64_t lastArrivalMs = 0;
    std::int64_t lastPliMs = 0;
    bool pliSent = false;
    std::uint64_t keyframeRequests = 0;
    std::uint64_t nackPacketsSent = 0;
    std::uint64_t droppedAccessUnits = 0;
    std::uint64_t depacketizerRestarts = 0;
    std::uint64_t feedbackFailures = 0;
};

std::shared_ptr<rtc::MediaHandler> ReceiveMediaPipeline::Impl::makeDepacketizer() const
{
    if (codec == ReceiveCodec::H265) {
        return std::make_shared<rtc::H265RtpDepacketizer>();
    }
    if (codec == ReceiveCodec::AV1) {
        // AV1 has no libdatachannel depacketizer; Av1Depacketizer assembles it instead. Returning
        // null keeps depacketize() from pretending, and codecRefusal() names the reason.
        return nullptr;
    }
    return std::make_shared<rtc::H264RtpDepacketizer>();
}


std::uint32_t ReceiveMediaPipeline::Impl::ssrc() const
{
    // A PLI or NACK with the wrong SSRC is ignored by the sender, so fall back to the only stream
    // this pipeline ever sees.
    return lastSsrc;
}

void ReceiveMediaPipeline::Impl::push(const std::uint8_t *data, std::size_t size,
                                      std::int64_t arrivalMs)
{
    auto packet = parseRtpPacket(data, size, arrivalMs);
    if (!packet) {
        return;
    }

    std::vector<rtc::message_ptr> outbox;
    {
        std::lock_guard lock(mutex);
        lastArrivalMs = std::max(lastArrivalMs, arrivalMs);
        const bool isRtx = rtxPayloadType != 0 && packet->payloadType == rtxPayloadType;
        // Feedback must quote the media SSRC. A retransmission carries its own SSRC, and a PLI or
        // NACK naming it is ignored by the sender.
        if (!isRtx) {
            lastSsrc = packet->ssrc;
        }
        if (isRtx) {
            buffer.pushRtx(std::move(*packet));
        } else {
            buffer.push(std::move(*packet));
        }

        for (RtpFrame &frame : buffer.takeFrames()) {
            depacketize(frame);
        }
        flushFeedback(outbox);
    }
    deliverAll(outbox);
}

void ReceiveMediaPipeline::Impl::depacketize(RtpFrame &frame)
{
    if (!depacketizer) {
        // AV1: Av1Depacketizer owns this stream. Feeding nothing here keeps the reorder buffer's
        // feedback useful without pretending to depacketize.
        return;
    }
    // An incomplete frame would only teach the depacketizer a broken NAL, and its own buffer emits a
    // partial frame when the timestamp changes; skip it and let the next frame start clean instead.
    // The keyframe request raised by the buffer repairs the stream.
    if (!frame.complete || frame.packets.empty()) {
        return;
    }

    const rtc::message_callback noop = [](const rtc::message_ptr &) {};
    rtc::message_vector messages;
    messages.reserve(frame.packets.size());
    for (const RtpPacket &packet : frame.packets) {
        auto message = rtc::make_message(packet.data.size());
        if (!packet.data.empty()) {
            std::memcpy(message->data(), packet.data.data(), packet.data.size());
        }
        messages.push_back(std::move(message));
    }

    try {
        depacketizer->incoming(messages, noop);
    } catch (const std::exception &) {
        // A malformed access unit (a STAP-A length past the payload, a truncated NAL) throws from
        // inside reassemble() and leaves the depacketizer's own buffer holding this timestamp.
        // Catching alone would wedge the stream, so rebuild it and ask for a keyframe: only an IDR
        // can follow a frame the decoder never sees.
        depacketizer = makeDepacketizer();
        ++depacketizerRestarts;
        buffer.requestKeyframe();
        return;
    }

    for (const auto &message : messages) {
        if (!message || message->type == rtc::Message::Control || message->empty()) {
            continue;
        }
        AccessUnit unit;
        const auto *begin = reinterpret_cast<const std::uint8_t *>(message->data());
        unit.data.assign(begin, begin + message->size());
        unit.timestamp = frame.timestamp;
        unit.payloadType = frame.payloadType;
        unit.arrivalMs = frame.packets.front().arrivalMs;
        unit.keyframe = codec == ReceiveCodec::H265 ? h265ContainsKeyframe(unit.data)
                                                   : h264ContainsKeyframe(unit.data);
        queue.push_back(std::move(unit));
        if (queue.size() > maxQueued) {
            queue.pop_front();
            ++droppedAccessUnits;
        }
    }
}

void ReceiveMediaPipeline::Impl::flushFeedback(std::vector<rtc::message_ptr> &outbox)
{
    // Before the first media packet there is no SSRC to name, and a PLI or NACK without one is
    // ignored by the sender. Returning here — before consuming either request — is what keeps the
    // first-packet keyframe request and the gap the RTX packet reported available for the moment the
    // SSRC is known.
    if (lastSsrc == 0) {
        return;
    }
    if (buffer.takeKeyframeRequest()) {
        sendPli(outbox);
    }
    const auto nacks = buffer.takeNackSequenceNumbers();
    if (!nacks.empty()) {
        sendNack(nacks, outbox);
    }
}

void ReceiveMediaPipeline::Impl::sendPli(std::vector<rtc::message_ptr> &outbox)
{
    // Without a media SSRC there is nothing to name; the sender would ignore the packet, and a later
    // request (after the first media packet) is the one that can work.
    if (lastSsrc == 0) {
        return;
    }
    if (pliSent && lastArrivalMs - lastPliMs >= 0 && lastArrivalMs - lastPliMs < kPliIntervalMs) {
        return;
    }
    auto message = rtc::make_message(rtc::RtcpPli::Size(), rtc::Message::Control);
    auto *pli = reinterpret_cast<rtc::RtcpPli *>(message->data());
    pli->preparePacket(ssrc());
    pliSent = true;
    lastPliMs = lastArrivalMs;
    ++keyframeRequests;
    outbox.push_back(std::move(message));
}

void ReceiveMediaPipeline::Impl::sendNack(const std::vector<std::uint16_t> &sequences,
                                          std::vector<rtc::message_ptr> &outbox)
{
    if (lastSsrc == 0) {
        return;
    }
    // Group first, then size the packet from the actual field count: five consecutive numbers are
    // one pid plus a bitmask, not five fields, and the RTCP length has to say so or the sender reads
    // past the packet. The grouping mirrors RtcpNack::addMissingPacket, whose "same field" test is
    // pid <= sequence <= pid + 16.
    struct Field {
        std::uint16_t pid = 0;
        std::uint16_t blp = 0;
    };
    std::vector<std::uint16_t> sorted = sequences;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    if (sorted.size() > kMaxNackPerRtcp) {
        sorted.resize(kMaxNackPerRtcp);
    }

    std::vector<Field> fields;
    for (const std::uint16_t sequence : sorted) {
        if (fields.empty() || sequence < fields.back().pid ||
            int(sequence) - int(fields.back().pid) > 16) {
            fields.push_back(Field{sequence, 0});
            continue;
        }
        if (sequence != fields.back().pid) {
            const auto bit = static_cast<std::uint16_t>(
                1u << (int(sequence) - int(fields.back().pid) - 1));
            fields.back().blp = static_cast<std::uint16_t>(fields.back().blp | bit);
        }
    }

    auto message = rtc::make_message(rtc::RtcpNack::Size(fields.size()), rtc::Message::Control);
    auto *nack = reinterpret_cast<rtc::RtcpNack *>(message->data());
    nack->preparePacket(ssrc(), static_cast<unsigned int>(fields.size()));
    for (std::size_t i = 0; i < fields.size(); ++i) {
        nack->parts[i].setPid(fields[i].pid);
        nack->parts[i].setBlp(fields[i].blp);
    }
    ++nackPacketsSent;
    outbox.push_back(std::move(message));
}

void ReceiveMediaPipeline::Impl::deliverAll(const std::vector<rtc::message_ptr> &outbox)
{
    for (const auto &message : outbox) {
        deliver(message);
    }
}

void ReceiveMediaPipeline::Impl::deliver(const rtc::message_ptr &message)
{
    // Read the callbacks under the lock, then call them without it: a sink may ask the pipeline
    // something, and the mutex is not recursive.
    rtc::message_callback sender;
    std::function<void(std::vector<std::uint8_t>)> sinkCopy;
    {
        std::lock_guard lock(mutex);
        sender = feedbackSender;
        sinkCopy = sink;
    }
    // Inside a track callback the handler's own sender is the authorised path; outside one (tests,
    // and the worker before a track is attached) the sink collects the bytes.
    if (sender) {
        // A throw from the transport callback would otherwise escape into the RTP burst and cost the
        // frames behind this packet. Feedback is best effort: count the failure and carry on.
        try {
            sender(message);
        } catch (const std::exception &) {
            std::lock_guard lock(mutex);
            ++feedbackFailures;
        }
        return;
    }
    if (sinkCopy) {
        const auto *begin = reinterpret_cast<const std::uint8_t *>(message->data());
        sinkCopy(std::vector<std::uint8_t>(begin, begin + message->size()));
    }
}

void ReceiveMediaPipeline::Impl::beginBurst(const rtc::message_callback &send)
{
    std::lock_guard lock(mutex);
    feedbackSender = send;
}

void ReceiveMediaPipeline::Impl::endBurst()
{
    std::lock_guard lock(mutex);
    feedbackSender = nullptr;
}

namespace {

// Forwards a track's RTP into the pipeline. libdatachannel calls this on its RTC worker threads, one
// call per burst of messages, and the send callback is only valid during the call. The Impl stays
// private to the pipeline: this handler only holds the two callables it needs.
class RtpIngestHandler final : public rtc::MediaHandler {
  public:
    using Push = std::function<void(const std::uint8_t *, std::size_t, std::int64_t)>;
    using BindSender = std::function<void(const rtc::message_callback &)>;
    using ReleaseSender = std::function<void()>;

    RtpIngestHandler(Push push, BindSender bindSender, ReleaseSender releaseSender)
        : push_(std::move(push)),
          bindSender_(std::move(bindSender)),
          releaseSender_(std::move(releaseSender))
    {
    }

    void incoming(rtc::message_vector &messages, const rtc::message_callback &send) override
    {
        // The send callback is only valid for the duration of this call. Releasing it in a
        // destructor means an early return or an exception cannot leave a dangling callback bound.
        struct ReleaseGuard {
            ReleaseSender &release;
            ~ReleaseGuard() { release(); }
        } guard{releaseSender_};
        bindSender_(send);

        const std::int64_t arrivalMs = nowMs();
        rtc::message_vector remaining;
        for (auto &message : messages) {
            if (!message) {
                continue;
            }
            // Control (RTCP) is left in the vector. Dispatch is tail-first, so a handler the track
            // already had (an RTCP receiving session, for example) has already seen the raw reports
            // on its way in; what is left here reaches the track's own message callback.
            if (message->type == rtc::Message::Control) {
                remaining.push_back(std::move(message));
                continue;
            }
            if (message->empty()) {
                continue;
            }
            push_(reinterpret_cast<const std::uint8_t *>(message->data()), message->size(),
                  arrivalMs);
        }
        // The RTP was consumed here; the depacketized access units leave through popAccessUnit().
        messages.swap(remaining);
    }

  private:
    Push push_;
    BindSender bindSender_;
    ReleaseSender releaseSender_;
};

}  // namespace

ReceiveMediaPipeline::ReceiveMediaPipeline(ReceiveCodec codec, std::size_t maxQueuedAccessUnits)
    : impl_(std::make_shared<Impl>(codec, maxQueuedAccessUnits))
{
}

ReceiveMediaPipeline::~ReceiveMediaPipeline()
{
    detach();
}

void ReceiveMediaPipeline::attach(const std::shared_ptr<rtc::Track> &track)
{
    detach();
    if (!track) {
        return;
    }
    std::lock_guard lock(impl_->mutex);
    // Chain, never replace: whatever handler the track already carried keeps working. Dispatch
    // runs the tail first, so the previous handler sees the raw RTP and RTCP before this one
    // consumes the RTP.
    std::shared_ptr<rtc::MediaHandler> previous = track->getMediaHandler();
    impl_->handler = std::make_shared<RtpIngestHandler>(
        [impl = impl_](const std::uint8_t *data, std::size_t size, std::int64_t arrivalMs) {
            impl->push(data, size, arrivalMs);
        },
        [impl = impl_](const rtc::message_callback &sender) { impl->beginBurst(sender); },
        [impl = impl_]() { impl->endBurst(); });
    if (previous) {
        impl_->handler->setNext(previous);
    }
    impl_->previousHandler = previous;
    impl_->track = track;
    track->setMediaHandler(impl_->handler);
}

void ReceiveMediaPipeline::detach()
{
    std::lock_guard lock(impl_->mutex);
    if (auto track = impl_->track.lock()) {
        // Only put the previous handler back if ours is still the one installed; a later attach by
        // someone else must not be undone by this detach.
        if (impl_->handler && track->getMediaHandler() == impl_->handler) {
            track->setMediaHandler(impl_->previousHandler);
        }
    }
    impl_->previousHandler.reset();
    impl_->track.reset();
    impl_->handler.reset();
    // The track's send callback dies with the attachment; keeping it would let a later push call a
    // callback that has already returned.
    impl_->feedbackSender = nullptr;
}

void ReceiveMediaPipeline::pushRtp(const std::uint8_t *data, std::size_t size,
                                   std::int64_t arrivalMs)
{
    impl_->push(data, size, arrivalMs);
}

std::optional<AccessUnit> ReceiveMediaPipeline::popAccessUnit()
{
    std::lock_guard lock(impl_->mutex);
    if (impl_->queue.empty()) {
        return std::nullopt;
    }
    AccessUnit unit = std::move(impl_->queue.front());
    impl_->queue.pop_front();
    return unit;
}

void ReceiveMediaPipeline::setBufferMs(int ms)
{
    std::lock_guard lock(impl_->mutex);
    impl_->buffer.setBufferMs(ms);
}

int ReceiveMediaPipeline::bufferMs() const
{
    std::lock_guard lock(impl_->mutex);
    return impl_->buffer.bufferMs();
}

bool ReceiveMediaPipeline::codecSupported() const { return impl_->codec != ReceiveCodec::AV1; }

std::string ReceiveMediaPipeline::codecRefusal() const
{
    if (impl_->codec != ReceiveCodec::AV1) {
        return {};
    }
    return "AV1 is depacketized by Av1Depacketizer, not by ReceiveMediaPipeline";
}

void ReceiveMediaPipeline::setRtxPayloadType(std::uint8_t rtxPayloadType,
                                             std::uint8_t mediaPayloadType)
{
    std::lock_guard lock(impl_->mutex);
    impl_->rtxPayloadType = rtxPayloadType;
    impl_->buffer.setRtxPayloadType(rtxPayloadType, mediaPayloadType);
}

void ReceiveMediaPipeline::setFeedbackSink(std::function<void(std::vector<std::uint8_t>)> sink)
{
    std::lock_guard lock(impl_->mutex);
    impl_->sink = std::move(sink);
}

std::uint64_t ReceiveMediaPipeline::keyframeRequests() const
{
    std::lock_guard lock(impl_->mutex);
    return impl_->keyframeRequests;
}

std::uint64_t ReceiveMediaPipeline::nackPacketsSent() const
{
    std::lock_guard lock(impl_->mutex);
    return impl_->nackPacketsSent;
}

std::uint64_t ReceiveMediaPipeline::droppedAccessUnits() const
{
    std::lock_guard lock(impl_->mutex);
    return impl_->droppedAccessUnits;
}

std::uint64_t ReceiveMediaPipeline::lateDropped() const
{
    std::lock_guard lock(impl_->mutex);
    return impl_->buffer.lateDropped();
}

std::uint64_t ReceiveMediaPipeline::framesLost() const
{
    std::lock_guard lock(impl_->mutex);
    return impl_->buffer.framesLost();
}

std::uint64_t ReceiveMediaPipeline::duplicatesDropped() const
{
    std::lock_guard lock(impl_->mutex);
    return impl_->buffer.duplicatesDropped();
}

std::uint64_t ReceiveMediaPipeline::rtxPacketsRestored() const
{
    std::lock_guard lock(impl_->mutex);
    return impl_->buffer.rtxPacketsRestored();
}

std::uint64_t ReceiveMediaPipeline::depacketizerRestarts() const
{
    std::lock_guard lock(impl_->mutex);
    return impl_->depacketizerRestarts;
}

std::uint64_t ReceiveMediaPipeline::feedbackDeliveryFailures() const
{
    std::lock_guard lock(impl_->mutex);
    return impl_->feedbackFailures;
}

void ReceiveMediaPipeline::pushBurstForTesting(
    const std::vector<std::vector<std::uint8_t>> &packets,
    std::function<void(std::vector<std::uint8_t>)> feedbackSender, std::int64_t arrivalMs)
{
    const rtc::message_callback sender = [sink = std::move(feedbackSender)](
                                             const rtc::message_ptr &message) {
        if (!sink || !message) {
            return;
        }
        const auto *begin = reinterpret_cast<const std::uint8_t *>(message->data());
        sink(std::vector<std::uint8_t>(begin, begin + message->size()));
    };
    // Same begin/release pair the track handler uses, guarded the same way.
    struct ReleaseGuard {
        Impl &impl;
        ~ReleaseGuard() { impl.endBurst(); }
    } guard{*impl_};
    impl_->beginBurst(sender);
    for (const auto &bytes : packets) {
        impl_->push(bytes.data(), bytes.size(), arrivalMs);
    }
}

bool ReceiveMediaPipeline::feedbackSenderBound() const
{
    std::lock_guard lock(impl_->mutex);
    return static_cast<bool>(impl_->feedbackSender);
}

}  // namespace versus::receiver

#include "versus/webrtc/send_pacer.h"

#include <utility>

#include "versus/webrtc/pacing_policy.h"

namespace versus::webrtc {
namespace {

// The only place a kbps figure crosses into the byte-per-second arithmetic of
// pacing_policy.h. Every other number in this class is bytes.
double bytesPerSecondFromKbps(double kbps) { return kbps * 1000.0 / 8.0; }

}  // namespace

SendPacer::SendPacer(double kbps)
    : lastDrain_(std::chrono::steady_clock::now()),
      bytesPerSecond_(bytesPerSecondFromKbps(kbps)) {}

void SendPacer::outgoing(rtc::message_vector &messages, const rtc::message_callback &send) {
    const std::lock_guard<std::mutex> lock(mutex_);

    if (!enabled_.load(std::memory_order_relaxed)) {
        // Transparent: forward inline, exactly what the chain would do without a
        // pacer. The packets leave the vector before they are sent because the
        // library sends whatever the chain leaves behind it (impl/track.cpp:195-199),
        // so forwarding and leaving them there would send every packet twice.
        // A throwing send propagates here, as it does today.
        rtc::message_vector forwarded = std::move(messages);
        messages.clear();
        for (auto &message : forwarded)
            send(std::move(message));
        return;
    }

    send_ = send;
    for (auto &message : messages) {
        queuedBytes_ += message->size();
        queue_.push_back(std::move(message));
    }
    messages.clear();

    // Bounded queue: anything over the latency bound would only add delay, so the
    // oldest packets go out now, unpaced, rather than being dropped or delayed
    // further. Overflow is a smoothness cost, never a loss.
    const double maxQueuedBytes =
        sendPacingMaxQueuedBytes(bytesPerSecond_.load(std::memory_order_relaxed));
    while (!queue_.empty() && static_cast<double>(queuedBytes_) > maxQueuedBytes) {
        rtc::message_ptr message = std::move(queue_.front());
        queue_.pop_front();
        queuedBytes_ -= message->size();
        ++overflowPackets_;
        // This release runs synchronously inside `outgoing`, on the app's own
        // thread, where an escaping exception is the only transport-failure signal
        // there is: WebRtcClient::sendVideo ignores Track::send's bool and returns
        // false only from its catch (webrtc_client.cpp:1475-1480), which is what
        // counts videoSendFailures_. So count the failure and let it continue out
        // of `outgoing` -- the packet is already out of the queue and off the byte
        // count, so the pacer's state is consistent either way. drain and flush
        // below deliberately do not do this; see sendCountingFailuresLocked.
        try {
            send_(message);
        } catch (...) {
            ++sendFailures_;
            throw;
        }
    }
}

void SendPacer::setEnabled(bool enabled) {
    const std::lock_guard<std::mutex> lock(mutex_);

    if (!enabled) {
        // Release the backlog rather than strand it, and discard the credit: a
        // later re-enable must not be able to spend a disabled interval's worth
        // of budget on top of the burst that this release just created.
        releaseAllQueuedLocked();
        creditBytes_ = 0.0;
    }

    enabled_.store(enabled, std::memory_order_relaxed);
}

bool SendPacer::enabled() const { return enabled_.load(std::memory_order_relaxed); }

void SendPacer::setKbps(double kbps) {
    const std::lock_guard<std::mutex> lock(mutex_);
    bytesPerSecond_.store(bytesPerSecondFromKbps(kbps), std::memory_order_relaxed);
}

void SendPacer::flush() {
    const std::lock_guard<std::mutex> lock(mutex_);
    releaseAllQueuedLocked();
    creditBytes_ = 0.0;
}

void SendPacer::drain(std::chrono::steady_clock::time_point now) {
    const std::lock_guard<std::mutex> lock(mutex_);

    // A disabled pacer is transparent: it releases nothing and spends no credit.
    // It does not advance `lastDrain_` either, so the first drain after a
    // re-enable sees the whole disabled span as elapsed time and credits it, capped
    // to a single interval by sendPacingCreditAfter (pacing_policy.h:69). That is
    // deliberate: a re-enabled pacer starts with one interval of budget, not a
    // stale one and not a catch-up burst.
    if (!enabled_.load(std::memory_order_relaxed))
        return;

    std::chrono::nanoseconds elapsed =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - lastDrain_);
    if (elapsed < std::chrono::nanoseconds::zero())
        elapsed = std::chrono::nanoseconds::zero();

    creditBytes_ = sendPacingCreditAfter(creditBytes_, elapsed,
                                         bytesPerSecond_.load(std::memory_order_relaxed),
                                         kSendPacingInterval);
    lastDrain_ = now;

    // One packet may exceed the credit that is left; refusing it would deadlock a
    // rate low enough to make that true. The overshoot is repaid by the next
    // interval, since the credit is carried, not reset.
    while (!queue_.empty()) {
        const std::size_t packetBytes = queue_.front()->size();
        if (!sendPacingAllowsSend(creditBytes_, packetBytes))
            break;

        rtc::message_ptr message = std::move(queue_.front());
        queue_.pop_front();
        queuedBytes_ -= message->size();
        creditBytes_ -= static_cast<double>(packetBytes);
        ++releasedPackets_;
        sendCountingFailuresLocked(message);
    }
}

SendPacerStats SendPacer::stats() const {
    const std::lock_guard<std::mutex> lock(mutex_);

    SendPacerStats stats;
    stats.queuedPackets = static_cast<uint64_t>(queue_.size());
    stats.queuedBytes = queuedBytes_;
    stats.releasedPackets = releasedPackets_;
    stats.overflowPackets = overflowPackets_;
    stats.droppedPackets = 0;
    stats.sendFailures = sendFailures_;
    return stats;
}

void SendPacer::releaseAllQueuedLocked() {
    while (!queue_.empty()) {
        rtc::message_ptr message = std::move(queue_.front());
        queue_.pop_front();
        queuedBytes_ -= message->size();
        ++releasedPackets_;
        sendCountingFailuresLocked(message);
    }
}

void SendPacer::sendCountingFailuresLocked(const rtc::message_ptr &message) {
    try {
        send_(message);
    } catch (...) {
        // The chain callback is void(message_ptr) and throws away whether the
        // transport accepted the packet, so a throw is the only failure the pacer
        // can observe. Count it and keep going.
        //
        // This is the behaviour for drain and for releaseAllQueuedLocked (flush,
        // setEnabled(false)) only. Neither has an app-level caller to receive the
        // exception: the scheduler calls drain, and the owner calls flush/disable
        // after the chain has already handed the packets over. Letting one escape
        // would abandon the release half-done -- and releaseAllQueuedLocked runs
        // before enabled_ is cleared, so the pacer would be left reporting enabled
        // with a part-drained queue and stale credit. The overflow release inside
        // `outgoing` is the one site with an app-level caller and rethrows; see
        // there.
        ++sendFailures_;
    }
}

}  // namespace versus::webrtc

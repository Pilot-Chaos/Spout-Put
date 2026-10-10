#include "versus/webrtc/send_pacer.h"

#include <algorithm>
#include <exception>
#include <utility>

namespace versus::webrtc {
namespace {

// The only place a kbps figure crosses into the byte-per-second arithmetic of
// pacing_policy.h. Every other number in this class is bytes.
double bytesPerSecondFromKbps(double kbps) { return kbps * 1000.0 / 8.0; }

// Its inverse, for the `kbps()` accessor alone. That accessor reports the stored
// bytes-per-second figure back in kbps rather than keeping a second copy of the
// rate, so what a caller reads is exactly what the credit arithmetic uses.
double kbpsFromBytesPerSecond(double bytesPerSecond) { return bytesPerSecond * 8.0 / 1000.0; }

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
    //
    // This release runs synchronously inside `outgoing`, on the app's own thread,
    // where an escaping exception is the only transport-failure signal there is:
    // WebRtcClient::sendVideo discards Track::send's bool, catches the throw and
    // returns false (webrtc_client.cpp:1472-1480), and the app's caller counts
    // that false in videoSendFailures_ (versus_app.cpp:7047). So a failure here
    // has to reach that caller.
    //
    // It has to reach it without abandoning this loop, though. A rethrow from
    // inside the loop would stop at the first throwing send with the queue still
    // above its bound, and on a transport that keeps failing every incoming call
    // would enqueue more than that one release takes out, so the queue would grow
    // without limit and the latency bound -- the whole safety argument for never
    // dropping a packet -- would be gone. So count each failed attempt, remember
    // the first exception, and let the loop finish bringing the queue back inside
    // its bound; the exception is rethrown once, afterwards.
    //
    // drain and flush below deliberately do not rethrow; see
    // sendCountingFailuresLocked.
    const double maxQueuedBytes =
        sendPacingMaxQueuedBytes(bytesPerSecond_.load(std::memory_order_relaxed));
    std::exception_ptr firstFailure;
    while (!queue_.empty() && static_cast<double>(queuedBytes_) > maxQueuedBytes) {
        rtc::message_ptr message = std::move(queue_.front());
        queue_.pop_front();
        queuedBytes_ -= message->size();
        ++overflowPackets_;
        try {
            send_(message);
        } catch (...) {
            ++sendFailures_;
            if (!firstFailure)
                firstFailure = std::current_exception();
        }
    }

    // Exactly one exception leaves per call, whichever attempt failed first: the
    // app-level counter that receives it counts one failed `outgoing` call, not
    // one failure per packet, and the per-attempt count is already in
    // sendFailures_. The packet that failed is already out of the queue and off
    // the byte count, so the pacer's state is consistent as it unwinds.
    if (firstFailure)
        std::rethrow_exception(firstFailure);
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

double SendPacer::kbps() const {
    return kbpsFromBytesPerSecond(bytesPerSecond_.load(std::memory_order_relaxed));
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
        // `outgoing` is the one site with an app-level caller and rethrows (once,
        // after its loop has restored the bound); see there.
        ++sendFailures_;
    }
}

// --- PacerScheduler -------------------------------------------------------

PacerScheduler::PacerScheduler(std::chrono::milliseconds interval)
    : interval_(interval > std::chrono::milliseconds::zero() ? interval : kSendPacingInterval) {}

PacerScheduler::~PacerScheduler() { stop(); }

void PacerScheduler::add(const std::shared_ptr<SendPacer> &pacer) {
    if (!pacer)
        return;

    // Registration is not ownership: the weak_ptr is the point, so a pacer that
    // dies while registered is skipped rather than drained.
    const std::lock_guard<std::mutex> lock(mutex_);
    pacers_.push_back(pacer);
}

void PacerScheduler::remove(const SendPacer *pacer) {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(pacers_, [pacer](const std::weak_ptr<SendPacer> &registered) {
        const auto live = registered.lock();
        return !live || live.get() == pacer;
    });
}

void PacerScheduler::start() {
    // The old handle is moved out under the lock and joined after it is released.
    // Joining under the lock would deadlock: the timer thread re-takes this mutex
    // as it leaves its wait and again at the top of every tick, so it cannot
    // finish while start() holds the mutex and waits for it to finish.
    std::thread toJoin;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (running_)
            return;  // idempotent

        // A fresh generation: stop() sets the flag, start() clears it. A plain
        // std::thread cannot be restarted, so the previous handle -- already
        // finished, because stop() joined it -- is taken out here and joined
        // below.
        toJoin = std::move(thread_);

        stopping_ = false;
        running_ = true;
        thread_ = std::thread([this] { run(); });
    }

    if (toJoin.joinable())
        toJoin.join();
}

void PacerScheduler::stop() {
    // Take the handle out under the lock, join outside it. The timer thread must
    // re-acquire mutex_ to return from wait_until and to leave run(), so a join
    // performed while holding mutex_ would deadlock both this call and the thread.
    // Doing the compare-and-move under the lock also makes concurrent stop() calls
    // safe: exactly one of them takes the handle and joins, the others return
    // immediately.
    std::thread toJoin;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!thread_.joinable())
            return;  // idempotent, and safe before start()

        stopping_ = true;
        running_ = false;
        wakeup_.notify_all();
        toJoin = std::move(thread_);
    }

    if (toJoin.joinable())
        toJoin.join();
}

std::size_t PacerScheduler::pacerCount() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    // Counts the live (non-expired) entries without mutating the vector, so the
    // query stays const; the expired ones are harmless and are pruned by the next
    // tick.
    return static_cast<std::size_t>(std::count_if(
        pacers_.begin(), pacers_.end(),
        [](const std::weak_ptr<SendPacer> &registered) { return !registered.expired(); }));
}

void PacerScheduler::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    auto next = std::chrono::steady_clock::now() + interval_;

    while (!stopping_) {
        // wait_until on the predicate: a spurious wake re-checks the flag and
        // waits out the remainder, and stop() cuts the wait short. No busy-wait,
        // no fixed sleep_for.
        if (wakeup_.wait_until(lock, next, [this] { return stopping_; }))
            break;

        lock.unlock();
        drainRegistered();
        lock.lock();

        // Absolute deadlines, not `now + interval`: a slow tick must not push
        // every later tick out by its own duration. Once the deadline is in the
        // past this returns a time already gone, so the tick catches up rather
        // than sleeping.
        next += interval_;
    }
}

void PacerScheduler::drainRegistered() {
    // The whole per-tick body is inside the try, the snapshot included. An
    // exception that escapes a std::thread calls std::terminate and kills the
    // process, and building the snapshot allocates (reserve, push_back) just as
    // surely as drain sends: a bad_alloc from the registry copy would be fatal
    // here. drain swallows its transport's exceptions today, so this catch is
    // belt and braces for both halves: the cost of catching something that would
    // have been fatal anyway is a missed release, which the next tick repeats.
    try {
        // Snapshot under the registry mutex, drain outside it. See the class
        // comment in the header for why the split is load-bearing.
        std::vector<std::shared_ptr<SendPacer>> snapshot;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            std::erase_if(pacers_, [](const std::weak_ptr<SendPacer> &registered) {
                return registered.expired();
            });
            snapshot.reserve(pacers_.size());
            for (const auto &registered : pacers_) {
                if (auto pacer = registered.lock())
                    snapshot.push_back(std::move(pacer));
            }
        }

        const auto now = std::chrono::steady_clock::now();
        for (const auto &pacer : snapshot) {
            // One clock read for the whole tick, so every pacer is credited from
            // the same instant, and a slow drain cannot make a later pacer think
            // its interval was longer than it was.
            pacer->drain(now);
        }
    } catch (...) {
        // Deliberately swallowed; see above. A missed release is repeated by the
        // next tick, and there is no frame above this one to report it to.
    }
}

}  // namespace versus::webrtc

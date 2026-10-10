#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <rtc/mediahandler.hpp>

#include "versus/webrtc/pacing_policy.h"

namespace versus::webrtc {

// What the pacer reports about itself. The queue fields are current-depth
// snapshots; every other field is a cumulative counter for the life of the pacer.
struct SendPacerStats {
    uint64_t queuedPackets = 0;
    uint64_t queuedBytes = 0;
    uint64_t releasedPackets = 0;  // released by the budget (drain) or by a deliberate
                                   // release (flush, disable); excludes overflowPackets
    uint64_t overflowPackets = 0;  // handed to the transport whose send threw, so these
                                   // are NOT evidence of delivery; released unpaced
                                   // because the queue was at its bound, and NOT
                                   // counted in releasedPackets: the two are disjoint,
                                   // so released + overflow + queued is the number of
                                   // packets the chain has handed over
    // There is deliberately no `droppedPackets`, and no counter of any name for a
    // drop. The pacer has no path that discards a packet: every packet handed to
    // `outgoing` is queued, released by the budget, released unpaced by the bound,
    // or released by flush/disable. A counter that no code path can increment is
    // not evidence of anything -- the earlier `droppedPackets = 0` member was
    // exactly that, and the assertions built on it could not fail. The property is
    // asserted instead by conserving packets across the three counters that do
    // move: queued + released + overflow is the number of packets handed over.
    uint64_t sendFailures = 0;     // failed send *attempts*, not failed outgoing calls:
                                   // a callback can throw once per packet released, so
                                   // this can exceed one per outgoing call, and `drain`
                                   // increments it with no outgoing call at all. This is
                                   // the ONLY failure the pacer can observe: the
                                   // library's chain callback is void(message_ptr) and
                                   // discards transportSend's bool (impl/track.cpp:189-193).
};

// A bounded, never-dropping send pacer for one outgoing video media chain.
//
// Enabled, `outgoing` takes the packets out of the chain and into a FIFO queue;
// `drain` releases them against a byte budget so that one encoder burst leaves as
// several intervals' worth of packets. Disabled, `outgoing` forwards inline and
// the pacer is as transparent as the chain it replaced.
//
// The pacer never drops a packet. When the queue would hold more than the latency
// bound allows, the oldest packets are released immediately and unpaced and are
// counted in SendPacerStats::overflowPackets. Overflow costs smoothness, never a
// packet.
//
// The bound is enforced wherever the queue or the rate can change: `outgoing`
// trims after enqueueing, and `setKbps` trims after a rate change, because a rate
// drop lowers the bound under a queue that was legal at the old rate. `drain`
// enforces it too, so the invariant holds for any queue depth a caller can
// observe, not only immediately after one of those two calls.
//
// `releasedPackets` counts the packets the pacer released on purpose -- the budget
// releases in `drain`, and the whole-queue releases in `flush` and `setEnabled(false)`.
// `overflowPackets` counts the packets released unpaced because the queue was over
// its bound, and it counts them wherever that trim happens -- `outgoing`, the
// re-trim `setKbps` performs, and the re-trim `setMaxQueueMs` performs, all three
// sharing `releaseQueueOverBoundLocked` and therefore the same path. The two
// counters never count the same packet, so neither hides the other.
//
// Placement: append the pacer last in the media chain. The callback the chain
// hands to `outgoing` is that chain's terminal send, and it is what this class
// stores to release with later. Prepended, every packet released after `outgoing`
// returned would bypass all downstream handlers, and clearing the vector would
// hand those handlers an empty frame while the un-packetized frame would reach
// the transport directly.
//
// Two things sit outside this accounting and neither is a defect, but both matter
// when reading the counters against real egress:
//
//   * NACK retransmissions bypass the pacer entirely. `RtcpNackResponder::incoming`
//     calls the terminal send directly, and the pacer is appended AFTER that
//     responder, so a retransmission is never queued and never counted here. That is
//     the right behaviour -- a retransmission is already late -- but it means
//     effective egress can exceed the configured kbps during loss, which is worth
//     knowing because this pacer's rate underpins the "the queue cannot grow
//     unboundedly" argument.
//   * `Track::outgoing` returns false when the pacer consumes every message: the
//     library sends whatever the chain leaves in the vector (impl/track.cpp:195-199)
//     and the vector is empty, so `ret` stays false. Nothing reads that bool today
//     -- the library's own handler callback is void(message_ptr) -- but a future
//     caller that checks `track->send()`'s return would read normal pacing as a send
//     failure.
//
// Units: the public surface is kbps and the queue arithmetic in pacing_policy.h
// is bytes per second. Bytes per second is the stored value; it is produced by
// exactly one conversion in send_pacer.cpp, applied by the constructor and by
// setKbps, and `kbps()` inverts that same conversion to report it back. No other
// arithmetic here converts units.
//
// The kbps floor (kSendPacingMinBitrateKbps) is a property of this class, not of
// any caller: the constructor and setKbps both apply it, so no construction path
// can produce an enabled pacer that runs at a rate too low to pace.
//
// Threading: one mutex guards the queue, the credit and the stored send callback.
// `enabled_` and `bytesPerSecond_` are atomics so a scheduler can read them, but
// every mutation of them still happens under the mutex. `outgoing` runs on the
// encode thread while a scheduler thread calls `drain`, and the send callback is
// always invoked under the mutex.
//
// The pacer owns no thread and no timer: `drain` is public so a scheduler can
// call it on its interval, and so a test can call it directly with no clock, no
// scheduler and no sleep. A pacer starts enabled; the owner constructs one only
// when it means to pace.
class SendPacer final : public rtc::MediaHandler {
  public:
    // `maxQueueMs` is how much added latency the queue is allowed to represent,
    // defaulting to kSendPacingMaxQueueSeconds. It is the operator's latency
    // trade: a larger bound smooths longer bursts and holds packets longer.
    explicit SendPacer(double kbps = 0.0,
                       double maxQueueMs = kSendPacingMaxQueueSeconds * 1000.0);

    void outgoing(rtc::message_vector &messages, const rtc::message_callback &send) override;

    // Disabling releases the queue: the chain has already handed those packets
    // over and nothing else will send them.
    void setEnabled(bool enabled);
    bool enabled() const;

    // Change the rate. A non-positive argument is floored to
    // sendPacingMinBitrateKbps, exactly as the constructor floors it, so this can
    // never install a rate the pacer cannot pace at.
    //
    // The queue is re-trimmed to the new rate's bound before this returns: a rate
    // drop lowers the bound, and a queue that was legal at the old rate is not
    // legal at the new one. The trim releases the oldest packets unpaced -- the
    // same never-drop path `outgoing` uses -- rather than leaving them to be
    // drained at the slower rate, which would hold the old, larger latency bound.
    void setKbps(double kbps);

    // Change the latency bound, in milliseconds of the current rate. A
    // non-positive argument keeps the default, exactly as the constructor does.
    //
    // The re-trim is here for the same reason setKbps has one: this setter can
    // only ever tighten the bound in practice (raising it never makes the queue
    // illegal), and the packets that must now leave unpaced would otherwise sit
    // until the next frame or the next tick, holding latency the operator has just
    // asked not to hold. They are released, never dropped.
    void setMaxQueueMs(double maxQueueMs);

    // The rate this pacer is running at, in kbps. It is derived from the stored
    // bytes-per-second value that `drain` and `outgoing` actually spend, so it
    // cannot report a rate the pacer is not using -- there is no second copy to
    // drift from it. Diagnostics and tests only: the pacer is configured through
    // the constructor and setKbps.
    double kbps() const;

    // The latency bound this pacer is running at, in milliseconds of its rate,
    // derived from the stored value the trim actually uses. Diagnostics and tests
    // only, exactly like kbps(): the pacer is configured through the constructor
    // and setMaxQueueMs.
    double maxQueueMs() const;

    // Release everything still queued, now and unpaced.
    void flush();

    void drain(std::chrono::steady_clock::time_point now);

    SendPacerStats stats() const;

  private:
    // Caller holds the mutex.
    void releaseAllQueuedLocked();
    // Caller holds the mutex. Releases the oldest queued packets, unpaced, until
    // the queue is back inside the bound for the current rate. Never discards.
    // Returns the first send failure, or null when every release succeeded; the
    // caller decides where that failure goes.
    std::exception_ptr releaseQueueOverBoundLocked();
    void sendCountingFailuresLocked(const rtc::message_ptr &message);

    mutable std::mutex mutex_;
    std::deque<rtc::message_ptr> queue_;
    uint64_t queuedBytes_ = 0;
    double creditBytes_ = 0.0;
    std::chrono::steady_clock::time_point lastDrain_;
    // The most recent chain callback, so drain/flush/disable can release without
    // being handed one. Outlives the transport as a weak_ptr in the chain's own
    // closure, so a stale copy is inert rather than dangerous.
    rtc::message_callback send_;
    std::atomic<bool> enabled_{true};
    // Bytes per second; always at least sendPacingMinBitrateKbps after the
    // constructor or setKbps has run, because both apply that floor. The initial
    // value is only what the member holds before the constructor body; no pacer
    // observable by a caller can run at zero.
    std::atomic<double> bytesPerSecond_{0.0};
    // The queue bound, in milliseconds of the current rate. Atomic for the same
    // reason as bytesPerSecond_: settable while a scheduler thread is draining,
    // and every mutation still happens under the mutex.
    std::atomic<double> maxQueueMs_{kSendPacingMaxQueueSeconds * 1000.0};
    uint64_t releasedPackets_ = 0;
    uint64_t overflowPackets_ = 0;
    uint64_t sendFailures_ = 0;
};

// The one thread that ticks every registered pacer's `drain`.
//
// The pacer holds no clock of its own, so something has to call `drain` for the
// budget to be spent; this class is that something, and it is the only thread in
// the pacing layer. It is Qt-free like the rest of versus/webrtc: it owns a
// std::thread, not a QTimer.
//
// Registration holds a weak_ptr. A pacer that is destroyed while registered
// simply expires, and the tick skips it, so the scheduler can never call into a
// pacer that no longer exists. The scheduler does not keep pacers alive.
//
// Each tick takes the registry mutex, copies the live pacers out, releases the
// mutex and only then calls `drain`. `drain` runs the terminal send -- DTLS
// encryption and a socket write -- under the pacer's own mutex, so it can block
// for the length of that write. Draining under the registry mutex would make
// every pacer wait behind the slowest one, and would hold this mutex across a
// socket write; the snapshot is what keeps the interval a floor rather than a
// promise. Handle no ordering as if ticks arrive on time.
//
// Exception safety: no exception may escape the timer thread, because an
// unhandled exception in a std::thread calls std::terminate and takes the whole
// process with it. `run()`'s entire body sits inside one try, so that covers the
// wait itself as well as the work: `std::unique_lock::lock`/`unlock` and
// `condition_variable::wait_until` report failure by throwing std::system_error,
// and a throw from any of them would otherwise leave the thread function
// unhandled. The snapshot inside `drainRegistered` (reserve, push_back, the
// registry erase) allocates just as surely as a send does, so that is wrapped too.
// `drain` swallows its transport's exceptions today, so this is belt and braces:
// everything on this thread is wrapped so that a future change cannot turn a
// transport hiccup or a lock failure into a crash. The cost of being wrong in the
// other direction -- catching something that would have been fatal anyway -- is a
// missed release, which the next tick repeats.
//
// Lifetime: the constructor starts nothing. A scheduler with no pacers costs a
// mutex, a condition variable and a flag. `start()` is explicit and idempotent,
// `add()` does not start anything, and `start()` after `stop()` works. `stop()`
// is idempotent too, is safe before `start()`, and joins; the destructor calls it.
// A join waits for the tick in flight, and a tick can be blocked in a socket
// write, so neither returns until that write finishes. They never wait on the
// interval, and they never detach: a detached thread outliving the scheduler
// would read freed state, which is a far worse failure than a bounded wait.
//
// Lifecycle contract, which Task 4 must honour:
//
//   * `start()` and `stop()` are driven from a single controlling thread and
//     must not be called concurrently with each other. Each takes the mutex,
//     swaps the thread handle out there, releases the mutex and only then joins
//     -- the timer thread re-takes the mutex to leave its wait and to finish a
//     tick, so joining under it deadlocks both sides. The handle swap under the
//     mutex is what makes repeated and concurrent `stop()` calls safe: exactly
//     one caller takes the handle and joins, the others return at once.
//   * `add()`, `remove()` and `pacerCount()` may be called from any thread; they
//     take only the registry mutex.
//   * Only `stop()` -- or destruction, which calls it -- quiesces the scheduler.
//     `remove()` does not: the tick snapshots the live pacers under the registry
//     mutex and the snapshot holds a strong reference, so a pacer removed while a
//     tick is in flight can still be inside `drain()` after `remove()` returns.
//     Removing a pacer stops future ticks from seeing it; it does not cancel the
//     tick already running.
class PacerScheduler final {
  public:
    explicit PacerScheduler(std::chrono::milliseconds interval = kSendPacingInterval);
    ~PacerScheduler();

    PacerScheduler(const PacerScheduler &) = delete;
    PacerScheduler &operator=(const PacerScheduler &) = delete;

    // Registration is not ownership: `add` stores a weak_ptr, so a pacer that
    // dies while registered expires and is skipped. `remove` unregisters it, but
    // it does not quiesce: a tick already in flight holds a strong reference from
    // its snapshot and may still be inside that pacer's `drain` when `remove`
    // returns. Only `stop()` waits for the tick in flight.
    void add(const std::shared_ptr<SendPacer> &pacer);
    void remove(const SendPacer *pacer);

    void start();
    void stop();

    // The number of live (non-expired) registrations. Expired entries do not
    // count; they are dropped by the next tick rather than by this query, which
    // is const and does not mutate the registry.
    std::size_t pacerCount() const;

  private:
    void run();
    // Called on the timer thread. Snapshot, release the mutex, then drain.
    void drainRegistered();

    // Never zero: a zero interval would make wait_until return at once and spin.
    const std::chrono::milliseconds interval_;
    mutable std::mutex mutex_;
    std::condition_variable wakeup_;
    std::vector<std::weak_ptr<SendPacer>> pacers_;
    std::thread thread_;
    // Guarded by mutex_; set by stop(), read by the timer thread.
    bool stopping_ = false;
    bool running_ = false;
};

}  // namespace versus::webrtc

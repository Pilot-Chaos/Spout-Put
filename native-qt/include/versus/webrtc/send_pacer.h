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
    uint64_t droppedPackets = 0;   // must remain 0: the send pacer never drops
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
// packet, and `droppedPackets` exists only to assert that it stays zero.
//
// `releasedPackets` counts packets released by the budget (drain) and by a
// deliberate release (flush, disable); the overflow path counts only in
// `overflowPackets`. The two are disjoint, so neither hides the other.
//
// Placement: append the pacer last in the media chain. The callback the chain
// hands to `outgoing` is that chain's terminal send, and it is what this class
// stores to release with later. Prepended, every packet released after `outgoing`
// returned would bypass all downstream handlers, and clearing the vector would
// hand those handlers an empty frame while the un-packetized frame would reach
// the transport directly.
//
// Units: the public surface is kbps and the queue arithmetic in pacing_policy.h
// is bytes per second. Bytes per second is the stored value; it is converted from
// kbps in exactly two places, the constructor and setKbps, and `kbps()` inverts
// that same conversion to report it back. No other arithmetic here converts units.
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
    explicit SendPacer(double kbps = 0.0);

    void outgoing(rtc::message_vector &messages, const rtc::message_callback &send) override;

    // Disabling releases the queue: the chain has already handed those packets
    // over and nothing else will send them.
    void setEnabled(bool enabled);
    bool enabled() const;

    void setKbps(double kbps);

    // The rate this pacer is running at, in kbps. It is derived from the stored
    // bytes-per-second value that `drain` and `outgoing` actually spend, so it
    // cannot report a rate the pacer is not using -- there is no second copy to
    // drift from it. Diagnostics and tests only: the pacer is configured through
    // the constructor and setKbps.
    double kbps() const;

    // Release everything still queued, now and unpaced.
    void flush();

    void drain(std::chrono::steady_clock::time_point now);

    SendPacerStats stats() const;

  private:
    // Caller holds the mutex.
    void releaseAllQueuedLocked();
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
    // Bytes per second; zero until the constructor or setKbps says otherwise. A
    // pacer left at kbps 0 does not stall: sendPacingMaxQueuedBytes(0.0) is 0, so
    // the overflow loop in `outgoing` releases every packet unpaced as it arrives.
    // A diagnostics reader seeing inflated overflowPackets must therefore read it
    // as "no rate configured", not as "the latency bound is too small".
    std::atomic<double> bytesPerSecond_{0.0};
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
// process with it. The whole per-tick body sits inside one try: the snapshot
// (reserve, push_back, the registry erase) allocates just as surely as a send
// does, so a bad_alloc while copying the registry out would be fatal if it were
// left outside. `drain` swallows its transport's exceptions today, so this is
// belt and braces: the tick is wrapped as a whole so that a future change cannot
// turn a transport hiccup into a crash. The cost of being wrong in the other direction
// -- catching something that would have been fatal anyway -- is a missed
// release, which the next tick repeats.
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

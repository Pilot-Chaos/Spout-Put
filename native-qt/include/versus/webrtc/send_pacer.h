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

// What the pacer reports about itself. Queue fields are current-depth
// snapshots; the rest are lifetime cumulative counters.
struct SendPacerStats {
    uint64_t queuedPackets = 0;
    uint64_t queuedBytes = 0;
    uint64_t releasedPackets = 0;  // budget, flush or disable releases
    uint64_t overflowPackets = 0;  // released unpaced over the bound; not delivery evidence
    uint64_t sendFailures = 0;     // failed send attempts, not failed outgoing calls
};

// A bounded, never-dropping send pacer for one outgoing video media chain.
//
// Enabled: `outgoing` queues packets and `drain` releases them against a byte
// budget. Disabled: `outgoing` forwards inline. A full queue never drops; the
// oldest packets are released unpaced and counted as overflow, so overflow
// costs smoothness, never a packet.
//
// The bound is re-applied wherever the queue or rate can change (`outgoing`,
// `setKbps`, `setMaxQueueMs`) and `drain` enforces it too, so it holds for any
// observable queue depth. `releasedPackets` counts deliberate releases;
// `overflowPackets` counts unpaced bound trims. They are disjoint, and
// `queued + released + overflow` is the number of packets handed over. There is
// deliberately no drop counter: no path in the pacer discards a packet.
//
// Append the pacer last in the media chain; it stores the terminal send.
// NACK retransmissions bypass it by design, so egress can exceed kbps during
// loss. `Track::outgoing` returns false when the pacer consumes all messages;
// no current caller reads that bool.
//
// Units: public kbps, stored bytes per second, one conversion each way. The
// kbps floor is applied by the constructor and `setKbps`.
//
// Threading: one mutex guards queue, credit and the send callback; `enabled_`
// and `bytesPerSecond_` are atomics for readers but always mutate under the
// mutex. `outgoing` runs on the encode thread, `drain` on a scheduler thread,
// and the send callback is invoked under the mutex.
//
// The pacer owns no thread or timer: `drain` is public so a scheduler or test
// can call it. A pacer starts enabled.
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

    // Rate change. Non-positive is floored to sendPacingMinBitrateKbps like the
    // constructor. The queue is re-trimmed to the new bound first; overflow is
    // released unpaced, never dropped.
    void setKbps(double kbps);

    // Latency bound in milliseconds of the current rate. Non-positive keeps the
    // default; a tightened bound releases overflow now, unpaced.
    void setMaxQueueMs(double maxQueueMs);

    // Derived from the bytes-per-second value actually spent. Diagnostics/tests.
    double kbps() const;
    double maxQueueMs() const;

    // Release everything still queued, now and unpaced.
    void flush();

    void drain(std::chrono::steady_clock::time_point now);

    SendPacerStats stats() const;

  private:
    // Caller holds the mutex.
    void releaseAllQueuedLocked();
    // Caller holds the mutex. Releases oldest packets unpaced until the queue is
    // inside the current bound; returns the first send failure or null.
    std::exception_ptr releaseQueueOverBoundLocked();
    void sendCountingFailuresLocked(const rtc::message_ptr &message);

    mutable std::mutex mutex_;
    std::deque<rtc::message_ptr> queue_;
    uint64_t queuedBytes_ = 0;
    double creditBytes_ = 0.0;
    std::chrono::steady_clock::time_point lastDrain_;
    // Last chain callback, so drain/flush/disable can release without one.
    rtc::message_callback send_;
    std::atomic<bool> enabled_{true};
    // Bytes per second, floored by the constructor/setKbps.
    std::atomic<double> bytesPerSecond_{0.0};
    // Queue bound in ms; atomic for readers, mutated under the mutex.
    std::atomic<double> maxQueueMs_{kSendPacingMaxQueueSeconds * 1000.0};
    uint64_t releasedPackets_ = 0;
    uint64_t overflowPackets_ = 0;
    uint64_t sendFailures_ = 0;
};

// The one thread that ticks every registered pacer's `drain`.
//
// The pacer holds no clock, so this scheduler spends the budget. Registration
// holds a weak_ptr: a destroyed pacer expires and is skipped. Each tick
// snapshots the live pacers under the registry mutex, releases it, then drains,
// so a slow socket write does not block registration or other pacers. The
// interval is a floor, not a promise.
//
// With more than one live pacer the tick rotates its starting position so no
// peer is always drained last.
//
// No exception may escape the timer thread (`std::terminate`); `run()` wraps the
// wait and the work. `start`/`stop` are idempotent and join; `stop` is safe
// before `start`, and the destructor calls it. `add`/`remove`/`pacerCount` are
// safe from any thread; `remove` does not cancel a drain already in flight, and
// only `stop()` quiesces the scheduler.
class PacerScheduler final {
  public:
    explicit PacerScheduler(std::chrono::milliseconds interval = kSendPacingInterval);
    ~PacerScheduler();

    PacerScheduler(const PacerScheduler &) = delete;
    PacerScheduler &operator=(const PacerScheduler &) = delete;

    // add stores a weak_ptr; remove does not cancel a drain already in flight.
    void add(const std::shared_ptr<SendPacer> &pacer);
    void remove(const SendPacer *pacer);

    void start();
    void stop();

    // One tick at `now`: snapshot live pacers, rotate the starting peer, and
    // drain each with the same timestamp without blocking. The timer thread
    // calls this every interval; public so a test can drive a tick without it.
    void drainTick(std::chrono::steady_clock::time_point now);

    // Live non-expired registrations; expired entries are dropped by the tick.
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
    // Next tick's starting snapshot index; guarded by mutex_.
    std::size_t rotation_ = 0;
    std::thread thread_;
    // Guarded by mutex_; set by stop(), read by the timer thread.
    bool stopping_ = false;
    bool running_ = false;
};

}  // namespace versus::webrtc

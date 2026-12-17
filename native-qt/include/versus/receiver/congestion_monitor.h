#pragma once

#include <cstdint>
#include <string>

// Receive-side congestion sampling for the receiver (plan Task 12).
//
// What this monitor judges is the receiver's own decode path from the counters the worker already
// reports: per-interval frames dropped versus frames expected. The whole-GPU engine counters named
// in the plan are not sampled anywhere (no DXGI query exists), so the levels are deliberately the
// drop-based ones only: a GPU pinned by another program cannot be named here, and pretending to
// measure it produced a level (Busy/Congested) no caller could ever reach.
//
// The monitor is pure: it takes samples and answers a level. The caller owns the worker counters,
// which is what makes the thresholds testable with injected numbers.
namespace versus::receiver {

enum class CongestionLevel {
    Unknown,    // no valid sample yet, or too few to judge
    Clear,      // nothing to say
    DecoderSlow,// this interval dropped more frames than the threshold allows
};

// One sample. Percentages are 0-100, times are milliseconds.
struct CongestionSample {
    double frameDropPercent = 0.0;   // frames dropped / frames expected in this window
    std::int64_t timestampMs = 0;
    bool valid = false;
};

// The worker's frame counters are cumulative for the whole run, but the congestion judgement only
// ever looks at one interval of them. A restart resets the counters, so a current value below the
// previous one means "the interval is the new total", never a negative delta.
struct CongestionCounters {
    std::uint64_t framesDecoded = 0;
    std::uint64_t framesDropped = 0;
};

// The one sample an interval of those counters justifies, as a pure function so a <24 fps feed can be
// checked without a running worker.
//
// Two rules are baked in, both from S04#10:
//   * frameDropPercent is per-interval, so a drop that happened once does not keep reporting itself
//     every later second, and
//   * no decode-time figure is derived here. The only decode number derivable from these counters
//     is 1000/fps, which calls a healthy 20 fps feed a slow decoder. Decode time is not used by
//     CongestionMonitor, so none is invented.
[[nodiscard]] CongestionSample congestionSampleForInterval(const CongestionCounters &previous,
                                                           const CongestionCounters &current);

// Named thresholds, so a log line or a diagnostics report can say why a level was chosen instead of
// just printing a number a reader has to interpret.
struct CongestionThresholds {
    double dropPercent = 2.0;
    // Samples that must agree before the level escalates: one spike is not congestion, and a report
    // that flaps every second is one nobody reads.
    int samplesToEscalate = 3;
    // Samples of calm before the level de-escalates, so a single good window does not clear it.
    int samplesToRecover = 5;
};

class CongestionMonitor {
  public:
    CongestionMonitor();
    explicit CongestionMonitor(const CongestionThresholds &thresholds);

    void setThresholds(const CongestionThresholds &thresholds);
    [[nodiscard]] const CongestionThresholds &thresholds() const { return thresholds_; }

    // Feeds one sample. An invalid sample is recorded as a gap: it neither escalates nor recovers,
    // because a missing measurement is not evidence of calm.
    void sample(const CongestionSample &sample);

    [[nodiscard]] CongestionLevel level() const { return level_; }
    [[nodiscard]] const char *levelName() const;
    // Why the current level holds, naming the measurement and the threshold it crossed. Empty for
    // Clear and Unknown.
    [[nodiscard]] std::string reason() const;
    // What the operator can do about it, for the level in force. Empty for Clear and Unknown.
    [[nodiscard]] std::string advice() const;

    [[nodiscard]] std::uint64_t samplesSeen() const { return samplesSeen_; }
    [[nodiscard]] const CongestionSample &lastSample() const { return lastSample_; }

    void reset();

  private:
    void recompute();
    [[nodiscard]] std::string describe() const;

    CongestionThresholds thresholds_;
    CongestionLevel level_ = CongestionLevel::Unknown;
    CongestionSample lastSample_;
    std::uint64_t samplesSeen_ = 0;
    int slowRun_ = 0;
    int calmRun_ = 0;
    // The explanation captured when the level was set. Latched, because during recovery the current
    // sample is already calm and would otherwise explain nothing.
    std::string reason_;
};

}  // namespace versus::receiver

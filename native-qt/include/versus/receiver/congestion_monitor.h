#pragma once

#include <cstdint>
#include <string>

// Whole-GPU congestion sampling for the receiver (plan Task 12).
//
// Two separate questions live here and are easy to confuse:
//   * is the GPU busy (someone else's game, the encoder, a browser), and
//   * is the decoder itself falling behind (a frame takes too long, frames are dropped).
// A receiver that reports "congested" because the desktop is at 100% while its own decode is 3 ms is
// blaming the wrong thing, so the sample carries both and the level names which one fired.
//
// The monitor is pure: it takes samples and answers a level. The caller owns the DXGI query and the
// decoder counters, which is what makes the thresholds testable with injected numbers.
namespace versus::receiver {

enum class CongestionLevel {
    Unknown,    // no valid sample yet, or too few to judge
    Clear,      // nothing to say
    Busy,       // the GPU is busy but decode is keeping up
    DecoderSlow,// decode time or drops are the problem
    Congested,  // both: the GPU is saturated and the decoder is behind
};

// One sample. Percentages are 0-100, times are milliseconds.
struct CongestionSample {
    double gpuBusyPercent = 0.0;     // busiest graphics engine of the whole GPU
    double videoEnginePercent = 0.0; // the video engine specifically, when the adapter reports it
    double decodeMsAverage = 0.0;    // our own decode cost for the frames in this window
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
//   * decodeMsAverage stays 0.0. The only decode number derivable here is 1000/fps, which calls a
//     healthy 20 fps feed a slow decoder; the worker reports real decode_ms through its stats.
[[nodiscard]] CongestionSample congestionSampleForInterval(const CongestionCounters &previous,
                                                           const CongestionCounters &current);

// Named thresholds, so a log line or a diagnostics report can say why a level was chosen instead of
// just printing a number a reader has to interpret.
struct CongestionThresholds {
    double busyPercent = 85.0;
    double decodeMsAverage = 8.0;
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
    // The one place the reason sentence is spelled, so reason() cannot disagree with the numbers that
    // set the level.
    [[nodiscard]] std::string describe(double enginePercent, bool busy, bool slow) const;

    CongestionThresholds thresholds_;
    CongestionLevel level_ = CongestionLevel::Unknown;
    CongestionSample lastSample_;
    std::uint64_t samplesSeen_ = 0;
    int busyRun_ = 0;
    int slowRun_ = 0;
    int calmRun_ = 0;
    // Consecutive samples in which a Congested monitor saw only one hot axis (or none). De-escalation
    // from Congested uses the same bar as escalation, in reverse.
    int congestedRecoverRun_ = 0;
    // The explanation captured when the level was set. Latched, because during recovery the current
    // sample is already calm and would otherwise explain nothing.
    std::string reason_;
};

}  // namespace versus::receiver

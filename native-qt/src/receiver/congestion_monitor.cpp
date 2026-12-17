#include "versus/receiver/congestion_monitor.h"

#include <algorithm>

namespace versus::receiver {

namespace {

// One interval of a cumulative counter, treating a value that went backwards as a reset: the restart
// starts the count again, so the new total is the whole interval.
std::uint64_t intervalDelta(std::uint64_t previous, std::uint64_t current)
{
    return current >= previous ? current - previous : current;
}

}  // namespace

CongestionSample congestionSampleForInterval(const CongestionCounters &previous,
                                             const CongestionCounters &current)
{
    const std::uint64_t deltaDecoded = intervalDelta(previous.framesDecoded, current.framesDecoded);
    const std::uint64_t deltaDropped = intervalDelta(previous.framesDropped, current.framesDropped);
    const std::uint64_t deltaTotal = deltaDecoded + deltaDropped;
    CongestionSample sample;
    sample.valid = true;
    sample.frameDropPercent = deltaTotal == 0 ? 0.0
                                              : 100.0 * static_cast<double>(deltaDropped) /
                                                    static_cast<double>(deltaTotal);
    // decodeMsAverage stays 0.0 on purpose: see the header. A fabricated 1000/fps is the bug S04#10
    // names, and a sample with no decode measurement must not claim one.
    return sample;
}

CongestionMonitor::CongestionMonitor() = default;

CongestionMonitor::CongestionMonitor(const CongestionThresholds &thresholds)
{
    setThresholds(thresholds);
}

void CongestionMonitor::setThresholds(const CongestionThresholds &thresholds)
{
    thresholds_ = thresholds;
    thresholds_.samplesToEscalate = std::max(1, thresholds_.samplesToEscalate);
    thresholds_.samplesToRecover = std::max(1, thresholds_.samplesToRecover);
}

void CongestionMonitor::sample(const CongestionSample &sample)
{
    ++samplesSeen_;
    if (!sample.valid) {
        // A gap is not calm. It also does not escalate: the caller may simply not have a query yet.
        return;
    }
    lastSample_ = sample;
    recompute();
}

void CongestionMonitor::reset()
{
    level_ = CongestionLevel::Unknown;
    lastSample_ = {};
    samplesSeen_ = 0;
    busyRun_ = 0;
    slowRun_ = 0;
    calmRun_ = 0;
    congestedRecoverRun_ = 0;
    reason_.clear();
}

const char *CongestionMonitor::levelName() const
{
    switch (level_) {
        case CongestionLevel::Unknown:
            return "unknown";
        case CongestionLevel::Clear:
            return "clear";
        case CongestionLevel::Busy:
            return "busy";
        case CongestionLevel::DecoderSlow:
            return "decoder-slow";
        case CongestionLevel::Congested:
            return "congested";
    }
    return "unknown";
}

std::string CongestionMonitor::reason() const
{
    // The explanation is whatever justified the level when it was set, not what the newest sample
    // happens to show: during the recovery run the sample is already calm, and a reason that reads ""
    // while the level still says "congested" is the bug this latches shut.
    return level_ == CongestionLevel::Unknown || level_ == CongestionLevel::Clear ? std::string()
                                                                                 : reason_;
}
std::string CongestionMonitor::advice() const
{
    switch (level_) {
        case CongestionLevel::Busy:
            return "Another program is using the GPU. Close it, or receive at a lower resolution.";
        case CongestionLevel::DecoderSlow:
            return "The decoder is behind. Receive at a lower resolution, or switch codecs.";
        case CongestionLevel::Congested:
            return "The GPU is saturated and the decoder is behind. Close other GPU work and "
                   "receive at a lower resolution.";
        case CongestionLevel::Clear:
        case CongestionLevel::Unknown:
            break;
    }
    return {};
}

void CongestionMonitor::recompute()
{
    // The GPU is busy when either engine is saturated: a video engine at 95% with the 3D engine idle is
    // exactly the case this monitor exists to name, and videoEnginePercent used to be ignored.
    const double enginePercent = std::max(lastSample_.gpuBusyPercent, lastSample_.videoEnginePercent);
    const bool busy = enginePercent >= thresholds_.busyPercent;
    const bool slow = lastSample_.decodeMsAverage >= thresholds_.decodeMsAverage ||
                      lastSample_.frameDropPercent >= thresholds_.dropPercent;

    busyRun_ = busy ? busyRun_ + 1 : 0;
    slowRun_ = slow ? slowRun_ + 1 : 0;
    calmRun_ = (!busy && !slow) ? calmRun_ + 1 : 0;

    // Escalation needs consecutive agreeing samples; recovery needs more of them, so a level does not
    // flap on a single good window between two bad ones.
    if (calmRun_ >= thresholds_.samplesToRecover) {
        level_ = CongestionLevel::Clear;
        reason_.clear();
        congestedRecoverRun_ = 0;
        return;
    }

    // Congested is the two-axis judgement, so leaving it takes the same bar in reverse: a single-axis
    // sample (or a calm one) must hold for samplesToRecover consecutive samples before the level steps
    // down. Otherwise one window with no decode report would clear a saturated GPU.
    if (level_ == CongestionLevel::Congested) {
        const bool bothAxes = busy && slow;
        congestedRecoverRun_ = bothAxes ? 0 : congestedRecoverRun_ + 1;
        if (congestedRecoverRun_ < thresholds_.samplesToRecover) {
            return;
        }
    } else {
        congestedRecoverRun_ = 0;
    }

    if (busyRun_ >= thresholds_.samplesToEscalate && slowRun_ >= thresholds_.samplesToEscalate) {
        level_ = CongestionLevel::Congested;
        reason_ = describe(enginePercent, true, true);
        return;
    }
    if (busyRun_ >= thresholds_.samplesToEscalate) {
        level_ = CongestionLevel::Busy;
        reason_ = describe(enginePercent, true, false);
        return;
    }
    if (slowRun_ >= thresholds_.samplesToEscalate) {
        level_ = CongestionLevel::DecoderSlow;
        reason_ = describe(enginePercent, false, true);
        return;
    }
    // Under the escalation bar but not calm either: keep the previous level and its reason rather than
    // reporting a state the samples do not justify yet.
    if (level_ == CongestionLevel::Unknown) {
        level_ = CongestionLevel::Clear;
        reason_.clear();
    }
}

std::string CongestionMonitor::describe(double enginePercent, bool busy, bool slow) const
{
    // One place spells the sentence, so reason() cannot disagree with the numbers that set the level.
    std::string text;
    if (busy) {
        text = "GPU " + std::to_string(static_cast<int>(enginePercent)) + "% at or above " +
               std::to_string(static_cast<int>(thresholds_.busyPercent)) + "%";
    }
    if (slow) {
        if (!text.empty()) {
            text += "; ";
        }
        // Drops are named whenever they crossed, even when the decoder was also slow: the drop count is
        // the measurement the operator can act on fastest.
        if (lastSample_.frameDropPercent >= thresholds_.dropPercent) {
            text += "drops " + std::to_string(static_cast<int>(lastSample_.frameDropPercent)) +
                    "% at or above " + std::to_string(static_cast<int>(thresholds_.dropPercent)) + "%";
            if (lastSample_.decodeMsAverage >= thresholds_.decodeMsAverage) {
                text += "; decode " + std::to_string(static_cast<int>(lastSample_.decodeMsAverage)) +
                        " ms at or above " +
                        std::to_string(static_cast<int>(thresholds_.decodeMsAverage)) + " ms";
            }
        } else {
            text += "decode " + std::to_string(static_cast<int>(lastSample_.decodeMsAverage)) +
                    " ms at or above " +
                    std::to_string(static_cast<int>(thresholds_.decodeMsAverage)) + " ms";
        }
    }
    return text;
}

}  // namespace versus::receiver

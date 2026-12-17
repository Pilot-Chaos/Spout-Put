#include "versus/receiver/congestion_monitor.h"

#include <algorithm>

namespace versus::receiver {

CongestionMonitor::CongestionMonitor() = default;

CongestionMonitor::CongestionMonitor(const CongestionThresholds &thresholds)
    : thresholds_(thresholds)
{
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
    if (level_ == CongestionLevel::Unknown || level_ == CongestionLevel::Clear) {
        return {};
    }
    const bool busy = lastSample_.gpuBusyPercent >= thresholds_.busyPercent;
    const bool slow = lastSample_.decodeMsAverage >= thresholds_.decodeMsAverage ||
                      lastSample_.frameDropPercent >= thresholds_.dropPercent;

    std::string text;
    if (busy) {
        text = "GPU " + std::to_string(static_cast<int>(lastSample_.gpuBusyPercent)) + "% at or above " +
               std::to_string(static_cast<int>(thresholds_.busyPercent)) + "%";
    }
    if (slow) {
        if (!text.empty()) {
            text += "; ";
        }
        if (lastSample_.decodeMsAverage >= thresholds_.decodeMsAverage) {
            text += "decode " + std::to_string(static_cast<int>(lastSample_.decodeMsAverage)) +
                    " ms at or above " + std::to_string(static_cast<int>(thresholds_.decodeMsAverage)) +
                    " ms";
        } else {
            text += "drops " + std::to_string(static_cast<int>(lastSample_.frameDropPercent)) +
                    "% at or above " + std::to_string(static_cast<int>(thresholds_.dropPercent)) + "%";
        }
    }
    return text;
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
    const bool busy = lastSample_.gpuBusyPercent >= thresholds_.busyPercent;
    const bool slow = lastSample_.decodeMsAverage >= thresholds_.decodeMsAverage ||
                      lastSample_.frameDropPercent >= thresholds_.dropPercent;

    busyRun_ = busy ? busyRun_ + 1 : 0;
    slowRun_ = slow ? slowRun_ + 1 : 0;
    calmRun_ = (!busy && !slow) ? calmRun_ + 1 : 0;

    // Escalation needs consecutive agreeing samples; recovery needs more of them, so a level does not
    // flap on a single good window between two bad ones.
    if (calmRun_ >= thresholds_.samplesToRecover) {
        level_ = CongestionLevel::Clear;
        return;
    }
    if (busyRun_ >= thresholds_.samplesToEscalate && slowRun_ >= thresholds_.samplesToEscalate) {
        level_ = CongestionLevel::Congested;
        return;
    }
    if (busyRun_ >= thresholds_.samplesToEscalate) {
        level_ = CongestionLevel::Busy;
        return;
    }
    if (slowRun_ >= thresholds_.samplesToEscalate) {
        level_ = CongestionLevel::DecoderSlow;
        return;
    }
    // Under the escalation bar but not calm either: keep the previous level rather than reporting a
    // state the samples do not justify yet.
    if (level_ == CongestionLevel::Unknown) {
        level_ = CongestionLevel::Clear;
    }
}

}  // namespace versus::receiver

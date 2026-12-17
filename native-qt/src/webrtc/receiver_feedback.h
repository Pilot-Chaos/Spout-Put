#pragma once

#include "versus/webrtc/media_clock.h"
#include "versus/webrtc/webrtc_client.h"
#include <algorithm>
#include <atomic>
#include <functional>
#include <mutex>
#include <utility>

namespace versus::webrtc {

// Observe authenticated RTCP receiver reports, without changing media clocks.
// Learn that a receiver reports regularly before using silence as a failure
// signal. Receivers without reports retain ordinary ICE failure detection.
//
// A report for the primary video SSRC may also carry the RFC 3550 report block,
// from which loss and round-trip time are derived for diagnostics only.
class ReceiverFeedback {
  public:
    explicit ReceiverFeedback(std::function<int64_t()> nowMs = {})
        : nowMs_(std::move(nowMs)) {}

    void received(const uint8_t *videoBlock = nullptr, uint32_t arrival = 0) {
        const auto now = nowMs();
        std::lock_guard lock(mutex_);
        if (lastMs_) longestGapMs_ = std::max(longestGapMs_, now - lastMs_);
        else firstMs_ = now;
        lastMs_ = now;
        ++reports_;
        if (!videoBlock) return;

        // RFC 3550 section 6.4.1 report block: fraction lost at byte 4, LSR at
        // bytes 16-19 and DLSR at 20-23 (both 32-bit big-endian).
        videoLossPercent_ = static_cast<double>(videoBlock[4]) * (100.0 / 256.0);
        const uint32_t lastSr = read32(videoBlock + 16);
        const uint32_t delaySinceLastSr = read32(videoBlock + 20);
        // Compact-NTP arrival minus LSR minus DLSR is the round trip in units
        // of 1/65536 s. An LSR of zero means the receiver has not seen our SR,
        // and an elapsed of 10 s or more is stale rather than a measurement.
        const uint32_t elapsed = arrival - lastSr - delaySinceLastSr;
        videoRttMs_ = (lastSr != 0 && elapsed < 10u * 65536u)
            ? static_cast<double>(elapsed) * (1000.0 / 65536.0)
            : -1.0;
        videoReportMs_ = now;
        hasVideoReport_ = true;
    }

    void videoRetransmitted() {
        videoRetransmitted_.fetch_add(1, std::memory_order_relaxed);
    }

    VideoTransportStats videoStats() const {
        const auto now = nowMs();
        VideoTransportStats result;
        result.retransmitted = videoRetransmitted_.load(std::memory_order_relaxed);
        std::lock_guard lock(mutex_);
        if (hasVideoReport_ && now - videoReportMs_ <= 10000) {
            result.lossPercent = videoLossPercent_;
            result.rttMs = videoRttMs_;
        }
        return result;
    }

    ReceiverFeedbackStatus status() const {
        std::lock_guard lock(mutex_);
        ReceiverFeedbackStatus result;
        result.reports = reports_;
        if (lastMs_) result.ageMs = std::max<int64_t>(0, nowMs() - lastMs_);
        if (reports_ >= 3 && lastMs_ - firstMs_ >= 10000)
            result.timeoutMs = std::clamp<int64_t>(longestGapMs_ * 3 + 1000, 15000, 60000);
        return result;
    }
  private:
    static uint32_t read32(const uint8_t *p) {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
               (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    }

    int64_t nowMs() const { return nowMs_ ? nowMs_() : mediaTime100ns() / 10000; }

    mutable std::mutex mutex_;
    std::function<int64_t()> nowMs_;
    int64_t firstMs_ = 0, lastMs_ = 0, longestGapMs_ = 0;
    uint64_t reports_ = 0;
    int64_t videoReportMs_ = 0;
    bool hasVideoReport_ = false;
    double videoLossPercent_ = -1.0, videoRttMs_ = -1.0;
    std::atomic<uint64_t> videoRetransmitted_{0};
};
} // namespace versus::webrtc

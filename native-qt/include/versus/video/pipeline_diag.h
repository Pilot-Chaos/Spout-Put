#pragma once

#include <QtCore/QString>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

namespace versus::diag {

// Per-phase instrumentation for the paced encode loop. It exists because the
// existing [VideoPath] line reports `hqEncode` as a single number that covers
// only the encode leg, and is capped at 10 lines per session, so it cannot
// separate the pack from the BGRA-to-NV12 conversion and cannot show a stalled
// run. Sums and maxima only: the maxima are what the frame budget is measured
// against, and a percentile accumulator would be a component nothing acts on.
//
// Default off. GAME_CAPTURE_PIPELINE_DIAG must be set for anything to be
// recorded, so the shipped build does not pay for the timestamps.

// One frame's measured phases, in microseconds. Naming matters here, because
// the pack and the conversion are timed by different brackets:
//
//   fuseUs   - packAlphaFrameForHq only: the side-by-side pack (2W x H BGRA out)
//   encodeUs - encodeWithSourceTimestamp: the BGRA-to-NV12 conversion, the
//              aspect-fit blit, and the enqueue into the encoder. The
//              conversion is inside this bracket, not inside fuseUs.
//
// After the fused GPU pass lands, pack and convert stop having a boundary
// between them and both move into fuseUs. Until then the split above is what
// the numbers mean, and reading fuseUs as "pack plus convert" is wrong.
struct FramePhases {
    int64_t waitUs = 0;
    int64_t graceUs = 0;
    int64_t fuseUs = 0;
    int64_t encodeUs = 0;
    int64_t sendUs = 0;
    // frameAgeUs: publication to consume, measured at the latestVideoFrameMutex_
    // hand-off against the captured frame's own timestamp.
    // captureToEncodeLagUs: capture callback entry to that same consume point.
    int64_t frameAgeUs = 0;
    int64_t captureToEncodeLagUs = 0;
    // Wall time this frame's cycle actually took, as the timed region measured
    // it. This is the interval the phase sum is checked against: the loop owns
    // wait and grace, the encode path owns fuse, encode and send, and this is
    // the total both of them are part of.
    int64_t totalUs = 0;
    // False when the loop replayed cachedVideoFrame_ instead of consuming a
    // freshly published one.
    bool fresh = false;
    // BASE (unpacked) dimensions of the captured frame.
    int baseWidth = 0;
    int baseHeight = 0;
    // What the encoder was configured to emit, which is the packed geometry when
    // packing is on. This is the geometry the size invariant is checked against.
    int wireWidth = 0;
    int wireHeight = 0;
    int frameRate = 0;
    int bitrateKbps = 0;
    // What the encoder was configured as, not what the config requested: a
    // codec fallback changes the answer mid-run.
    std::string codec;
    // The NV12 byte count this frame's encoder geometry implies, checked against
    // wireWidth/wireHeight. It is the intended size, not a measurement of the
    // encoder's own input buffer, which nothing here can see.
    std::size_t bytesOut = 0;
};

namespace detail {

inline int64_t steadyNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace detail

// Read live rather than cached: qputenv/qunsetenv are the documented way to
// control it, and a cached verdict makes the gate order-dependent.
inline bool enabled() {
    return !qgetenv("GAME_CAPTURE_PIPELINE_DIAG").isEmpty();
}

// The only correct size for a packed NV12 frame: 2W x H x 1.5 for a frame whose
// base dimensions are baseWidth x baseHeight. Kept as a free function because
// every path that produces a packed frame owes this invariant, not only the
// shader.
inline std::size_t expectedNv12Bytes(int baseWidth, int baseHeight) {
    if (baseWidth <= 0 || baseHeight <= 0) {
        return 0;
    }
    return static_cast<std::size_t>(baseWidth) * 2u *
           static_cast<std::size_t>(baseHeight) * 3u / 2u;
}

// packedWidth/packedHeight are the dimensions the encoder was configured with,
// i.e. the doubled width when packing is on. Zero/zero means no geometry is
// known, which the size check treats as nothing to report rather than as a
// mismatch; any real geometry must match bytesOut exactly.
inline bool validateBytes(int packedWidth, int packedHeight, std::size_t bytesOut) {
    if (packedWidth < 0 || packedHeight < 0) {
        return false;
    }
    const std::size_t expected = static_cast<std::size_t>(packedWidth) *
                                 static_cast<std::size_t>(packedHeight) * 3u / 2u;
    return bytesOut == expected;
}

// Phase sum must account for the frame's own wall time, but only when the loop
// was NOT idle: an idle slot legitimately sums below the interval because
// nothing was waiting on it.
//
// An over-budget frame is an overrun, not a residual error. `fuseUs + encodeUs`
// above the interval is attributed work, so it is subtracted before the
// leftover is judged: a 30 ms encode against a 16.7 ms interval is a budget
// result, and blaming the instrumentation for it would be wrong. What is a
// violation is wall time that no phase accounts for - an untimed gap - and it
// is measured against the frame's own observed total rather than the nominal
// interval, because the cycle can be shorter or longer than the nominal slot.
//
// An overrun is the normal case while the two-pass cost stands (the pack alone
// is ~11.7 ms at 1080p against a 16.7 ms slot), so it is counted, never logged
// per frame. Only the two genuine instrumentation errors - the size invariant
// and an unexplained gap - reach the log from here.
inline bool overranInterval(const FramePhases &frame, int64_t loopIntervalUs) {
    return loopIntervalUs > 0 && frame.fuseUs + frame.encodeUs > loopIntervalUs;
}

inline bool validate(const FramePhases &frame, int64_t loopIntervalUs) {
    // The size invariant is checked against the encoder's on-the-wire geometry,
    // not against the base dimensions it was derived from, so a mismatch
    // between what a frame was packed to and what the encoder was configured to
    // receive is a failure rather than a tautology. It proves agreement with the
    // intended geometry. It does NOT prove the encoder allocated a buffer of
    // that size, because this cannot see the encoder's own input buffer.
    if (!validateBytes(frame.wireWidth, frame.wireHeight, frame.bytesOut)) {
        spdlog::error(
            "[PipelineDiag] bytesOut={} does not equal the encoder geometry {}x{} x 1.5 = {}"
            " (base {}x{})",
            frame.bytesOut,
            frame.wireWidth,
            frame.wireHeight,
            static_cast<std::size_t>(std::max(0, frame.wireWidth)) *
                static_cast<std::size_t>(std::max(0, frame.wireHeight)) * 3u / 2u,
            frame.baseWidth,
            frame.baseHeight);
        return false;
    }
    if (loopIntervalUs <= 0) {
        return true;
    }
    const int64_t toleranceUs = std::max<int64_t>(500, loopIntervalUs / 50);
    const int64_t phaseSumUs = frame.waitUs + frame.graceUs + frame.fuseUs +
                               frame.encodeUs + frame.sendUs;
    // What one of the two can be trusted to cover: the phases themselves, or
    // the timed region's own measurement of the cycle. An idle slot has no
    // total and is covered by its phases, so it cannot be flagged for the wall
    // time it was not working through.
    const int64_t observedUs = std::max(phaseSumUs, frame.totalUs);
    const int64_t attributedOverrunUs =
        std::max<int64_t>(0, frame.fuseUs + frame.encodeUs - loopIntervalUs);
    const int64_t unattributedUs = observedUs - phaseSumUs - attributedOverrunUs;
    if (unattributedUs > toleranceUs) {
        spdlog::error(
            "[PipelineDiag] residual {} us of {} us observed exceeds tolerance {} us "
            "(phase sum={} wait={} grace={} fuse={} encode={} send={})",
            unattributedUs,
            observedUs,
            toleranceUs,
            phaseSumUs,
            frame.waitUs,
            frame.graceUs,
            frame.fuseUs,
            frame.encodeUs,
            frame.sendUs);
        return false;
    }
    return true;
}

// Accumulates sums and maxima per phase over one wall-clock window, then renders
// them. Every number is tagged with the settings in force, so a measurement can
// never be read without knowing which point of the range it came from.
//
// Single-threaded by construction: the encode thread is the only caller.
class PipelineDiag {
  public:
    void record(const FramePhases &frame) {
        if (!enabled()) {
            return;
        }
        ++frameCount_;
        totalWaitUs_ += frame.waitUs;
        totalGraceUs_ += frame.graceUs;
        totalFuseUs_ += frame.fuseUs;
        totalEncodeUs_ += frame.encodeUs;
        totalSendUs_ += frame.sendUs;
        totalFrameAgeUs_ += frame.frameAgeUs;
        totalCaptureToEncodeLagUs_ += frame.captureToEncodeLagUs;
        maxWaitUs_ = std::max(maxWaitUs_, frame.waitUs);
        maxGraceUs_ = std::max(maxGraceUs_, frame.graceUs);
        maxFuseUs_ = std::max(maxFuseUs_, frame.fuseUs);
        maxEncodeUs_ = std::max(maxEncodeUs_, frame.encodeUs);
        maxSendUs_ = std::max(maxSendUs_, frame.sendUs);
        maxFrameAgeUs_ = std::max(maxFrameAgeUs_, frame.frameAgeUs);
        maxCaptureToEncodeLagUs_ =
            std::max(maxCaptureToEncodeLagUs_, frame.captureToEncodeLagUs);
        if (!frame.fresh) {
            ++replayedFrames_;
        }
        if (overranInterval(frame, frameIntervalUs_)) {
            ++overrunFrames_;
        }
        if (!validate(frame, std::max(frame.totalUs, frameIntervalUs_))) {
            ++violations_;
        }
        lastSettings_ = frame;
    }

    // The loop interval in force for the frames in the current window. Passed in
    // because the interval follows the configured frame rate, which can change
    // mid-run.
    void setLoopIntervalUs(int64_t loopIntervalUs) { frameIntervalUs_ = loopIntervalUs; }

    // Frames that reached at least one peer, from the distinct source PTS values
    // the send path confirmed. This counts frames delivered, once each, however
    // many viewers received them; it is not a per-peer figure.
    // videoFramesSent_ counts encodes instead, which is a different number.
    void setFramesDeliveredToPeers(std::size_t frames) {
        framesDeliveredToPeers_ = frames;
    }

    // One line per 5s wall-clock window, then the window restarts. Returns an
    // empty string when the window is not due, when nothing was recorded, or
    // when the counters are disabled. Deliberately NOT capped by a fixed line
    // count: a uniformly slow run and a stalled run must both keep producing
    // lines.
    std::string report() const {
        if (!enabled() || frameCount_ == 0) {
            return "";
        }
        const int64_t nowUs = detail::steadyNowUs();
        if (nowUs - lastReportUs_ < 5000000LL) {
            return "";
        }
        const std::string line = render(nowUs);
        lastReportUs_ = nowUs;
        resetWindow();
        return line;
    }

    unsigned frameCount() const { return frameCount_; }
    int64_t totalFuseUs() const { return totalFuseUs_; }
    int64_t maxEncodeUs() const { return maxEncodeUs_; }
    unsigned violations() const { return violations_; }

  private:
    std::string render(int64_t nowUs) const {
        const auto avg = [this](int64_t total) { return total / static_cast<int64_t>(frameCount_); };
        const int64_t windowMs = (nowUs - lastReportUs_) / 1000;
        std::string line;
        line.reserve(512);
        line += "[PipelineDiag] windowMs=" + std::to_string(windowMs);
        line += " base=" + std::to_string(lastSettings_.baseWidth) + "x" +
                std::to_string(lastSettings_.baseHeight);
        line += " fps=" + std::to_string(lastSettings_.frameRate);
        line += " bitrateKbps=" + std::to_string(lastSettings_.bitrateKbps);
        line += " codec=" + lastSettings_.codec;
        line += " frames=" + std::to_string(frameCount_);
        line += " replayed=" + std::to_string(replayedFrames_);
        line += " overrunFrames=" + std::to_string(overrunFrames_);
        line += " overrunPct=" + std::to_string(
            static_cast<int>(static_cast<double>(overrunFrames_) * 100.0 /
                             static_cast<double>(frameCount_)));
        line += " violations=" + std::to_string(violations_);
        line += " deliveredToPeers=" + std::to_string(framesDeliveredToPeers_);
        line += " avgUs[wait=" + std::to_string(avg(totalWaitUs_));
        line += " grace=" + std::to_string(avg(totalGraceUs_));
        line += " fuse=" + std::to_string(avg(totalFuseUs_));
        line += " encode=" + std::to_string(avg(totalEncodeUs_));
        line += " send=" + std::to_string(avg(totalSendUs_));
        line += " frameAge=" + std::to_string(avg(totalFrameAgeUs_));
        line += " captureLag=" + std::to_string(avg(totalCaptureToEncodeLagUs_)) + "]";
        line += " maxUs[wait=" + std::to_string(maxWaitUs_);
        line += " grace=" + std::to_string(maxGraceUs_);
        line += " fuse=" + std::to_string(maxFuseUs_);
        line += " encode=" + std::to_string(maxEncodeUs_);
        line += " send=" + std::to_string(maxSendUs_);
        line += " frameAge=" + std::to_string(maxFrameAgeUs_);
        line += " captureLag=" + std::to_string(maxCaptureToEncodeLagUs_) + "]";
        line += " bytesOut=" + std::to_string(lastSettings_.bytesOut);
        line += " expectedBytesOut=" +
                std::to_string(expectedNv12Bytes(lastSettings_.baseWidth,
                                                 lastSettings_.baseHeight));
        line += " wire=" + std::to_string(lastSettings_.wireWidth) + "x" +
                std::to_string(lastSettings_.wireHeight);
        return line;
    }

    // Window accumulators. report() renders them, then restarts the window.
    void resetWindow() const {
        frameCount_ = 0;
        replayedFrames_ = 0;
        overrunFrames_ = 0;
        violations_ = 0;
        framesDeliveredToPeers_ = 0;
        totalWaitUs_ = 0;
        totalGraceUs_ = 0;
        totalFuseUs_ = 0;
        totalEncodeUs_ = 0;
        totalSendUs_ = 0;
        totalFrameAgeUs_ = 0;
        totalCaptureToEncodeLagUs_ = 0;
        maxWaitUs_ = 0;
        maxGraceUs_ = 0;
        maxFuseUs_ = 0;
        maxEncodeUs_ = 0;
        maxSendUs_ = 0;
        maxFrameAgeUs_ = 0;
        maxCaptureToEncodeLagUs_ = 0;
    }

    mutable unsigned frameCount_ = 0;
    mutable unsigned replayedFrames_ = 0;
    mutable unsigned overrunFrames_ = 0;
    mutable unsigned violations_ = 0;
    mutable std::size_t framesDeliveredToPeers_ = 0;
    mutable int64_t totalWaitUs_ = 0;
    mutable int64_t totalGraceUs_ = 0;
    mutable int64_t totalFuseUs_ = 0;
    mutable int64_t totalEncodeUs_ = 0;
    mutable int64_t totalSendUs_ = 0;
    mutable int64_t totalFrameAgeUs_ = 0;
    mutable int64_t totalCaptureToEncodeLagUs_ = 0;
    mutable int64_t maxWaitUs_ = 0;
    mutable int64_t maxGraceUs_ = 0;
    mutable int64_t maxFuseUs_ = 0;
    mutable int64_t maxEncodeUs_ = 0;
    mutable int64_t maxSendUs_ = 0;
    mutable int64_t maxFrameAgeUs_ = 0;
    mutable int64_t maxCaptureToEncodeLagUs_ = 0;
    // Follows the configured frame rate, which can change mid-run.
    int64_t frameIntervalUs_ = 0;
    mutable int64_t lastReportUs_ = detail::steadyNowUs();
    FramePhases lastSettings_{};
};

}  // namespace versus::diag

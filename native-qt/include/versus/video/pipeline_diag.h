#pragma once

// qgetenv returns a QByteArray by value, so this needs the definition rather
// than the forward declaration qglobal.h carries: TUs that included this header
// first failed on an incomplete type.
#include <QtCore/QByteArray>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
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
//   fuseUs   - packAlphaFrameForHq: the fused pack AND BGRA-to-NV12 conversion,
//              which since the fused pass landed have no boundary between them.
//              On the GPU path it also covers the upload, the dispatch and the
//              readback, because those are that pass's own cost. On the CPU
//              fallback it is the whole `fuseToPackedNv12` kernel.
//   encodeUs - encodeWithSourceTimestamp: for a fused NV12 frame, the copy into
//              the encoder's sample and the transform call. The
//              BGRA-to-NV12 conversion used to be inside this bracket; it is not
//              any more, and reading a small encodeUs against a large fuseUs is
//              the fused path, not a measurement error.
//
// Before the fused pass landed, `fuseUs` was the 2W x H BGRA pack alone and the
// conversion sat in `encodeUs`. The split above is what the two brackets mean
// now, and comparing a fused run's numbers against a pre-fusion run's is
// comparing different brackets.
struct FramePhases {
    int64_t waitUs = 0;
    int64_t graceUs = 0;
    int64_t fuseUs = 0;
    int64_t encodeUs = 0;
    int64_t sendUs = 0;
    // gpuPackUs: the GPU-side interval of the pack DISPATCH, from D3D11 timestamp
    // queries. It is a SUB-INTERVAL of fuseUs and not an addition to it: fuseUs is
    // the host wall time of the whole fused pass, which already contains the
    // dispatch's execution. It is therefore NOT part of the residual check's
    // phase sum - adding it there would count the same GPU time twice and make
    // validate() flag a residual that is not there. It is reported beside the
    // other phases because it is the one figure that separates the GPU's work from
    // the host copies fuseUs also covers.
    //
    // ZERO IS NOT A MEASUREMENT HERE. A zero means no sample was obtained this
    // frame, and `gpuPackResolved` says which of the two it is.
    int64_t gpuPackUs = 0;
    // True when this frame's gpuPackUs had a GPU sample owed to it, i.e. the GPU
    // pack path ran with timing on. False when packing was off, or the pack did
    // not reach its timing block.
    bool gpuPackAttempted = false;
    // True when that sample was actually obtained. `gpuPackAttempted &&
    // !gpuPackResolved` is a sample that could not be resolved, and it is counted
    // in the window's gpuUnresolved= rather than recorded as a zero.
    bool gpuPackResolved = false;
    // frameAgeUs: publication to consume, measured at the latestVideoFrameMutex_
    // hand-off against the captured frame's own timestamp. Reported only when
    // that stamp is known to share the steady clock's epoch; 0 otherwise, which
    // is "not measured" rather than "no latency".
    // captureToEncodeLagUs: capture callback entry to that same consume point.
    int64_t frameAgeUs = 0;
    int64_t captureToEncodeLagUs = 0;
    // True when this frame's phase block actually ran, i.e. the frame reached
    // the encode path and carries real geometry. A frame that returned before
    // that point has no timings and no settings, and recording it would dilute
    // the window's averages with zeros and overwrite its settings with 0x0.
    bool measured = false;
    // Wall time this frame's cycle actually took, as the timed region measured
    // it: the loop measures it from the wait's start to the end of the encode,
    // for an encoded frame and for a slot that encoded nothing. It is the
    // interval the phase sum is checked against - the loop owns wait and grace,
    // the encode path owns fuse, encode and send, and this is the total both of
    // them are part of. A zero here means the caller did not measure the slot,
    // which blinds the residual check, so the loop sets it on every record.
    int64_t totalUs = 0;
    // False when the loop replayed cachedVideoFrame_ instead of consuming a
    // freshly published one.
    bool fresh = false;
    // What this record represents. The three cases the line has to keep apart
    // are a frame that was encoded, a loop that ran with no active video track,
    // and an active loop that had no frame to encode; `frames=` alone cannot
    // tell the first from frame loss, and none of them from the loop stopping.
    enum class Slot { Frame, Idle, NoFrame };
    Slot slot = Slot::Frame;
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
    // The NV12 byte count this frame's wire geometry implies, checked against
    // wireWidth/wireHeight. Both are derived from the app's packing state, so
    // agreement is self-consistency, NOT a measurement of what the encoder
    // allocated: nothing in this file can see that buffer. The real byte count
    // has to come from the encoder's input buffer at the ingest site.
    std::size_t bytesOut = 0;
};

namespace detail {

inline int64_t steadyNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace detail

// Whether a capture stamp may be subtracted from a steady-clock reading to give
// an age. Both conditions matter: a stamp from another epoch makes the
// subtraction an epoch difference (days), and a ZERO stamp is not a time at all
// - desktop duplication reports zero when only the pointer moved - so
// subtracting it yields the machine's uptime. Either way the result would look
// like a plausible number, which is the defect class no gate catches.
inline bool frameAgeMeasurable(bool timestampIsSteadyClock, int64_t timestamp) {
    return timestampIsSteadyClock && timestamp > 0;
}

// Read live rather than cached: qputenv/qunsetenv are the documented way to
// control it, and a cached verdict makes the gate order-dependent.
inline bool enabled() {
    return !qgetenv("GAME_CAPTURE_PIPELINE_DIAG").isEmpty();
}

// The empty state of a per-window phase MINIMUM, in microseconds. Deliberately
// INT64_MAX and not 0: a zero-microsecond phase is a real reading on this
// workload (a fused pack can round to 0 us at a small geometry), so 0 would make
// "no frame recorded in this window" and "the minimum was measured as zero" the
// same number. render() prints 0 for the empty state, which is the existing
// convention for an unmeasured field on this line (see `writerBytesPerSec=0`),
// but the accessor cannot be read as a measurement while the slot is empty.
inline constexpr int64_t kPhaseMinimumEmpty = std::numeric_limits<int64_t>::max();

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

// The NV12 byte count for a frame of exactly width x height: W x H x 1.5. This
// is what the wire geometry in force owes, whether or not the pack doubled the
// width, so it is the honest source for bytesOut on the unpacked path too.
inline std::size_t expectedNv12BytesForGeometry(int width, int height) {
    if (width <= 0 || height <= 0) {
        return 0;
    }
    return static_cast<std::size_t>(width) * static_cast<std::size_t>(height) *
           3u / 2u;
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

// Spec §8.1 row 3 ("Encoder ingest | bytesOut equals 2W x H x 1.5 | mismatch on
// any frame"), as a measurement rather than a re-derivation.
//
// `producedBytes` is the byte count of the buffer the encoder is actually
// handed - the size of the vector that is written to the pipe, read at the
// ingest site. `frameWidth`/`frameHeight` are that same frame's own dimensions,
// which the pack has already doubled when packing is on, so the frame carries
// the 2W x H this row names. The two sides come from independent sources (the
// encoder's allocation and the captured frame), which is what makes a
// disagreement possible here. The wire-geometry comparison in validate() cannot
// disagree with itself: both of its operands are computed from one packing
// state, so agreement there is self-consistency and nothing more.
inline bool ingestBytesMatchFrameGeometry(std::size_t producedBytes,
                                          int frameWidth,
                                          int frameHeight) {
    const std::size_t expected = expectedNv12BytesForGeometry(frameWidth, frameHeight);
    return expected != 0 && producedBytes == expected;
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

// Fills the fields a slot takes from its caller, and is the one place the
// caller-side wiring can be exercised without an encoder or a live loop.
//
// `totalUs` is the whole point: it is the slot's real interval, and
// validate()'s residual branch can only find untimed work by comparing the
// phase sum against it. Leaving it at 0 makes observedUs collapse to the phase
// sum, so the check returns true for a frame that spent 20 ms on nothing - a
// check that cannot fail while reporting success. The encode path does not set
// it; the loop does, for every kind, through here and through its lambda.
inline void prepareSlot(FramePhases &frame,
                        FramePhases::Slot slot,
                        int64_t waitStartUs,
                        int64_t nowUs,
                        int frameRate,
                        int bitrateKbps) {
    frame.slot = slot;
    frame.totalUs = nowUs - waitStartUs;
    frame.frameRate = frameRate;
    frame.bitrateKbps = bitrateKbps;
}

inline bool validate(const FramePhases &frame, int64_t loopIntervalUs) {
    // The size invariant checks bytesOut against the encoder's on-the-wire
    // geometry, which is the widened geometry when packing is on and the base
    // geometry when it is off. `bytesOut` is derived from that same geometry, so
    // agreement proves the app's own bookkeeping is self-consistent and nothing
    // more: it cannot catch an encoder configured at a width this frame was not
    // packed for, and it does NOT prove the encoder allocated a buffer of that
    // size. A real byte count needs the produced buffer, which lives at the
    // encoder's ingest site and is not visible from here.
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
    // gpuPackUs is deliberately absent: it is a sub-interval of fuseUs, already
    // counted there by the wall clock that contains it. Summing both would report
    // the dispatch's GPU time twice and turn a correct frame into a residual
    // violation.
    const int64_t phaseSumUs = frame.waitUs + frame.graceUs + frame.fuseUs +
                               frame.encodeUs + frame.sendUs;
    // What the timed region can be trusted to cover, which is the larger of the
    // phases themselves and the region's own measurement of the cycle. The only
    // records that reach here are measured frames: PipelineDiag::record returns
    // early for an idle slot and for a frame that never reached the phase block,
    // so neither can be flagged for wall time it did not attribute.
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
        if (frame.slot == FramePhases::Slot::Idle) {
            // The loop ran with no active video track, so nothing could be
            // encoded. Recorded anyway, because a run that encodes nothing and
            // a loop that is not running at all must not look the same in the
            // log. It contributes no phase time and no frame, and it carries no
            // geometry, so it is not a frame's settings.
            ++idleSlots_;
            ++slotCount_;
            return;
        }
        if (frame.slot == FramePhases::Slot::NoFrame) {
            // Active track, but no frame was available to encode. This is the
            // case that must stay distinct from an idle loop: it is where frame
            // loss would show, and where the loop was working rather than idling.
            ++noFrameSlots_;
            ++slotCount_;
            return;
        }
        if (!frame.measured) {
            // The frame did not reach the phase block, so it has no timings and
            // no settings. It is neither a frame nor an idle slot and is not
            // counted; the wait it consumed shows in the next slot's phases.
            return;
        }
        ++slotCount_;
        ++frameCount_;
        // The interval the residual check judges this frame by. Recorded so a
        // gate can prove the caller supplied one: a record with totalUs left at
        // 0 makes the check pass on a phase sum alone, which is how a missing
        // caller-side assignment hides.
        lastObservedTotalUs_ = frame.totalUs;
        if (frame.totalUs <= 0) {
            // validate() would report nothing wrong with this record, because a
            // zero total collapses it to the phase sum. Say so instead of
            // printing a residual verdict that was never made: this is the
            // failure mode where the instrument looks like it checked.
            ++unmeasuredFrames_;
            spdlog::error(
                "[PipelineDiag] frame recorded with no totalUs: the residual check "
                "cannot judge it (phase sum={} fuse={} encode={})",
                frame.waitUs + frame.graceUs + frame.fuseUs + frame.encodeUs +
                    frame.sendUs,
                frame.fuseUs,
                frame.encodeUs);
        }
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
        // Minimums, for the same reason the maxima are here: the phases are a
        // distribution and the two ends answer different questions. A maximum is
        // what a budget is measured against; a minimum is what a cost actually
        // is, because on this bandwidth-bound workload the spread is ~2 ms and
        // the mean moves with it. There is deliberately still no percentile: a
        // p50 needs a histogram, and the minimum carries the reproducible signal
        // (R81: minimums reproduce to ~5%, means move ~2000 us).
        recordPhaseMinimum(waitMinUs_, frame.waitUs);
        recordPhaseMinimum(graceMinUs_, frame.graceUs);
        recordPhaseMinimum(fuseMinUs_, frame.fuseUs);
        recordPhaseMinimum(encodeMinUs_, frame.encodeUs);
        recordPhaseMinimum(sendMinUs_, frame.sendUs);
        recordPhaseMinimum(frameAgeMinUs_, frame.frameAgeUs);
        recordPhaseMinimum(captureToEncodeLagMinUs_, frame.captureToEncodeLagUs);
        // The GPU phase. A sample that was owed but not obtained is COUNTED, not
        // recorded as a zero: averaging zeros in would report a cheap dispatch for
        // a frame whose dispatch was never seen, which is the exact confusion the
        // packer's gpuTimingAvailable() exists to prevent one level down.
        if (frame.gpuPackAttempted) {
            if (frame.gpuPackResolved) {
                ++gpuSamples_;
                totalGpuPackUs_ += frame.gpuPackUs;
                maxGpuPackUs_ = std::max(maxGpuPackUs_, frame.gpuPackUs);
                recordPhaseMinimum(gpuPackMinUs_, frame.gpuPackUs);
            } else {
                ++gpuUnresolvedSamples_;
            }
        }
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
    //
    // This takes the DELTA for the frame being recorded, not a running total:
    // the caller holds the app's monotonic counter and subtracts its own last
    // reading. A total handed in here would grow without bound and be useless
    // as a rate, and resetting the app's counter from here would corrupt it.
    void addFramesDeliveredToPeers(std::size_t framesThisRecord) {
        framesDeliveredToPeers_ += framesThisRecord;
    }

    // --- Encoder ingest. Recorded from the encoder rather than from the loop:
    // the enqueue side runs on whichever thread is encoding and the writer side
    // on the writer thread, and priming can reach the same path from a
    // configuration call, so every one of these is atomic. The phase
    // accumulators above are not, because the loop is their only caller.
    //
    // The two backpressure walls are counted separately on purpose: a full
    // frame-depth queue and a full byte-depth queue are different causes, and
    // one counter would hide which wall the encoder hit.
    void recordIngestBackpressure(bool byteDepth) {
        if (!enabled()) {
            return;
        }
        if (byteDepth) {
            ingestBackpressureBytes_.fetch_add(1, std::memory_order_relaxed);
        } else {
            ingestBackpressureFrames_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // The encoder took the frame's timestamp and produced no packet inside its
    // budget: the bounded identity pipeline stalled, which is not the same
    // failure as a full queue.
    void recordIngestStall() {
        if (!enabled()) {
            return;
        }
        ingestStalled_.fetch_add(1, std::memory_order_relaxed);
    }

    // The external path's held-packet cap discarded a packet. Non-zero means the
    // caller is not draining the batch-return list as fast as the parser fills
    // it, and frames are being lost at the cap; zero is the intended reading and
    // says the cap was never reached in this window. Counted beside the ingest
    // counters because a cap drop is an ingest-side loss, not a send failure.
    void recordExternalHeldDrop() {
        if (!enabled()) {
            return;
        }
        externalHeldPacketDrops_.fetch_add(1, std::memory_order_relaxed);
    }

    // Queue depth high-water, in frames and in bytes. Sampled where a frame is
    // enqueued, because that is the only point at which the queue grows.
    void recordQueueDepth(std::size_t frames, std::size_t bytes) {
        if (!enabled()) {
            return;
        }
        raiseHighWater(queueDepthHighWaterFrames_, frames);
        raiseHighWater(queueDepthHighWaterBytes_, bytes);
    }

    // The size invariant, as measured as the recording site can make it.
    // `producedBytes` is the buffer the encoder is handed; `frameWidth`/
    // `frameHeight` are the frame it was handed. A mismatch is counted for every
    // frame and logged once per window: an encoder whose geometry disagrees with
    // the frame it is handed disagrees on every frame of that run, so logging
    // each one would reproduce the per-frame flood this instrument exists to
    // remove.
    //
    // WHETHER THE COMPARISON CAN FIRE IS A PROPERTY OF THE CALLER, NOT OF THIS
    // FUNCTION. Where the caller passes the FRAME's own buffer size - the Media
    // Foundation passthrough - it is a measurement. Where the caller passes a
    // buffer that was sized from the encoder's configured geometry, and a guard
    // upstream has already refused any frame whose geometry differs from that
    // same configuration, the two operands descend from one number and the
    // comparison cannot fail. See `ingestSizeMismatchCount()` for the branch
    // table; the FFmpeg NV12 passthrough is the derived case.
    //
    // WHAT A MISMATCH MEANS, and what it does not. A produced buffer sized and
    // filled for the ENCODER CONFIG's geometry reads ZERO when the config and the
    // frame agree. When they disagree it reads EVERY frame, and that is a
    // legitimate configuration rather than a defect: convertBGRAtoNV12 begins
    // with blitBgraAspectFit, which deliberately resamples a frame whose geometry
    // differs from the configured destination. So a non-zero count says "encoder
    // geometry differs from frame geometry" and is NOT by itself evidence that
    // the buffer is the wrong size - the two cases are indistinguishable from
    // here, because both operands of the comparison are derived and neither is
    // the encoder's own allocation.
    void recordIngestBytes(std::size_t producedBytes, int frameWidth, int frameHeight) {
        if (!enabled()) {
            return;
        }
        lastIngestBytes_.store(producedBytes, std::memory_order_relaxed);
        ingestFrames_.fetch_add(1, std::memory_order_relaxed);
        if (ingestBytesMatchFrameGeometry(producedBytes, frameWidth, frameHeight)) {
            return;
        }
        if (ingestSizeMismatches_.fetch_add(1, std::memory_order_relaxed) == 0) {
            spdlog::warn(
                "[PipelineDiag] encoder ingest geometry differs from the frame: sent {} bytes for a "
                "{}x{} frame, which implies {} for the frame's own NV12 size. A configuration whose "
                "encoder geometry matches the frame's reads 0 here; one that resamples reads every "
                "frame. Both operands are derived, so this is NOT proof the buffer is the wrong "
                "size - it reports that config and frame disagree",
                producedBytes,
                frameWidth,
                frameHeight,
                expectedNv12BytesForGeometry(frameWidth, frameHeight));
        }
    }

    // One writer-thread write: the bytes the pipe accepted and how long the
    // write loop took. `bytesWritten` is what WriteFile reported, not the
    // buffer's size, so this is the pipe's own figure rather than an inference.
    void recordWriter(int64_t bytesWritten, int64_t usTaken) {
        if (!enabled()) {
            return;
        }
        writerBytesTotal_.fetch_add(bytesWritten, std::memory_order_relaxed);
        writerUsTotal_.fetch_add(usTaken, std::memory_order_relaxed);
        writerFramesTotal_.fetch_add(1, std::memory_order_relaxed);
    }

    // The pipe's measured throughput over the window. Zero means no write was
    // recorded in it, which is "not measured", not "zero bandwidth".
    double writerBytesPerSecond() const {
        const int64_t us = writerUsTotal_.load(std::memory_order_relaxed);
        if (us <= 0) {
            return 0.0;
        }
        return static_cast<double>(writerBytesTotal_.load(std::memory_order_relaxed)) * 1.0e6 /
               static_cast<double>(us);
    }

    // Mismatches recorded in the window.
    //
    // WHICH BRANCHES THIS ACTUALLY MEASURES, because a zero means different
    // things on different ones and this board has already paid six times for a
    // check that was correct in form and empty in substance:
    //
    //   * MEASURED, can fire: the Media Foundation passthrough branch, which
    //     records the frame buffer's own `input.data.size()`
    //     (video_encoder.cpp, prepareInputBuffer), and the BGRA conversion arm,
    //     where the produced buffer is sized from the encoder's configured
    //     geometry against a source that may differ.
    //   * DERIVED BY CONSTRUCTION, cannot fire: the FFmpeg NV12 passthrough,
    //     which is the PRIMARY path for every non-H.264 codec (AV1/HEVC/VP9;
    //     VideoEncoder::Impl::initialize routes them there) and a fallback only
    //     for H.264. Both operands descend from one geometry - the buffer is
    //     sized from config_.width/height and the geometry guard inside
    //     prepareExternalInputFrame has already refused any frame whose own
    //     dimensions differ from exactly that - so the comparison is
    //     self-satisfied.
    //
    // Therefore a ZERO on an FFmpeg NV12 passthrough run (the AV1/HEVC/VP9
    // codecs, which route there as their primary path) is truthful but carries
    // almost no information, and must NOT be cited as independent confirmation of
    // the NV12 byte count. The check with teeth on that branch is
    // nv12PassthroughGeometryMatches(), whose removal is a heap over-read rather
    // than a wrong picture: the copy there is sized from the configured geometry
    // while the ingest predicate only guarantees the frame's size. A NON-zero
    // count still means something on every branch - it is the zero that is weak.
    //
    // `ingestFrames=` is unaffected by any of this and remains the field that
    // proves the passthrough was reached at all.
    unsigned ingestSizeMismatchCount() const {
        return ingestSizeMismatches_.load(std::memory_order_relaxed);
    }

    // The report interval, 5s in the shipped build. Exposed so a gate can
    // reach the wall-clock boundary without sleeping for it; the production
    // path never sets it.
    void setReportIntervalUs(int64_t intervalUs) { reportIntervalUs_ = intervalUs; }

    // One line per 5s wall-clock window, then the window restarts. The gate is
    // wall clock ALONE: a window that recorded nothing still reports, because a
    // stalled loop is the failure this line exists to show and silence is
    // indistinguishable from a healthy run. Deliberately NOT capped by a fixed
    // line count: a uniformly slow run and a stalled run must both keep
    // producing lines.
    std::string report() const {
        if (!enabled()) {
            return "";
        }
        const int64_t nowUs = detail::steadyNowUs();
        if (reportIntervalUs_ > 0 && nowUs - lastReportUs_ < reportIntervalUs_) {
            return "";
        }
        const std::string line = render(nowUs);
        lastReportUs_ = nowUs;
        resetWindow();
        return line;
    }

    unsigned frameCount() const { return frameCount_; }
    // Measured frames in the window that arrived without a total, for which the
    // residual check could not run. A gate asserts this stays 0 for records the
    // loop makes.
    unsigned unmeasuredFrameCount() const { return unmeasuredFrames_; }
    // Slots in the window where the loop ran with no active video track, so
    // nothing could be encoded.
    unsigned idleSlotCount() const { return idleSlots_; }
    // Slots in the window where a video track was active but no frame was
    // available to encode.
    unsigned noFrameSlotCount() const { return noFrameSlots_; }
    int64_t totalFuseUs() const { return totalFuseUs_; }
    int64_t maxEncodeUs() const { return maxEncodeUs_; }
    // The window's per-phase MINIMA. kPhaseMinimumEmpty means no frame recorded a
    // value in the window (an idle slot contributes none), which is distinct from
    // a minimum of 0 - a phase can genuinely round to zero microseconds.
    int64_t minWaitUs() const { return waitMinUs_.load(std::memory_order_relaxed); }
    int64_t minGraceUs() const { return graceMinUs_.load(std::memory_order_relaxed); }
    int64_t minFuseUs() const { return fuseMinUs_.load(std::memory_order_relaxed); }
    int64_t minEncodeUs() const { return encodeMinUs_.load(std::memory_order_relaxed); }
    int64_t minSendUs() const { return sendMinUs_.load(std::memory_order_relaxed); }
    int64_t minFrameAgeUs() const { return frameAgeMinUs_.load(std::memory_order_relaxed); }
    int64_t minCaptureToEncodeLagUs() const {
        return captureToEncodeLagMinUs_.load(std::memory_order_relaxed);
    }
    // The GPU pack phase, over the WINDOW. `gpuPackSampleCount()` is how many
    // frames in the window contributed a resolved sample and
    // `gpuUnresolvedSampleCount()` how many were owed one and did not get it, so a
    // reader can tell a small average from an average over almost nothing.
    int64_t minGpuPackUs() const { return gpuPackMinUs_.load(std::memory_order_relaxed); }
    unsigned gpuPackSampleCount() const { return gpuSamples_; }
    unsigned gpuUnresolvedSampleCount() const { return gpuUnresolvedSamples_; }
    unsigned violations() const { return violations_; }
    // The `totalUs` of the last frame accepted for measurement, which is the
    // interval the residual check judged it by. Zero means the caller never
    // supplied one, so the check had nothing to compare the phase sum against.
    int64_t lastObservedTotalUs() const { return lastObservedTotalUs_; }
  private:
    std::string render(int64_t nowUs) const {
        const auto avg = [this](int64_t total) {
            return frameCount_ == 0 ? int64_t{0}
                                    : total / static_cast<int64_t>(frameCount_);
        };
        const int64_t windowMs = (nowUs - lastReportUs_) / 1000;
        const int overrunPct =
            frameCount_ == 0
                ? 0
                : static_cast<int>(static_cast<double>(overrunFrames_) * 100.0 /
                                   static_cast<double>(frameCount_));
        std::string line;
        line.reserve(512);
        line += "[PipelineDiag] windowMs=" + std::to_string(windowMs);
        line += " base=" + std::to_string(lastSettings_.baseWidth) + "x" +
                std::to_string(lastSettings_.baseHeight);
        line += " fps=" + std::to_string(lastSettings_.frameRate);
        line += " bitrateKbps=" + std::to_string(lastSettings_.bitrateKbps);
        line += " codec=" + lastSettings_.codec;
        // frames= counts encoded frames only. idleSlots= counts loop slots with
        // no active video track and noFrameSlots= counts slots with an active
        // track but no frame to encode; empty= is set when the window recorded
        // no slot at all, which is a loop that stopped running. The four
        // together are what make a low frames= readable as frame loss, as an
        // idle loop, or as a stalled one.
        line += " frames=" + std::to_string(frameCount_);
        line += " idleSlots=" + std::to_string(idleSlots_);
        line += " noFrameSlots=" + std::to_string(noFrameSlots_);
        line += " empty=" + std::string(slotCount_ == 0 ? "true" : "false");
        line += " replayed=" + std::to_string(replayedFrames_);
        line += " overrunFrames=" + std::to_string(overrunFrames_);
        line += " overrunPct=" + std::to_string(overrunPct);
        line += " violations=" + std::to_string(violations_);
        // Frames whose residual check could not run because the caller supplied
        // no total. It must be 0; anything else means violations= is not a
        // verdict the instrument was in a position to give.
        line += " unmeasured=" + std::to_string(unmeasuredFrames_);
        // The GPU pack phase's coverage, beside `unmeasured=` because it is the
        // same kind of statement: how many frames of this window the instrument
        // was in a position to judge. gpuSamples= counts frames that produced a
        // resolved GPU interval and gpuUnresolved= counts frames that were owed one
        // and did not get it (the query had not reported, or the interval was
        // disjoint). A run with gpuSamples=0 and gpuUnresolved=0 had no GPU pack at
        // all; gpuSamples=0 with gpuUnresolved>0 is a device whose timestamps do
        // not report, which the packer states once at startup with the HRESULT and
        // the frequency.
        line += " gpuSamples=" + std::to_string(gpuSamples_);
        line += " gpuUnresolved=" + std::to_string(gpuUnresolvedSamples_);
        // Encoder-ingest fields. They sit with the verdicts rather than after
        // the geometry triple, so the new counters are not orphaned at the end
        // of a line that already wraps. ingestBytes= is the MEASURED buffer the
        // encoder was handed, for direct comparison with the geometry's
        // prediction in bytesOut= at the end of the line; ingestFrames= is how
        // many frames produced one. writerBytesPerSec=0 means no write was
        // recorded in this window, which is "not measured", not a stalled pipe.
        line += " ingestBytes=" + std::to_string(lastIngestBytes_.load(std::memory_order_relaxed));
        line += " ingestFrames=" + std::to_string(ingestFrames_.load(std::memory_order_relaxed));
        line += " ingestSizeMismatches=" +
                std::to_string(ingestSizeMismatches_.load(std::memory_order_relaxed));
        line += " backpressureFrames=" +
                std::to_string(ingestBackpressureFrames_.load(std::memory_order_relaxed));
        line += " backpressureBytes=" +
                std::to_string(ingestBackpressureBytes_.load(std::memory_order_relaxed));
        line += " stalled=" + std::to_string(ingestStalled_.load(std::memory_order_relaxed));
        // Held FFmpeg packets the external path's cap discarded. Zero is the
        // intended reading and means the cap was never reached; anything else
        // means the drain is not keeping up and frames were lost there.
        line += " heldPacketDrops=" +
                std::to_string(externalHeldPacketDrops_.load(std::memory_order_relaxed));
        line += " queueHighWaterFrames=" +
                std::to_string(queueDepthHighWaterFrames_.load(std::memory_order_relaxed));
        line += " queueHighWaterBytes=" +
                std::to_string(queueDepthHighWaterBytes_.load(std::memory_order_relaxed));
        line += " writerFrames=" +
                std::to_string(writerFramesTotal_.load(std::memory_order_relaxed));
        line += " writerBytes=" + std::to_string(writerBytesTotal_.load(std::memory_order_relaxed));
        line += " writerUs=" + std::to_string(writerUsTotal_.load(std::memory_order_relaxed));
        line += " writerBytesPerSec=" +
                std::to_string(static_cast<int64_t>(writerBytesPerSecond()));
        line += " deliveredToPeers=" + std::to_string(framesDeliveredToPeers_);
        line += " avgUs[wait=" + std::to_string(avg(totalWaitUs_));
        line += " grace=" + std::to_string(avg(totalGraceUs_));
        line += " fuse=" + std::to_string(avg(totalFuseUs_));
        line += " encode=" + std::to_string(avg(totalEncodeUs_));
        line += " send=" + std::to_string(avg(totalSendUs_));
        line += " frameAge=" + std::to_string(avg(totalFrameAgeUs_));
        line += " captureLag=" + std::to_string(avg(totalCaptureToEncodeLagUs_));
        // The GPU dispatch, averaged over the frames in this window that HAD a
        // resolved sample, not over every frame: see record(). gpuSamples= below
        // is the divisor.
        line += " gpuPack=" +
                std::to_string(gpuSamples_ == 0 ? int64_t{0}
                                                : totalGpuPackUs_ /
                                                      static_cast<int64_t>(gpuSamples_)) +
                "]";
        line += " maxUs[wait=" + std::to_string(maxWaitUs_);
        line += " grace=" + std::to_string(maxGraceUs_);
        line += " fuse=" + std::to_string(maxFuseUs_);
        line += " encode=" + std::to_string(maxEncodeUs_);
        line += " send=" + std::to_string(maxSendUs_);
        line += " frameAge=" + std::to_string(maxFrameAgeUs_);
        line += " captureLag=" + std::to_string(maxCaptureToEncodeLagUs_);
        // The maximum over frames that HAD a resolved sample. On a window with no
        // samples this is 0, which is why gpuSamples= is printed with it.
        line += " gpuPack=" + std::to_string(maxGpuPackUs_) + "]";
        // The window's per-phase MINIMA, which is what a cost is read from on this
        // workload: the phases are a distribution, the maximum is what a budget is
        // measured against, and the minimum is the reproducible end (R81: minimums
        // reproduce to ~5% while means move ~2000 us). An empty window renders 0,
        // which is this line's existing convention for an unmeasured field
        // (`writerBytesPerSec=0`, `dispatchUs=0`), NOT a measured zero: use the
        // accessors, which return kPhaseMinimumEmpty, if the distinction matters.
        //
        // There is deliberately no percentile here. A p50 needs a histogram, and
        // the minimum carries the signal a percentile would be reached for.
        line += " minUs[wait=" + std::to_string(renderMinimum(waitMinUs_));
        line += " grace=" + std::to_string(renderMinimum(graceMinUs_));
        line += " fuse=" + std::to_string(renderMinimum(fuseMinUs_));
        line += " encode=" + std::to_string(renderMinimum(encodeMinUs_));
        line += " send=" + std::to_string(renderMinimum(sendMinUs_));
        line += " frameAge=" + std::to_string(renderMinimum(frameAgeMinUs_));
        line += " captureLag=" + std::to_string(renderMinimum(captureToEncodeLagMinUs_));
        // Empty (no resolved sample in the window) renders 0 like every other
        // minimum; minGpuPackUs() returns kPhaseMinimumEmpty for that case, and
        // gpuSamples= is the count that disambiguates it on the line.
        line += " gpuPack=" + std::to_string(renderMinimum(gpuPackMinUs_)) + "]";
        line += " bytesOut=" + std::to_string(lastSettings_.bytesOut);
        // The packed size the base dimensions imply. It equals bytesOut when
        // packing is on and is 2x it when packing is off, which is what tells a
        // reader which geometry the run was in without guessing.
        line += " expectedBytesOut=" +
                std::to_string(expectedNv12Bytes(lastSettings_.baseWidth,
                                                 lastSettings_.baseHeight));
        line += " wire=" + std::to_string(lastSettings_.wireWidth) + "x" +
                std::to_string(lastSettings_.wireHeight);
        return line;
    }

    // std::atomic::fetch_max is C++26; this is the C++20 spelling of the only
    // operation the high-waters need, and it never lowers the slot.
    static void raiseHighWater(std::atomic<std::size_t> &slot, std::size_t value) {
        std::size_t current = slot.load(std::memory_order_relaxed);
        while (current < value &&
               !slot.compare_exchange_weak(
                   current, value, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    }

    // The minimum counterpart of raiseHighWater, over a signed phase counter.
    // INT64_MAX rather than 0 is the empty state on purpose: a stored 0 is a real
    // reading here (a phase can round to zero), so 0 would make "not measured" and
    // "measured as zero" the same number - the confusion this file's
    // `unmeasured=` and GPU-dispatch comments already exist to avoid.
    // resetWindow() restores INT64_MAX, so each window renders its OWN minimum
    // rather than the smallest value ever seen in the run.
    static void recordPhaseMinimum(std::atomic<int64_t> &slot, int64_t value) {
        int64_t current = slot.load(std::memory_order_relaxed);
        while (current > value &&
               !slot.compare_exchange_weak(
                   current, value, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    }

    // An empty minimum renders as 0, the line's convention for "no value"; any
    // real measurement passes through. Negative phase times do not exist, so 0 is
    // unambiguous in the rendered text for a reader who also has `frames=`.
    static int64_t renderMinimum(const std::atomic<int64_t> &slot) {
        const int64_t value = slot.load(std::memory_order_relaxed);
        return value == kPhaseMinimumEmpty ? 0 : value;
    }

    // Window accumulators. report() renders them, then restarts the window.
    void resetWindow() const {
        frameCount_ = 0;
        idleSlots_ = 0;
        noFrameSlots_ = 0;
        slotCount_ = 0;
        unmeasuredFrames_ = 0;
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
        // The phase minimums restart EMPTY, which is INT64_MAX, not 0 - see
        // recordPhaseMinimum. A 0 here would render as a measured zero-microsecond
        // phase in a window whose first record has not happened yet.
        waitMinUs_ = kPhaseMinimumEmpty;
        graceMinUs_ = kPhaseMinimumEmpty;
        fuseMinUs_ = kPhaseMinimumEmpty;
        encodeMinUs_ = kPhaseMinimumEmpty;
        sendMinUs_ = kPhaseMinimumEmpty;
        frameAgeMinUs_ = kPhaseMinimumEmpty;
        captureToEncodeLagMinUs_ = kPhaseMinimumEmpty;
        gpuPackMinUs_ = kPhaseMinimumEmpty;
        totalGpuPackUs_ = 0;
        maxGpuPackUs_ = 0;
        gpuSamples_ = 0;
        gpuUnresolvedSamples_ = 0;
        // exchange() rather than store() throughout: a producer on another
        // thread may be mid-record, and a store would drop an increment that
        // happened between the render and the reset.
        lastIngestBytes_.exchange(0, std::memory_order_relaxed);
        ingestFrames_.exchange(0, std::memory_order_relaxed);
        ingestSizeMismatches_.exchange(0, std::memory_order_relaxed);
        ingestBackpressureFrames_.exchange(0, std::memory_order_relaxed);
        ingestBackpressureBytes_.exchange(0, std::memory_order_relaxed);
        ingestStalled_.exchange(0, std::memory_order_relaxed);
        externalHeldPacketDrops_.exchange(0, std::memory_order_relaxed);
        queueDepthHighWaterFrames_.exchange(0, std::memory_order_relaxed);
        queueDepthHighWaterBytes_.exchange(0, std::memory_order_relaxed);
        writerBytesTotal_.exchange(0, std::memory_order_relaxed);
        writerUsTotal_.exchange(0, std::memory_order_relaxed);
        writerFramesTotal_.exchange(0, std::memory_order_relaxed);
    }

    mutable unsigned frameCount_ = 0;
    // Loop slots in the window where no video track was active.
    mutable unsigned idleSlots_ = 0;
    // Loop slots in the window where a track was active but no frame existed.
    mutable unsigned noFrameSlots_ = 0;
    // Every recorded slot, encoded or idle. Zero means the loop produced
    // nothing at all in the window, which is the stall case.
    mutable unsigned slotCount_ = 0;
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
    // Phase minimums for the window, in microseconds. ATOMIC because the producer
    // is not guaranteed to be the render thread (the writer thread records, and a
    // configuration call can prime), which is the same reason the ingest counters
    // below are atomic. The empty sentinel is kPhaseMinimumEmpty (INT64_MAX), and
    // render() treats it as "no frame recorded a value in this window" rather than
    // printing it as a measurement.
    mutable std::atomic<int64_t> waitMinUs_{kPhaseMinimumEmpty};
    mutable std::atomic<int64_t> graceMinUs_{kPhaseMinimumEmpty};
    mutable std::atomic<int64_t> fuseMinUs_{kPhaseMinimumEmpty};
    mutable std::atomic<int64_t> encodeMinUs_{kPhaseMinimumEmpty};
    mutable std::atomic<int64_t> sendMinUs_{kPhaseMinimumEmpty};
    mutable std::atomic<int64_t> frameAgeMinUs_{kPhaseMinimumEmpty};
    mutable std::atomic<int64_t> captureToEncodeLagMinUs_{kPhaseMinimumEmpty};
    // The GPU pack phase for the window. `gpuSamples_` is the divisor of the
    // average and of the maximum, and is not the same as the frame count: a frame
    // whose sample was not obtained contributes to `gpuUnresolvedSamples_`
    // instead. Plain counters, like the other loop-thread phase accumulators.
    mutable std::atomic<int64_t> gpuPackMinUs_{kPhaseMinimumEmpty};
    mutable int64_t totalGpuPackUs_ = 0;
    mutable int64_t maxGpuPackUs_ = 0;
    mutable unsigned gpuSamples_ = 0;
    mutable unsigned gpuUnresolvedSamples_ = 0;
    // Follows the configured frame rate, which can change mid-run.
    int64_t frameIntervalUs_ = 0;
    // The last measured frame's own interval, for lastObservedTotalUs().
    mutable int64_t lastObservedTotalUs_ = 0;
    // Measured frames recorded without a totalUs, so no residual verdict was
    // possible for them. Non-zero means the caller stopped supplying it.
    mutable unsigned unmeasuredFrames_ = 0;
    int64_t reportIntervalUs_ = 5000000LL;
    mutable int64_t lastReportUs_ = detail::steadyNowUs();
    // The last slot's settings, so a window that recorded nothing still renders
    // the settings it was taken at rather than zeros.
    FramePhases lastSettings_{};

    // Encoder-ingest counters. Producers and reset() are not guaranteed to be on
    // one thread (the writer thread records, priming can record from a
    // configuration call), so all of them are atomic and reset by exchange.
    mutable std::atomic<std::size_t> lastIngestBytes_{0};
    mutable std::atomic<unsigned> ingestFrames_{0};
    mutable std::atomic<unsigned> ingestSizeMismatches_{0};
    mutable std::atomic<unsigned> ingestBackpressureFrames_{0};
    mutable std::atomic<unsigned> ingestBackpressureBytes_{0};
    mutable std::atomic<unsigned> ingestStalled_{0};
    mutable std::atomic<unsigned> externalHeldPacketDrops_{0};
    mutable std::atomic<std::size_t> queueDepthHighWaterFrames_{0};
    mutable std::atomic<std::size_t> queueDepthHighWaterBytes_{0};
    mutable std::atomic<int64_t> writerBytesTotal_{0};
    mutable std::atomic<int64_t> writerUsTotal_{0};
    mutable std::atomic<int64_t> writerFramesTotal_{0};
};

}  // namespace versus::diag

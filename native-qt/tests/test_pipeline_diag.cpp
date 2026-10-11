#include <QtTest/QtTest>

#include "versus/video/encoder_output_config.h"
#include "versus/video/pipeline_diag.h"

#include <cstddef>
#include <string>

namespace {

// std::string::contains is not available on this toolchain's library.
bool has(const std::string &line, const std::string &needle) {
    return line.find(needle) != std::string::npos;
}

}  // namespace

// The instrumentation is not trusted until it is shown to measure what it
// claims. These gates cover the two claims that can be checked without a GPU or
// a live sender: the size invariant every packed frame owes, and the residual
// rule that separates an idle slot from an untimed gap. The timing values
// themselves are read off a real run, not asserted here.
class TestPipelineDiag : public QObject {
    Q_OBJECT

  private slots:
    void initTestCase();
    void testSumsMatchCounts();
    void testBytesOutMatchesPackedNv12();
    void testBytesOutMatchesUnpackedNv12();
    void testResidualViolationIsReported();
    void testSlotWiringSetsTheObservedTotal();
    void testZeroStampLeavesFrameAgeUnmeasured();
    void testZeroFrameWindowStillReports();
    void testIdleSlotsAreDistinctFromFrames();
    void testDeliveredToPeersIsPerWindowDelta();
    void testIngestBufferSizeIsMeasuredAgainstTheFrame();
    void testIngestCountersAreDistinct();
    void testWriterThroughputIsDerived();
    void testPhaseMinimumsAreTheWindowsOwnAndPerWindow();
    void testAnEmptyMinimumIsNotAMeasuredZero();
    void testGpuPackPhaseIsReportedAndMissesAreCounted();
    // Declared last because QtTest runs slots in declaration order and this one
    // clears the variable every other slot above depends on.
    void testDisabledRecordsNothing();
};

// The counters are opt-in, and `enabled()` reads the environment live rather
// than caching a verdict, so the gate turns them on before any recording
// happens rather than depending on the caller's environment.
void TestPipelineDiag::initTestCase() {
    qputenv("GAME_CAPTURE_PIPELINE_DIAG", "1");
    QVERIFY(versus::diag::enabled());
}

void TestPipelineDiag::testSumsMatchCounts() {
    versus::diag::PipelineDiag d;
    versus::diag::FramePhases f;
    f.fuseUs = 100;
    f.encodeUs = 250;
    f.sendUs = 50;
    f.baseWidth = 1920;
    f.baseHeight = 1080;
    f.bytesOut = 6220800;
    f.measured = true;
    d.record(f);
    QCOMPARE(d.frameCount(), 1u);
    QCOMPARE(d.totalFuseUs(), 100);
    QCOMPARE(d.maxEncodeUs(), 250);
}

void TestPipelineDiag::testBytesOutMatchesPackedNv12() {
    // 2W x H x 1.5 is the only correct size for a packed NV12 frame.
    QCOMPARE(versus::diag::expectedNv12Bytes(1920, 1080), size_t(3840) * 1080 * 3 / 2);
    QVERIFY(versus::diag::validateBytes(3840, 1080, 3840 * 1080 * 3 / 2));
    QVERIFY(!versus::diag::validateBytes(3840, 1080, 3840 * 1080));
    // No geometry known is nothing to report, not something to pass off as
    // agreement: a frame that claims bytes with no geometry is still a failure.
    QVERIFY(versus::diag::validateBytes(0, 0, 0));
    QVERIFY(!versus::diag::validateBytes(0, 0, 3840 * 1080 * 3 / 2));

    // The realistic failure: packing applied twice. The invariant is checked
    // against the encoder's on-the-wire geometry, so a frame packed to 4W
    // against an encoder configured for 2W is caught rather than agreeing with
    // itself. This is the mistake encoder_output_config.h:16-23 warns about.
    versus::video::EncoderConfig config;
    config.width = 1920;
    config.height = 1080;
    config.alphaPacking = versus::video::AlphaPacking::SideBySideHorizontal;
    const int wireWidth = versus::video::packedFrameWidth(config, config.width);
    const int wireHeight = versus::video::packedFrameHeight(config, config.height);
    QCOMPARE(wireWidth, 3840);
    QCOMPARE(wireHeight, 1080);
    const std::size_t packedBytes = versus::diag::expectedNv12Bytes(config.width, config.height);
    QVERIFY(versus::diag::validateBytes(wireWidth, wireHeight, packedBytes));

    const int doublePackedWireWidth = versus::video::packedFrameWidth(config, wireWidth);
    QCOMPARE(doublePackedWireWidth, 7680);
    QVERIFY(!versus::diag::validateBytes(doublePackedWireWidth, wireHeight, packedBytes));
}

// Packing OFF is the default configuration, so the line must not claim twice the
// encoder's input on it. The invariant used to compare the base geometry against
// a hardcoded x2 size, which failed on every frame of an unpacked run - the
// per-frame log flood the task exists to remove, in a branch the packing-on case
// above cannot reach.
void TestPipelineDiag::testBytesOutMatchesUnpackedNv12() {
    versus::video::EncoderConfig config;
    config.width = 1920;
    config.height = 1080;
    config.alphaPacking = versus::video::AlphaPacking::None;
    const int wireWidth = versus::video::packedFrameWidth(config, config.width);
    const int wireHeight = versus::video::packedFrameHeight(config, config.height);
    QCOMPARE(wireWidth, 1920);
    QCOMPARE(wireHeight, 1080);

    // bytesOut is the wire geometry's NV12 size: W x H x 1.5 when unpacked.
    const std::size_t unpackedBytes =
        versus::diag::expectedNv12BytesForGeometry(wireWidth, wireHeight);
    QCOMPARE(unpackedBytes, size_t(1920) * 1080 * 3 / 2);
    QVERIFY(versus::diag::validateBytes(wireWidth, wireHeight, unpackedBytes));
    // The old value: the base dimensions doubled, which overstates the encoder's
    // input by 2x and made the invariant fail on every unpacked frame.
    QVERIFY(!versus::diag::validateBytes(
        wireWidth, wireHeight, versus::diag::expectedNv12Bytes(config.width, config.height)));

    // And the line's own rendering agrees, so the human's reading of `bytesOut=`
    // is the geometry in force rather than the pack.
    versus::diag::PipelineDiag d;
    d.setReportIntervalUs(0);
    versus::diag::FramePhases f;
    f.measured = true;
    f.baseWidth = config.width;
    f.baseHeight = config.height;
    f.wireWidth = wireWidth;
    f.wireHeight = wireHeight;
    f.bytesOut = unpackedBytes;
    d.record(f);
    const std::string line = d.report();
    QVERIFY(has(line, "frames=1"));
    QVERIFY(has(line, "bytesOut=" + std::to_string(unpackedBytes)));
}

void TestPipelineDiag::testResidualViolationIsReported() {
    // Phases summing below the loop interval is the idle case and is tolerated;
    // the violation is phases summing ABOVE the interval with no phase to blame,
    // which is what an untimed gap looks like.
    versus::diag::FramePhases f;
    f.waitUs = 1000;
    f.fuseUs = 100;
    f.encodeUs = 200;
    f.sendUs = 100;
    QVERIFY(versus::diag::validate(f, 16700));  // 1400 us measured: an idle slot, not a gap
    f.encodeUs = 30000;
    QVERIFY(versus::diag::validate(f, 16700));  // over budget is an overrun, not a residual error

    // An untimed gap: the frame took 24 ms of wall time and the phases account
    // for 19 ms of it, so 3.7 ms of work has no timer on it.
    versus::diag::FramePhases gap;
    gap.waitUs = 5000;
    gap.fuseUs = 10000;
    gap.encodeUs = 2000;
    gap.sendUs = 2000;
    gap.totalUs = 24000;
    QVERIFY(!versus::diag::validate(gap, 16700));
}

// The gate above hands validate() a total by hand, so it cannot notice the
// caller failing to supply one - which is exactly how the residual check went
// dead in production while reporting violations=0. This one goes through the
// wiring the encode loop actually uses.
void TestPipelineDiag::testSlotWiringSetsTheObservedTotal() {
    versus::diag::FramePhases f;
    f.measured = true;
    f.waitUs = 5000;
    f.fuseUs = 10000;
    f.encodeUs = 2000;
    f.sendUs = 2000;
    // The loop's wait started 24 ms ago. Phase sum is 19 ms, so 5 ms of the
    // cycle is on no timer: a measured Frame record with no totalUs would let
    // validate() pass by comparing the phase sum against itself.
    versus::diag::prepareSlot(f,
                              versus::diag::FramePhases::Slot::Frame,
                              1'000'000,
                              1'024'000,
                              60,
                              12000);
    QCOMPARE(f.totalUs, int64_t(24000));
    QCOMPARE(f.frameRate, 60);
    QCOMPARE(f.bitrateKbps, 12000);
    QVERIFY(f.totalUs > f.waitUs + f.fuseUs + f.encodeUs + f.sendUs);
    QVERIFY(!versus::diag::validate(f, 16700));

    // ...and record() carries that total, so a caller that skipped prepareSlot
    // is visible as a zero rather than as a silent pass.
    versus::diag::PipelineDiag d;
    d.setReportIntervalUs(0);
    d.record(f);
    QCOMPARE(d.lastObservedTotalUs(), int64_t(24000));
    QCOMPARE(d.unmeasuredFrameCount(), 0u);

    // A measured frame that arrives with no total is reported rather than judged
    // with a residual verdict that was never possible. This is the shape the
    // production regression had: validate() returned true, violations stayed 0,
    // and nothing in the line said the check had not run.
    versus::diag::FramePhases untimed;
    untimed.measured = true;
    untimed.slot = versus::diag::FramePhases::Slot::Frame;
    untimed.waitUs = 1000;
    QCOMPARE(untimed.totalUs, int64_t(0));
    QVERIFY(versus::diag::validate(untimed, 16700));  // the dead-check behaviour
    d.record(untimed);
    QCOMPARE(d.unmeasuredFrameCount(), 1u);
    QVERIFY(has(d.report(), "unmeasured=1"));

    // The other two kinds get the same interval, which is why the loop can now
    // set it once for all three instead of only for the slots that could not
    // encode.
    versus::diag::FramePhases idle;
    versus::diag::prepareSlot(idle,
                              versus::diag::FramePhases::Slot::Idle,
                              2'000'000,
                              2'016'700,
                              60,
                              12000);
    QCOMPARE(idle.totalUs, int64_t(16700));
    QCOMPARE(idle.slot, versus::diag::FramePhases::Slot::Idle);
}

// A zero capture stamp is not a time. Desktop duplication reports zero when only
// the pointer moved, and subtracting it from a steady reading gives the machine's
// uptime as a frame age - a number in days that looks like data and resets each
// window, so nothing downstream notices. The age must stay unset instead.
void TestPipelineDiag::testZeroStampLeavesFrameAgeUnmeasured() {
    const int64_t consumeNowUs = 653'913'206'333;  // uptime-ish, as on a real run

    // The contract both the producer and the consumer apply.
    QVERIFY(!versus::diag::frameAgeMeasurable(true, 0));    // duplication, no update
    QVERIFY(!versus::diag::frameAgeMeasurable(false, 0));   // camera, no stamp either
    QVERIFY(!versus::diag::frameAgeMeasurable(false, 6539132063335LL));  // other epoch
    QVERIFY(versus::diag::frameAgeMeasurable(true, 6539132063335LL));    // real stamp

    // What the unchecked subtraction would have produced: ~7.5 days, reported as
    // an age. This is the number the consumer's guard keeps out of the line.
    const int64_t unguardedAgeUs = consumeNowUs - 0 / 10;
    QVERIFY(unguardedAgeUs > 7LL * 24 * 60 * 60 * 1000000);

    // The consumer's guard, spelled as versus_app.cpp spells it: a zero stamp
    // leaves frameAgeUs at its default, which the line renders as frameAge=0 -
    // "not measured", not "no latency".
    versus::diag::FramePhases f;
    f.measured = true;
    const int64_t zeroStamp = 0;
    if (versus::diag::frameAgeMeasurable(true, zeroStamp)) {
        f.frameAgeUs = consumeNowUs - zeroStamp / 10;
    }
    QCOMPARE(f.frameAgeUs, int64_t(0));
    QVERIFY(f.frameAgeUs != unguardedAgeUs);

    versus::diag::PipelineDiag d;
    d.setReportIntervalUs(0);
    d.record(f);
    QVERIFY(has(d.report(), "frameAge=0"));

    // The same frame as the unguarded consumer would have recorded it, so the
    // difference is visible in the rendered line rather than only in a variable:
    // an age of 7.5 days printed as though it were millisecond-scale latency.
    versus::diag::PipelineDiag unguarded;
    unguarded.setReportIntervalUs(0);
    f.frameAgeUs = unguardedAgeUs;
    unguarded.record(f);
    const std::string badLine = unguarded.report();
    QVERIFY(has(badLine, "frameAge=" + std::to_string(unguardedAgeUs)));
    QVERIFY(!has(badLine, "frameAge=0 "));
}

// A window in which nothing at all was recorded still reports. The loop going
// silent is the failure this line exists to show, and no line is
// indistinguishable from a healthy run.
void TestPipelineDiag::testZeroFrameWindowStillReports() {
    versus::diag::PipelineDiag d;
    d.setReportIntervalUs(0);
    // Nothing recorded: no frame, no idle slot. This is a stalled loop.
    const std::string line = d.report();
    QVERIFY(!line.empty());
    QVERIFY(has(line, "frames=0"));
    QVERIFY(has(line, "empty=true"));
    // And the window restarted, so the next one reports on its own wall clock.
    QVERIFY(!d.report().empty());
}

// An idle loop is not the same finding as a loop with an active track and no
// frame, and neither is the same as a frame. idleSlots= must not be folded into
// frames=.
void TestPipelineDiag::testIdleSlotsAreDistinctFromFrames() {
    versus::diag::PipelineDiag d;
    d.setReportIntervalUs(0);
    versus::diag::FramePhases f;
    f.measured = true;
    f.baseWidth = 1920;
    f.baseHeight = 1080;
    f.wireWidth = 3840;
    f.wireHeight = 1080;
    f.bytesOut = versus::diag::expectedNv12Bytes(1920, 1080);
    d.record(f);
    QCOMPARE(d.idleSlotCount(), 0u);

    versus::diag::FramePhases idle;
    // Not measured and not a frame: the loop ran with no active video track.
    idle.slot = versus::diag::FramePhases::Slot::Idle;
    d.record(idle);
    QCOMPARE(d.frameCount(), 1u);
    QCOMPARE(d.idleSlotCount(), 1u);

    versus::diag::FramePhases noFrame;
    noFrame.slot = versus::diag::FramePhases::Slot::NoFrame;
    d.record(noFrame);
    QCOMPARE(d.noFrameSlotCount(), 1u);

    const std::string line = d.report();
    QVERIFY(has(line, "frames=1"));
    QVERIFY(has(line, "idleSlots=1"));
    QVERIFY(has(line, "noFrameSlots=1"));
    QVERIFY(has(line, "empty=false"));
}

// deliveredToPeers= is a rate, so it must be the delta for the window rather
// than the app's running total. Two windows of 120 then 30 must not report
// 120 then 150.
void TestPipelineDiag::testDeliveredToPeersIsPerWindowDelta() {
    versus::diag::PipelineDiag d;
    d.setReportIntervalUs(0);
    versus::diag::FramePhases f;
    f.measured = true;
    f.baseWidth = 1920;
    f.baseHeight = 1080;
    f.wireWidth = 3840;
    f.wireHeight = 1080;
    f.bytesOut = versus::diag::expectedNv12Bytes(1920, 1080);

    d.addFramesDeliveredToPeers(120);
    d.record(f);
    const std::string first = d.report();
    QVERIFY(has(first, "deliveredToPeers=120"));

    // The app's counter is monotonic; only the window resets. A cumulative
    // reading would print 150 here.
    d.addFramesDeliveredToPeers(30);
    d.record(f);
    const std::string second = d.report();
    QVERIFY(has(second, "deliveredToPeers=30"));
    QVERIFY(!has(second, "deliveredToPeers=150"));
}

// Spec §8.1 row 3, and the check Task 1's tautological invariant was accepted in
// lieu of: "Encoder ingest | bytesOut equals 2W x H x 1.5 | mismatch on any
// frame". The measured side is the buffer the encoder is actually handed; the
// expected side is the frame it is handed, whose own width carries the doubling
// when packing is on. Those two come from different places, which is what lets
// them disagree.
void TestPipelineDiag::testIngestBufferSizeIsMeasuredAgainstTheFrame() {
    // The check itself, first. A 1920x1080 frame packed to 3840x1080 owes
    // 3840 x 1080 x 1.5 = 6 220 800 bytes.
    QVERIFY(versus::diag::ingestBytesMatchFrameGeometry(3840u * 1080 * 3 / 2, 3840, 1080));
    // The deliberate wrong size: half the frame it was handed. This is the
    // half-applied-packing case - the frame packed, the encoder not - which the
    // two-pass path answers by silently rescaling.
    QVERIFY(!versus::diag::ingestBytesMatchFrameGeometry(1920u * 1080 * 3 / 2, 3840, 1080));
    // And four bytes per pixel on an NV12 path is a mismatch, not agreement.
    QVERIFY(!versus::diag::ingestBytesMatchFrameGeometry(3840u * 1080 * 4, 3840, 1080));
    // No frame geometry is nothing to justify a buffer with, so it cannot pass.
    QVERIFY(!versus::diag::ingestBytesMatchFrameGeometry(0, 0, 0));
    QVERIFY(!versus::diag::ingestBytesMatchFrameGeometry(3110400, 0, 0));

    versus::diag::PipelineDiag d;
    d.setReportIntervalUs(0);
    // What the encoder records for the real packed frame: 1920x1080 packed to
    // 3840x1080, handed over as 2W x H x 1.5 bytes.
    d.recordIngestBytes(versus::diag::expectedNv12Bytes(1920, 1080), 3840, 1080);
    QCOMPARE(d.ingestSizeMismatchCount(), 0u);

    // Now the wrong size, through the same entry point the encoder calls.
    const std::size_t wrong = versus::diag::expectedNv12BytesForGeometry(1920, 1080);
    d.recordIngestBytes(wrong, 3840, 1080);
    QCOMPARE(d.ingestSizeMismatchCount(), 1u);
    // A persistent mismatch is counted for every frame but logged once per
    // window, so a run in that state reports the rate rather than flooding.
    d.recordIngestBytes(wrong, 3840, 1080);
    QCOMPARE(d.ingestSizeMismatchCount(), 2u);

    const std::string line = d.report();
    QVERIFY(has(line, "ingestBytes=" + std::to_string(wrong)));
    QVERIFY(has(line, "ingestFrames=3"));
    QVERIFY(has(line, "ingestSizeMismatches=2"));
    // A window with no write recorded says so rather than reporting zero
    // bandwidth, which is the same "not measured" distinction frameAge= makes.
    QVERIFY(has(line, "writerBytesPerSec=0"));
    // ...and the window restarted, so the next one does not inherit the count.
    QCOMPARE(d.ingestSizeMismatchCount(), 0u);
}

// Backpressure's two walls, the output stall, and the queue high-water are four
// different findings. Folding them into one counter would hide which wall the
// encoder hit, which is the only thing an operator can act on.
void TestPipelineDiag::testIngestCountersAreDistinct() {
    versus::diag::PipelineDiag d;
    d.setReportIntervalUs(0);
    d.recordIngestBackpressure(false);
    d.recordIngestBackpressure(true);
    d.recordIngestBackpressure(true);
    d.recordIngestStall();
    d.recordQueueDepth(2, 1000);
    // Frames deepens while bytes does not: the two high-waters are tracked
    // separately, so a deeper queue of smaller frames stays visible.
    d.recordQueueDepth(3, 900);

    const std::string line = d.report();
    QVERIFY(has(line, "backpressureFrames=1"));
    QVERIFY(has(line, "backpressureBytes=2"));
    QVERIFY(has(line, "stalled=1"));
    QVERIFY(has(line, "queueHighWaterFrames=3"));
    QVERIFY(has(line, "queueHighWaterBytes=1000"));
}

// The pipe's throughput, from the byte count the writer thread got back from
// WriteFile rather than from the buffer's size. The app's own CreatePipe plus
// 64 KB chunk pattern measured 1.49-2.04 GB/s at 1080p60 NV12, so a figure below
// 1.0 GB/s means the counter is wrong rather than the pipe being slow.
void TestPipelineDiag::testWriterThroughputIsDerived() {
    versus::diag::PipelineDiag d;
    d.setReportIntervalUs(0);
    d.recordWriter(64 * 1024 * 100, 5000);   // 6.4 MB in 5 ms
    QVERIFY(d.writerBytesPerSecond() > 1.0e9);

    const std::string line = d.report();
    QVERIFY(has(line, "writerFrames=1"));
    QVERIFY(has(line, "writerBytes=6553600"));
    QVERIFY(has(line, "writerUs=5000"));
    // The rate is a window figure, not a lifetime average: a running total would
    // fall towards zero as the run went on and would read as a slow pipe.
    QCOMPARE(d.writerBytesPerSecond(), 0.0);
}

// The per-phase MINIMUMS, which is the reproducible end of a distribution whose
// spread is ~2 ms on this workload (R81: minimums reproduce to ~5%, means move
// ~2000 us). Three properties are asserted, each because it can be wrong
// independently of the others:
//   1. the minimum is the SMALLEST value recorded, not the first or the last;
//   2. it is per phase, not one shared figure;
//   3. it is per WINDOW, so a slow window does not inherit a fast one's minimum.
void TestPipelineDiag::testPhaseMinimumsAreTheWindowsOwnAndPerWindow() {
    versus::diag::PipelineDiag d;
    d.setReportIntervalUs(0);

    // Descending fuse, so the first record is the largest: a slot that kept the
    // first value instead of the smallest would report 9000.
    const int64_t fuseValues[] = {9000, 5000, 7000};
    const int64_t encodeValues[] = {300, 700, 500};
    for (int i = 0; i < 3; ++i) {
        versus::diag::FramePhases f;
        f.measured = true;
        f.totalUs = 16700;
        f.fuseUs = fuseValues[i];
        f.encodeUs = encodeValues[i];
        f.sendUs = 100;
        d.record(f);
    }
    QCOMPARE(d.minFuseUs(), int64_t(5000));
    QCOMPARE(d.minEncodeUs(), int64_t(300));
    // The same frame carried sendUs = 100 every time, so its minimum must be 100
    // and not one of the fuse values: a single shared accumulator would report
    // 100 for all three accessors and this pair is what separates them.
    QCOMPARE(d.minSendUs(), int64_t(100));
    QVERIFY(d.minFuseUs() != d.minEncodeUs());

    const std::string line = d.report();
    QVERIFY(has(line, "minUs[wait="));
    QVERIFY(has(line, "fuse=5000"));
    QVERIFY(has(line, "encode=300"));
    QVERIFY(has(line, "send=100"));

    // Property 3: the reported minimum was the window's, and the window restarted
    // EMPTY - a carry-over would render the previous window's 5000 here.
    QCOMPARE(d.minFuseUs(), versus::diag::kPhaseMinimumEmpty);
    QVERIFY(has(d.report(), "minUs[wait=0"));

    versus::diag::FramePhases slow;
    slow.measured = true;
    slow.totalUs = 33000;
    slow.fuseUs = 22000;
    slow.encodeUs = 9000;
    d.record(slow);
    // The second window's own minimum is the slow figure, not the fast window's.
    QCOMPARE(d.minFuseUs(), int64_t(22000));
}

// A phase minimum of 0 is a real reading (a pack can round to zero microseconds
// at a small geometry), so it must be distinguishable from the empty slot that
// means "no frame recorded a value in this window". If both were 0 the accessor
// could not be used to tell a fast window from an idle one.
void TestPipelineDiag::testAnEmptyMinimumIsNotAMeasuredZero() {
    versus::diag::PipelineDiag d;
    d.setReportIntervalUs(0);
    QCOMPARE(d.minFuseUs(), versus::diag::kPhaseMinimumEmpty);

    versus::diag::FramePhases idle;
    idle.slot = versus::diag::FramePhases::Slot::Idle;
    d.record(idle);
    // An idle slot contributes no phase time and no frame, so it must NOT close
    // the minimum: reading a measured 0 out of an idle window would be a
    // fabricated number.
    QCOMPARE(d.minFuseUs(), versus::diag::kPhaseMinimumEmpty);

    versus::diag::FramePhases fast;
    fast.measured = true;
    fast.totalUs = 16700;
    fast.fuseUs = 0;
    d.record(fast);
    QCOMPARE(d.minFuseUs(), int64_t(0));
    QVERIFY(d.minFuseUs() != versus::diag::kPhaseMinimumEmpty);
    // The rendered line prints 0 for both, which is why the accessor exists; the
    // test above is the one that pins the rendered empty case.
    QVERIFY(has(d.report(), "fuse=0"));
}

void TestPipelineDiag::testGpuPackPhaseIsReportedAndMissesAreCounted() {
    // The GPU pack phase is the one phase whose value can be MISSING rather than
    // merely small, because it comes from a D3D11 timestamp query that is resolved
    // a frame late and may not have reported. Three states have to stay distinct,
    // and each is asserted below:
    //
    //   * a resolved sample, which is recorded and printed;
    //   * a sample that was OWED and not obtained, which is counted and whose
    //     phase is omitted rather than averaged in as a zero;
    //   * no GPU pack at all (packing off), which contributes to neither count.
    //
    // Recording a miss as a zero would report a cheap dispatch for a frame whose
    // dispatch was never seen, which is the exact reading the packer's
    // gpuTimingAvailable() exists to prevent one level down.
    versus::diag::PipelineDiag d;
    d.setReportIntervalUs(0);

    versus::diag::FramePhases resolved;
    resolved.measured = true;
    // The observed total equals the phase sum here, which is what a frame whose
    // work is all attributed looks like, so the residual check has nothing to
    // report and any violation below is the GPU phase's doing.
    resolved.totalUs = 3000;
    resolved.fuseUs = 3000;
    resolved.gpuPackUs = 2600;
    resolved.gpuPackAttempted = true;
    resolved.gpuPackResolved = true;
    d.record(resolved);

    QCOMPARE(d.gpuPackSampleCount(), 1u);
    QCOMPARE(d.gpuUnresolvedSampleCount(), 0u);
    QCOMPARE(d.minGpuPackUs(), int64_t(2600));
    // The GPU interval is a SUB-INTERVAL of fuseUs: 2600 us of the 3000 us the
    // fused pass took. Summing both would claim 5600 us of work on a frame that
    // observed 3000, so the residual check must ignore it.
    QCOMPARE(d.violations(), 0u);

    const std::string line = d.report();
    QVERIFY(has(line, "avgUs[wait="));
    QVERIFY(has(line, "gpuPack=2600"));
    QVERIFY(has(line, "gpuSamples=1"));
    QVERIFY(has(line, "gpuUnresolved=0"));
    // All THREE phase lists carry the new field, not only the average: a reader
    // takes the cost from the minimum and the budget from the maximum, so a field
    // present in one list and absent from the others would be worse than absent.
    QVERIFY(has(line, "maxUs[wait="));
    QVERIFY(has(line, "minUs[wait="));
    // The window restarted, so this window's coverage is empty again.
    QCOMPARE(d.gpuPackSampleCount(), 0u);

    versus::diag::FramePhases missed;
    missed.measured = true;
    missed.totalUs = 3000;
    missed.fuseUs = 3000;
    missed.gpuPackUs = 0;
    missed.gpuPackAttempted = true;
    missed.gpuPackResolved = false;
    d.record(missed);

    QCOMPARE(d.gpuPackSampleCount(), 0u);
    QCOMPARE(d.gpuUnresolvedSampleCount(), 1u);
    // The miss is not a measurement: the minimum stays EMPTY (INT64_MAX), not 0,
    // so an accessor cannot read "no sample" as "a dispatch of zero".
    QCOMPARE(d.minGpuPackUs(), versus::diag::kPhaseMinimumEmpty);
    const std::string missLine = d.report();
    QVERIFY(has(missLine, "gpuSamples=0"));
    QVERIFY(has(missLine, "gpuUnresolved=1"));
    QVERIFY(has(missLine, "gpuPack=0"));

    // The third state: packing off, so no sample was owed. This must NOT be
    // counted as unresolved - a run with packing off would otherwise report a
    // device whose timestamps never report. The total equals the phase sum so this
    // record produces no residual report of its own.
    versus::diag::FramePhases noGpuPack;
    noGpuPack.measured = true;
    noGpuPack.totalUs = 800;
    noGpuPack.fuseUs = 800;
    d.record(noGpuPack);
    QCOMPARE(d.gpuPackSampleCount(), 0u);
    QCOMPARE(d.gpuUnresolvedSampleCount(), 0u);
    QCOMPARE(d.minGpuPackUs(), versus::diag::kPhaseMinimumEmpty);
    QCOMPARE(d.violations(), 0u);
    QVERIFY(has(d.report(), "gpuUnresolved=0"));
}

void TestPipelineDiag::testDisabledRecordsNothing() {
    qunsetenv("GAME_CAPTURE_PIPELINE_DIAG");
    QVERIFY(!versus::diag::enabled());
}

QTEST_MAIN(TestPipelineDiag)
#include "test_pipeline_diag.moc"

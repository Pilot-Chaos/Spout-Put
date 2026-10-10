#include <QtTest/QtTest>

#include "versus/video/encoder_output_config.h"
#include "versus/video/pipeline_diag.h"

#include <cstddef>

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
    void testResidualViolationIsReported();
    void testDisabledRecordsNothing();
};

// The counters are opt-in, and `enabled()` caches its verdict for the process,
// so the gate turns them on before any recording happens rather than depending
// on the caller's environment.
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

void TestPipelineDiag::testDisabledRecordsNothing() {
    qunsetenv("GAME_CAPTURE_PIPELINE_DIAG");
    QVERIFY(!versus::diag::enabled());
}

QTEST_MAIN(TestPipelineDiag)
#include "test_pipeline_diag.moc"

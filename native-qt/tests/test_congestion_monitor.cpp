#include <QtTest/QtTest>

#include "versus/receiver/congestion_monitor.h"

using versus::receiver::CongestionCounters;
using versus::receiver::CongestionLevel;
using versus::receiver::CongestionMonitor;
using versus::receiver::CongestionSample;
using versus::receiver::CongestionThresholds;
using versus::receiver::congestionSampleForInterval;

namespace {

CongestionSample makeSample(double busyPercent, double decodeMs, double dropPercent = 0.0)
{
    CongestionSample sample;
    sample.gpuBusyPercent = busyPercent;
    sample.decodeMsAverage = decodeMs;
    sample.frameDropPercent = dropPercent;
    sample.valid = true;
    return sample;
}

void feed(CongestionMonitor &monitor, const CongestionSample &sample, int times)
{
    for (int i = 0; i < times; ++i) {
        monitor.sample(sample);
    }
}

}  // namespace

class TestCongestionMonitor : public QObject {
    Q_OBJECT

  private slots:
    void startsUnknownAndNeedsASample();
    void calmSamplesReportClear();
    void busyGpuAloneReportsBusy();
    void slowDecoderAloneReportsDecoderSlow();
    void bothReportCongested();
    void oneSpikeDoesNotEscalate();
    void recoveryNeedsMoreSamplesThanEscalation();
    void invalidSamplesNeitherEscalateNorRecover();
    void thresholdsAreConfigurable();
    void diagnosticsTextNamesTheMeasurementAndTheAction();
    void busyCountsTheVideoEngineToo();
    void reasonSurvivesTheRecoveryRunAndNamesDrops();
    void congestedNeedsTheRecoveryBarToStepDown();
    void lowFrameRateIsNotASlowDecoder();
    void dropsAreMeasuredPerIntervalNotCumulative();
    void counterResetStartsANewInterval();
    void constructorClampsInvalidThresholds();
};

void TestCongestionMonitor::startsUnknownAndNeedsASample()
{
    CongestionMonitor monitor;
    QCOMPARE(monitor.level(), CongestionLevel::Unknown);
    QCOMPARE(QString::fromLatin1(monitor.levelName()), QString("unknown"));
    QVERIFY(monitor.reason().empty());
    QVERIFY(monitor.advice().empty());
}

void TestCongestionMonitor::calmSamplesReportClear()
{
    CongestionMonitor monitor;
    feed(monitor, makeSample(10.0, 2.0), 3);
    QCOMPARE(monitor.level(), CongestionLevel::Clear);
    QCOMPARE(QString::fromLatin1(monitor.levelName()), QString("clear"));
    QVERIFY(monitor.reason().empty());
    QVERIFY2(monitor.advice().empty(), "nothing to advise when nothing is wrong");
}

void TestCongestionMonitor::busyGpuAloneReportsBusy()
{
    CongestionMonitor monitor;
    // 96% GPU but decode is 2 ms: the desktop is busy, the receiver is fine. Calling this
    // "congested" would send the operator after the wrong problem.
    feed(monitor, makeSample(96.0, 2.0), 3);
    QCOMPARE(monitor.level(), CongestionLevel::Busy);
    QCOMPARE(QString::fromLatin1(monitor.levelName()), QString("busy"));
    QVERIFY2(monitor.reason().find("GPU 96%") != std::string::npos, monitor.reason().c_str());
    QVERIFY2(monitor.advice().find("Another program is using the GPU") != std::string::npos,
             monitor.advice().c_str());
}

void TestCongestionMonitor::slowDecoderAloneReportsDecoderSlow()
{
    CongestionMonitor monitor;
    feed(monitor, makeSample(20.0, 12.0), 3);
    QCOMPARE(monitor.level(), CongestionLevel::DecoderSlow);
    QCOMPARE(QString::fromLatin1(monitor.levelName()), QString("decoder-slow"));
    QVERIFY2(monitor.reason().find("decode 12 ms") != std::string::npos, monitor.reason().c_str());
}

void TestCongestionMonitor::bothReportCongested()
{
    CongestionMonitor monitor;
    feed(monitor, makeSample(95.0, 14.0), 3);
    QCOMPARE(monitor.level(), CongestionLevel::Congested);
    QCOMPARE(QString::fromLatin1(monitor.levelName()), QString("congested"));
    QVERIFY2(monitor.reason().find("GPU 95%") != std::string::npos, monitor.reason().c_str());
    QVERIFY2(monitor.reason().find("decode 14 ms") != std::string::npos, monitor.reason().c_str());
}

void TestCongestionMonitor::oneSpikeDoesNotEscalate()
{
    CongestionMonitor monitor;
    feed(monitor, makeSample(20.0, 2.0), 5);
    QCOMPARE(monitor.level(), CongestionLevel::Clear);
    monitor.sample(makeSample(99.0, 30.0, 20.0));
    QVERIFY2(monitor.level() == CongestionLevel::Clear,
             "a single spike must not escalate; the level would flap every second");
    feed(monitor, makeSample(99.0, 30.0, 20.0), 2);
    QCOMPARE(monitor.level(), CongestionLevel::Congested);
}

void TestCongestionMonitor::recoveryNeedsMoreSamplesThanEscalation()
{
    CongestionMonitor monitor;
    feed(monitor, makeSample(99.0, 30.0), 3);
    QCOMPARE(monitor.level(), CongestionLevel::Congested);

    // Two calm samples are not enough: they could be the gap between two saturated windows.
    feed(monitor, makeSample(10.0, 2.0), 2);
    QCOMPARE(monitor.level(), CongestionLevel::Congested);
    feed(monitor, makeSample(10.0, 2.0), 3);
    QCOMPARE(monitor.level(), CongestionLevel::Clear);
}

void TestCongestionMonitor::invalidSamplesNeitherEscalateNorRecover()
{
    CongestionMonitor monitor;
    feed(monitor, makeSample(99.0, 30.0), 3);
    QCOMPARE(monitor.level(), CongestionLevel::Congested);

    CongestionSample gap;
    gap.valid = false;
    for (int i = 0; i < 10; ++i) {
        monitor.sample(gap);
    }
    QVERIFY2(monitor.level() == CongestionLevel::Congested,
             "a missing measurement is not evidence of calm");
    QCOMPARE(monitor.samplesSeen(), std::uint64_t{13});
    QVERIFY2(monitor.lastSample().valid, "the last real sample is kept for the report");
}

void TestCongestionMonitor::thresholdsAreConfigurable()
{
    versus::receiver::CongestionThresholds thresholds;
    thresholds.busyPercent = 50.0;
    thresholds.decodeMsAverage = 4.0;
    thresholds.samplesToEscalate = 1;
    thresholds.samplesToRecover = 1;
    CongestionMonitor monitor(thresholds);

    monitor.sample(makeSample(60.0, 1.0));
    QCOMPARE(monitor.level(), CongestionLevel::Busy);
    monitor.sample(makeSample(10.0, 1.0));
    QCOMPARE(monitor.level(), CongestionLevel::Clear);

    monitor.setThresholds(thresholds);
    QCOMPARE(monitor.thresholds().busyPercent, 50.0);
}

void TestCongestionMonitor::diagnosticsTextNamesTheMeasurementAndTheAction()
{
    CongestionMonitor monitor;
    feed(monitor, makeSample(10.0, 2.0), 1);
    monitor.reset();
    QCOMPARE(monitor.level(), CongestionLevel::Unknown);
    QCOMPARE(monitor.samplesSeen(), std::uint64_t{0});

    // Drops alone are a decoder problem: the reason names drops, not decode time.
    CongestionMonitor drops;
    feed(drops, makeSample(20.0, 2.0, 5.0), 3);
    QCOMPARE(drops.level(), CongestionLevel::DecoderSlow);
    QVERIFY2(drops.reason().find("drops 5%") != std::string::npos, drops.reason().c_str());
}

void TestCongestionMonitor::busyCountsTheVideoEngineToo()
{
    // Review 04#12: videoEnginePercent was carried in the sample and never read. A video engine pinned
    // while the 3D engine idles is the exact case this monitor exists to name.
    CongestionMonitor monitor;
    CongestionSample sample = makeSample(10.0, 2.0);
    sample.videoEnginePercent = 92.0;
    feed(monitor, sample, 3);
    QCOMPARE(monitor.level(), CongestionLevel::Busy);
    QVERIFY2(monitor.reason().find("GPU 92%") != std::string::npos, monitor.reason().c_str());
}

void TestCongestionMonitor::reasonSurvivesTheRecoveryRunAndNamesDrops()
{
    // The reason used to be recomputed from the newest sample, so during the recovery run - when the
    // sample is already calm - a "congested" level explained nothing. It is latched now.
    CongestionMonitor monitor;
    feed(monitor, makeSample(10.0, 2.0, 9.0), 3);
    QCOMPARE(monitor.level(), CongestionLevel::DecoderSlow);
    const std::string latched = monitor.reason();
    QVERIFY2(latched.find("drops 9%") != std::string::npos,
             "drops are named even when the decode time is the other axis");

    // One calm sample is not enough to clear, and the reason must still be the one that set the level.
    monitor.sample(makeSample(5.0, 1.0));
    QCOMPARE(monitor.level(), CongestionLevel::DecoderSlow);
    QCOMPARE(monitor.reason(), latched);
}

void TestCongestionMonitor::congestedNeedsTheRecoveryBarToStepDown()
{
    // Congested is the two-axis judgement; leaving it used to take a single single-axis sample.
    CongestionMonitor monitor;
    feed(monitor, makeSample(95.0, 14.0), 3);
    QCOMPARE(monitor.level(), CongestionLevel::Congested);

    monitor.sample(makeSample(95.0, 2.0));
    QCOMPARE(monitor.level(), CongestionLevel::Congested);
    for (int i = 0; i < 4; ++i) {
        monitor.sample(makeSample(95.0, 2.0));
    }
    QCOMPARE(monitor.level(), CongestionLevel::Busy);
}

void TestCongestionMonitor::lowFrameRateIsNotASlowDecoder()
{
    // S04#10: the headless sampler used to derive decode cost as 1000/fps, so a healthy 15 fps feed
    // (~66 ms per frame) cleared the 8 ms decoder bar on its own and every low-frame-rate stream read
    // "decoder-slow". The interval sample carries no decode measurement at all.
    CongestionMonitor monitor;
    CongestionCounters previous;
    for (int i = 0; i < 5; ++i) {
        CongestionCounters current = previous;
        current.framesDecoded += 15;  // one second at 15 fps, nothing dropped
        const CongestionSample sample = congestionSampleForInterval(previous, current);
        QVERIFY2(sample.valid, "an interval of real counters is a usable sample");
        QCOMPARE(sample.decodeMsAverage, 0.0);
        QCOMPARE(sample.frameDropPercent, 0.0);
        monitor.sample(sample);
        previous = current;
    }
    QVERIFY2(monitor.level() != CongestionLevel::DecoderSlow,
             "15 fps with no drops is a healthy feed, not a slow decoder");
    QCOMPARE(monitor.level(), CongestionLevel::Clear);
}

void TestCongestionMonitor::dropsAreMeasuredPerIntervalNotCumulative()
{
    // S04#10: the drop percentage used to be computed from the worker's cumulative counters, so one
    // bad second kept reporting its drops for the rest of the run and the monitor could never say
    // "clear" again. Each interval now carries only its own drops.
    const CongestionSample spike =
        congestionSampleForInterval(CongestionCounters{900, 0}, CongestionCounters{950, 50});
    QCOMPARE(spike.frameDropPercent, 50.0);  // 50 decoded, 50 dropped in this window

    CongestionMonitor monitor;
    feed(monitor, spike, 3);
    QCOMPARE(monitor.level(), CongestionLevel::DecoderSlow);

    CongestionCounters previous{950, 50};
    for (int i = 0; i < 5; ++i) {
        CongestionCounters current = previous;
        current.framesDecoded += 50;  // a clean second: the cumulative total is unchanged
        const CongestionSample quiet = congestionSampleForInterval(previous, current);
        QCOMPARE(quiet.frameDropPercent, 0.0);
        monitor.sample(quiet);
        previous = current;
    }
    // The cumulative ratio still reads 50/1150, above the 2% bar: only a per-interval sample recovers.
    QCOMPARE(monitor.level(), CongestionLevel::Clear);
}

void TestCongestionMonitor::counterResetStartsANewInterval()
{
    // A restart starts the worker's counters again, so a current value below the previous one is not a
    // negative interval: the new total is the whole interval, and an unchanged pair is 0%, not a
    // bogus percentage from an underflowed subtraction.
    const CongestionSample afterReset =
        congestionSampleForInterval(CongestionCounters{4000, 25}, CongestionCounters{3, 1});
    QCOMPARE(afterReset.frameDropPercent, 25.0);  // 3 decoded, 1 dropped after the restart
    QCOMPARE(afterReset.decodeMsAverage, 0.0);

    const CongestionSample unchanged =
        congestionSampleForInterval(CongestionCounters{4000, 25}, CongestionCounters{4000, 25});
    QCOMPARE(unchanged.frameDropPercent, 0.0);
    QCOMPARE(unchanged.decodeMsAverage, 0.0);
}

void TestCongestionMonitor::constructorClampsInvalidThresholds()
{
    // S04#13: the constructor copied the struct straight into thresholds_, so a caller-supplied
    // samplesToEscalate of 0 made even a calm sample "agree" enough to escalate. One sample bar is
    // the floor.
    CongestionThresholds invalid;
    invalid.samplesToEscalate = 0;
    CongestionMonitor monitor(invalid);
    QCOMPARE(monitor.thresholds().samplesToEscalate, 1);
    monitor.sample(makeSample(10.0, 2.0));
    QVERIFY2(monitor.level() != CongestionLevel::Congested,
             "an unclamped zero escalation bar would call a calm sample congested");

    CongestionThresholds noRecovery;
    noRecovery.samplesToRecover = -7;
    CongestionMonitor recovering(noRecovery);
    QCOMPARE(recovering.thresholds().samplesToRecover, 1);
}

QTEST_GUILESS_MAIN(TestCongestionMonitor)
#include "test_congestion_monitor.moc"

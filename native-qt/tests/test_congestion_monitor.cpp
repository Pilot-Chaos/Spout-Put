#include <QtTest/QtTest>

#include "versus/receiver/congestion_monitor.h"

using versus::receiver::CongestionLevel;
using versus::receiver::CongestionMonitor;
using versus::receiver::CongestionSample;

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

QTEST_GUILESS_MAIN(TestCongestionMonitor)
#include "test_congestion_monitor.moc"

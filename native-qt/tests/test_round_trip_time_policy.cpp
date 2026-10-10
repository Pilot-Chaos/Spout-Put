#include <QtTest/QtTest>

#include <optional>

#include "versus/webrtc/round_trip_time_policy.h"

class TestRoundTripTimePolicy : public QObject {
    Q_OBJECT

  private slots:
    void testAbsentSampleIsNotAMeasurement();
    void testZeroSampleIsNotAUsableReading();
    void testNegativeSampleIsNotAUsableReading();
    void testPositiveSampleIsReportedUnchanged();
    void testNoMeasuredPeerLeavesTheHeadlineUnknown();
    void testHeadlineIsTheWorstMeasuredPeer();
};

void TestRoundTripTimePolicy::testAbsentSampleIsNotAMeasurement() {
    QVERIFY(!versus::webrtc::measuredRoundTripTimeMs(std::nullopt).has_value());
}

void TestRoundTripTimePolicy::testZeroSampleIsNotAUsableReading() {
    // usrsctp truncates its microsecond RTT to whole milliseconds, so a genuinely
    // sub-millisecond path reports 0. But SCTP_STATUS also memsets the field to 0
    // when there is no primary destination, so at this layer a 0 cannot be told
    // apart from an association that has measured nothing. Reporting it as a
    // reading would let the operator of a distant viewer see a healthy path at the
    // very moment nothing had been measured.
    QVERIFY(!versus::webrtc::measuredRoundTripTimeMs(0).has_value());
}

void TestRoundTripTimePolicy::testNegativeSampleIsNotAUsableReading() {
    // The kernel field is unsigned, so a negative can only be a broken sample.
    QVERIFY(!versus::webrtc::measuredRoundTripTimeMs(-3).has_value());
}

void TestRoundTripTimePolicy::testPositiveSampleIsReportedUnchanged() {
    const auto measured = versus::webrtc::measuredRoundTripTimeMs(42);
    QVERIFY(measured.has_value());
    QCOMPARE(*measured, 42);
}

void TestRoundTripTimePolicy::testNoMeasuredPeerLeavesTheHeadlineUnknown() {
    QVERIFY(!versus::webrtc::worstMeasuredRoundTripTimeMs({}).has_value());
    QVERIFY(!versus::webrtc::worstMeasuredRoundTripTimeMs({std::nullopt, 0}).has_value());
}

void TestRoundTripTimePolicy::testHeadlineIsTheWorstMeasuredPeer() {
    const auto worst =
        versus::webrtc::worstMeasuredRoundTripTimeMs({30, std::nullopt, 180, 0, 95});
    QVERIFY(worst.has_value());
    QCOMPARE(*worst, 180);
}

QTEST_MAIN(TestRoundTripTimePolicy)
#include "test_round_trip_time_policy.moc"

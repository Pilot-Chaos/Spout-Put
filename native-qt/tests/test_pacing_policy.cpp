#include <QtTest/QtTest>

#include <chrono>

#include "versus/webrtc/pacing_policy.h"

class TestPacingPolicy : public QObject {
    Q_OBJECT

  private slots:
    void testHeadroomAppliesAtTheHigherOfCeilingAndBitrate();
    void testBitrateFloorAppliesToTinyConfigurations();
    void testCreditAccruesWithElapsedTime();
    void testCreditIsCappedAtOneInterval();
    void testSendRequiresPositiveCreditAndANonEmptyPacket();
    void testQueueBoundIsTimeBasedNotCountBased();
};

// The pacer's budget is a rate in kbps, and the headroom must be taken from
// whichever of the configured ceiling and the configured bitrate is higher: the
// ceiling is what the encoder was told not to exceed, so pacing below it would
// throttle a stream that is already inside its own limit.
void TestPacingPolicy::testHeadroomAppliesAtTheHigherOfCeilingAndBitrate() {
    QCOMPARE(versus::webrtc::sendPacingKbps(12000, 12000), 15000);
    QCOMPARE(versus::webrtc::sendPacingKbps(8000, 12000), 15000);
    QCOMPARE(versus::webrtc::sendPacingKbps(12000, 8000), 15000);
}

// A misconfigured or not-yet-populated rate must not collapse the pacer to zero,
// which would stall the stream outright.
void TestPacingPolicy::testBitrateFloorAppliesToTinyConfigurations() {
    QCOMPARE(versus::webrtc::sendPacingKbps(0, 0), versus::webrtc::kSendPacingMinBitrateKbps);
    QCOMPARE(versus::webrtc::sendPacingKbps(100, 0), versus::webrtc::kSendPacingMinBitrateKbps);
}

// Credit accrues at the configured byte rate over the elapsed time. Both cases
// below are chosen to land strictly under the one-interval cap: an expectation
// that equals the cap is also the answer a saturating implementation gives, so it
// would prove nothing about accrual.
void TestPacingPolicy::testCreditAccruesWithElapsedTime() {
    // 1000 B/s for 2 ms is 2 bytes, with nothing carried over.
    QVERIFY(qFuzzyCompare(versus::webrtc::sendPacingCreditAfter(
                              0.0, std::chrono::milliseconds(2), 1000.0,
                              versus::webrtc::kSendPacingInterval),
                          2.0));
    // 1000 B/s for 1 ms is 1 byte, accrued onto the 3 bytes already banked.
    QVERIFY(qFuzzyCompare(versus::webrtc::sendPacingCreditAfter(
                              3.0, std::chrono::milliseconds(1), 1000.0,
                              versus::webrtc::kSendPacingInterval),
                          4.0));
}

// After a long stall the pacer must resume as if only one interval had passed.
// Banking a whole stall's worth of credit would authorise a burst far larger than
// the configured rate, which is exactly the behaviour pacing exists to prevent.
void TestPacingPolicy::testCreditIsCappedAtOneInterval() {
    const double credit = versus::webrtc::sendPacingCreditAfter(
        5.0, std::chrono::milliseconds(500), 1000.0, versus::webrtc::kSendPacingInterval);
    QVERIFY(qFuzzyCompare(credit, 5.0));
}

// One packet may exceed the available credit -- the pacer must not deadlock on a
// packet larger than a single interval's worth of bytes. A zero-byte packet, by
// contrast, is not a send at all, and no credit means no send either.
void TestPacingPolicy::testSendRequiresPositiveCreditAndANonEmptyPacket() {
    QVERIFY(versus::webrtc::sendPacingAllowsSend(1.0, 1400));
    QVERIFY(!versus::webrtc::sendPacingAllowsSend(0.0, 1400));
    QVERIFY(!versus::webrtc::sendPacingAllowsSend(1.0, 0));
}

// The queue bound is a latency bound: it is the number of bytes that can be sent
// in kSendPacingMaxQueueSeconds at the current rate, so it scales with the rate
// rather than counting packets.
void TestPacingPolicy::testQueueBoundIsTimeBasedNotCountBased() {
    const double bound = versus::webrtc::sendPacingMaxQueuedBytes(1875000.0);
    QVERIFY(qFuzzyCompare(bound, 93750.0));
}

QTEST_MAIN(TestPacingPolicy)
#include "test_pacing_policy.moc"

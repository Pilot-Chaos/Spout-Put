#include <QtTest/QtTest>

#include <chrono>

#include "versus/webrtc/pacing_policy.h"
#include "versus/webrtc/webrtc_client.h"
#include "versus/video/video_encoder.h"

class TestPacingPolicy : public QObject {
    Q_OBJECT

  private slots:
    void testHeadroomAppliesAtTheHigherOfCeilingAndBitrate();
    void testBitrateFloorAppliesToTinyConfigurations();
    void testCreditAccruesWithElapsedTime();
    void testCreditIsCappedAtOneInterval();
    void testSendRequiresPositiveCreditAndANonEmptyPacket();
    void testQueueBoundIsTimeBasedNotCountBased();
    void testOnlyPacketizedCodecsAreSupported_data();
    void testOnlyPacketizedCodecsAreSupported();
    void testThePredicateCoversBothCodecEnums();
};

// The codec rule has one definition and it is a positive list: a codec is paced
// only when it has a real packetizer in the media chain. Everything else -- VP9,
// which has none, and VP8, which has no counterpart in PeerConfig at all -- is
// refused.
//
// The VP8 row is the one that matters most: the rule used to be written `!= VP9`
// in three places, and against versus::video::VideoCodec that said "paceable" for
// VP8. Any implementation that restates the rule as a negation fails this row.
void TestPacingPolicy::testOnlyPacketizedCodecsAreSupported_data() {
    QTest::addColumn<int>("videoCodec");
    QTest::addColumn<int>("peerCodec");
    QTest::addColumn<bool>("supported");

    using Video = versus::video::VideoCodec;
    using Peer = versus::webrtc::PeerConfig::VideoCodec;

    QTest::newRow("h264") << static_cast<int>(Video::H264) << static_cast<int>(Peer::H264) << true;
    QTest::newRow("h265") << static_cast<int>(Video::H265) << static_cast<int>(Peer::H265) << true;
    QTest::newRow("av1") << static_cast<int>(Video::AV1) << static_cast<int>(Peer::AV1) << true;
    QTest::newRow("vp9") << static_cast<int>(Video::VP9) << static_cast<int>(Peer::VP9) << false;
    // VP8 has no PeerConfig counterpart; the peer column repeats H264 only because
    // the column has to hold something, and the peer assertion is skipped below.
    QTest::newRow("vp8-primary-has-no-peer-counterpart")
        << static_cast<int>(Video::VP8) << static_cast<int>(Peer::H264) << false;
}

void TestPacingPolicy::testOnlyPacketizedCodecsAreSupported() {
    QFETCH(int, videoCodec);
    QFETCH(int, peerCodec);
    QFETCH(bool, supported);

    const auto video = static_cast<versus::video::VideoCodec>(videoCodec);
    const auto peer = static_cast<versus::webrtc::PeerConfig::VideoCodec>(peerCodec);

    QCOMPARE(versus::webrtc::sendPacingSupported(video), supported);
    if (video != versus::video::VideoCodec::VP8)
        QCOMPARE(versus::webrtc::sendPacingSupported(peer), supported);
}

// Both enums are checked by the one definition, so the UI's enum and this layer's
// enum cannot disagree about what may be paced. The enums are not identical --
// versus::video::VideoCodec has VP8, PeerConfig::VideoCodec does not -- and this
// asserts that whatever the peer enum contains is decided by the same rule.
void TestPacingPolicy::testThePredicateCoversBothCodecEnums() {
    using Peer = versus::webrtc::PeerConfig::VideoCodec;

    QVERIFY(versus::webrtc::sendPacingSupported(Peer::H264));
    QVERIFY(versus::webrtc::sendPacingSupported(Peer::H265));
    QVERIFY(versus::webrtc::sendPacingSupported(Peer::AV1));
    QVERIFY(!versus::webrtc::sendPacingSupported(Peer::VP9));

    // The rule is not "everything is paceable": a value the list does not name is
    // refused rather than falling through to true.
    const auto unknown = static_cast<Peer>(65535);
    QVERIFY2(!versus::webrtc::sendPacingSupported(unknown),
             "an unnamed codec must be refused, not paced by default");
}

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

#include <QtTest/QtTest>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

#include "versus/webrtc/pacing_policy.h"
#include "versus/webrtc/send_pacer.h"

namespace {

using Clock = std::chrono::steady_clock;

// Every packet carries one repeated byte, so a released packet identifies itself
// unambiguously and the released sequence proves the release order.
rtc::message_ptr payloadPacket(std::size_t bytes, std::uint8_t marker) {
    const std::vector<std::byte> payload(bytes, static_cast<std::byte>(marker));
    return std::make_shared<rtc::Message>(payload.begin(), payload.end());
}

rtc::message_vector messagesOf(
    std::initializer_list<std::pair<std::size_t, std::uint8_t>> packets) {
    rtc::message_vector messages;
    messages.reserve(packets.size());
    for (const auto &[bytes, marker] : packets)
        messages.push_back(payloadPacket(bytes, marker));
    return messages;
}

// The released markers as text, so a failing comparison names the actual order
// rather than only a count.
QString sequenceOf(const std::vector<std::uint8_t> &markers) {
    QString sequence;
    for (const auto marker : markers) {
        if (!sequence.isEmpty())
            sequence += QLatin1Char(',');
        sequence += QString::number(marker);
    }
    return sequence;
}

// Every packet the chain hands over ends in exactly one of these three places, and
// the pacer has no fourth place to put one: `queued + released + overflow` is the
// number of packets it has taken in. This is the instrument the "never drop a
// packet" claim is asserted with.
//
// It replaced `QCOMPARE(stats.droppedPackets, 0)` at every site. That field was a
// hardcoded zero with no member behind it and no increment anywhere, so those
// assertions could not fail whatever the pacer did; the conserved total can. A
// packet discarded on any path -- a drain that skipped the queue, a release that
// popped without sending -- leaves the sum short of the number handed over, and
// the sites that can observe the transport also check that what left the queue
// arrived.
uint64_t packetsAccountedFor(const versus::webrtc::SendPacerStats &stats) {
    return stats.queuedPackets + stats.releasedPackets + stats.overflowPackets;
}

// The assertion form: compares the conserved total against the number of packets
// the chain handed over, and reports the split when it fails.
void verifyPacketsConserved(const versus::webrtc::SendPacerStats &stats,
                            uint64_t handedOver,
                            const char *where) {
    QVERIFY2(packetsAccountedFor(stats) == handedOver,
             qPrintable(QStringLiteral("%1: %2 of %3 packets accounted for (queued=%4 "
                                       "released=%5 overflow=%6) -- a packet went missing")
                            .arg(QLatin1String(where))
                            .arg(packetsAccountedFor(stats))
                            .arg(handedOver)
                            .arg(stats.queuedPackets)
                            .arg(stats.releasedPackets)
                            .arg(stats.overflowPackets)));
}

// Stands in for the chain's send callback: records what went out and in which
// order. Declared before the pacer in every case so it outlives the callback the
// pacer stores.
struct FakeTransport {
    std::vector<std::uint8_t> markers;
    uint64_t bytes = 0;

    rtc::message_callback callback() {
        return [this](rtc::message_ptr message) {
            markers.push_back(static_cast<std::uint8_t>((*message)[0]));
            bytes += message->size();
        };
    }

    QString sequence() const { return sequenceOf(markers); }
};

}  // namespace

class TestSendPacer : public QObject {
    Q_OBJECT

  private slots:
    void testDisabledPacerForwardsInline();
    void testEnabledPacerQueuesWithoutSending();
    void testDrainReleasesWithinBudgetInOrder();
    void testLongStallDoesNotBurst();
    void testOverflowIsReleasedUnpacedAndCounted();
    void testDisablingFlushesTheQueue();
    void testFlushReleasesEverything();
    void testKbpsChangeTakesEffect();
    void testKbpsDropTrimsTheOverflowedQueueWithNoOutgoing();
    void testConstructorAppliesTheKbpsFloor();
    void testSetKbpsAppliesTheKbpsFloor();
    void testSendFailureInDrainIsCountedAndSwallowed();
    void testOverflowSendFailureIsCountedAndRethrows();
    void testOverflowFailureRestoresTheBoundAndCountsEveryAttempt();
    void testDisableDiscardsBankedCredit();
    void testDefaultConstructedPacerIsEnabled();
    void testDefaultLatencyBoundIsThePolicyDefault();
    void testRaisedLatencyBoundQueuesMoreBeforeOverflowing();
    void testLoweringTheLatencyBoundTrimsImmediately();
    void testNonPositiveLatencyBoundKeepsTheDefault();
    void testSchedulerDrainsRegisteredPacers();
    void testStopIsIdempotentAndJoins();
    void testRemovedPacerIsNoLongerDrained();
    void testDestructorWithQueuedPacketsDoesNotHang();
    void testSchedulerDoesNotKeepDestroyedPacersAlive();
    void testSchedulerWithNoPacersIsClean();
    void testMultiPacerTickRotatesFairly();
    void testMultiPacerTickPrunesExpiredAndRemovedPacers();
};

// Pacing off has to be today's behaviour: the packets go out during outgoing, in
// order, and nothing is left behind for a scheduler to find. Nothing was queued,
// so nothing counts as released either.
void TestSendPacer::testDisabledPacerForwardsInline() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(8000.0);
    pacer.setEnabled(false);

    auto messages = messagesOf({{2000, 1}, {2000, 2}});
    pacer.outgoing(messages, transport.callback());

    QCOMPARE(transport.sequence(), QStringLiteral("1,2"));
    // The library sends whatever the chain leaves in the vector, so a handler
    // that forwards inline must take those packets out of it.
    QVERIFY(messages.empty());

    const auto stats = pacer.stats();
    QCOMPARE(stats.queuedPackets, uint64_t{0});
    QCOMPARE(stats.queuedBytes, uint64_t{0});
    QCOMPARE(stats.releasedPackets, uint64_t{0});
    QCOMPARE(stats.overflowPackets, uint64_t{0});
    // Forwarded inline: nothing entered the queue, so nothing may be counted as
    // released or overflowed either.
    verifyPacketsConserved(stats, 0, "disabled pacer forwarded inline");
    QCOMPARE(stats.sendFailures, uint64_t{0});
}

// Pacing on means the packets stop here. Sending them during outgoing as well
// would duplicate every packet the pacer later releases.
void TestSendPacer::testEnabledPacerQueuesWithoutSending() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(8000.0);
    pacer.setEnabled(true);

    auto messages = messagesOf({{2000, 1}, {2000, 2}});
    pacer.outgoing(messages, transport.callback());

    QVERIFY(transport.markers.empty());
    QVERIFY(messages.empty());

    const auto stats = pacer.stats();
    QCOMPARE(stats.queuedPackets, uint64_t{2});
    QCOMPARE(stats.queuedBytes, uint64_t{4000});
    QCOMPARE(stats.releasedPackets, uint64_t{0});
}

// One interval at 8000 kbps is 1_000_000 B/s * 5 ms = 5000 bytes. Four 2000-byte
// packets therefore leave as three: the third overshoots the 1000 bytes still
// banked, which is the one partial packet over budget the policy deliberately
// allows, and it leaves the credit at -1000 so the fourth waits.
//
// The released sequence is asserted, not a count. A pacer that released its
// queue out of order, or took the newest packet first, would still release three.
void TestSendPacer::testDrainReleasesWithinBudgetInOrder() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(8000.0);
    pacer.setEnabled(true);

    auto messages = messagesOf({{2000, 1}, {2000, 2}, {2000, 3}, {2000, 4}});
    pacer.outgoing(messages, transport.callback());

    const auto start = Clock::now();
    pacer.drain(start + std::chrono::milliseconds(5));

    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3"));
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{1});

    pacer.drain(start + std::chrono::milliseconds(10));

    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4"));
    const auto stats = pacer.stats();
    QCOMPARE(stats.queuedPackets, uint64_t{0});
    QCOMPARE(stats.queuedBytes, uint64_t{0});
    QCOMPARE(stats.releasedPackets, uint64_t{4});
    verifyPacketsConserved(stats, 4, "drain released the whole burst");
}

// Ten seconds of stall earns at most one interval of credit: the cap in
// sendPacingCreditAfter is what stops a stalled encoder from resuming as a
// burst. At 100_000 kbps one interval is 62_500 bytes, so of 100 queued
// 1000-byte packets exactly 62 fit and the 63rd is the permitted partial packet.
// An implementation that banked the whole stall would release all 100.
void TestSendPacer::testLongStallDoesNotBurst() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(100000.0);
    pacer.setEnabled(true);

    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 100; ++marker)
        messages.push_back(payloadPacket(1000, marker));
    pacer.outgoing(messages, transport.callback());
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{100});
    QCOMPARE(pacer.stats().overflowPackets, uint64_t{0});

    const auto start = Clock::now();
    pacer.drain(start + std::chrono::seconds(10));

    const auto stats = pacer.stats();
    QCOMPARE(stats.releasedPackets, uint64_t{63});
    QCOMPARE(transport.bytes, uint64_t{63000});
    QCOMPARE(stats.queuedPackets, uint64_t{37});
    verifyPacketsConserved(stats, 100, "long stall released 63 of 100");
}

// The queue bound is a latency bound: at 1000 kbps it is 125_000 B/s * 50 ms =
// 6250 bytes, so ten queued 1000-byte packets push the four oldest out
// immediately and unpaced. Overflow costs smoothness, never a packet, and it is
// counted separately from a paced release.
void TestSendPacer::testOverflowIsReleasedUnpacedAndCounted() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(1000.0);
    pacer.setEnabled(true);

    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 10; ++marker)
        messages.push_back(payloadPacket(1000, marker));

    pacer.outgoing(messages, transport.callback());

    // Released inside outgoing, before any drain: there is no scheduler here.
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4"));
    QVERIFY(messages.empty());

    const auto stats = pacer.stats();
    QCOMPARE(stats.overflowPackets, uint64_t{4});
    QCOMPARE(stats.queuedPackets, uint64_t{6});
    QCOMPARE(stats.queuedBytes, uint64_t{6000});
    QCOMPARE(stats.releasedPackets, uint64_t{0});
    // The four oldest left unpaced and the six newest are still queued; the
    // transport received the four, in order. Nothing was dropped.
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4"));
    verifyPacketsConserved(stats, 10, "overflow released the four oldest");
}

// Disabling mid-stream releases the backlog instead of stranding it: the chain
// has already handed those packets to the pacer and nothing else will send them.
void TestSendPacer::testDisablingFlushesTheQueue() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(8000.0);
    pacer.setEnabled(true);

    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 3; ++marker)
        messages.push_back(payloadPacket(1500, marker));
    pacer.outgoing(messages, transport.callback());
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{3});

    pacer.setEnabled(false);

    QVERIFY(!pacer.enabled());
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3"));
    const auto stats = pacer.stats();
    QCOMPARE(stats.queuedPackets, uint64_t{0});
    QCOMPARE(stats.queuedBytes, uint64_t{0});
    QCOMPARE(stats.releasedPackets, uint64_t{3});
    QCOMPARE(stats.overflowPackets, uint64_t{0});
}

// flush() releases the whole backlog now and unpaced, in order. It also discards
// the credit: banking it would let the next drain put an extra interval's worth
// on top of the burst that was just flushed, which is the opposite of what a
// flush is for.
//
// The discard is only observable when the queue happens to be empty with credit
// still banked -- a drain that leaves a packet behind leaves the credit at or
// below zero. So the second half drains three 1500-byte packets from a 5000-byte
// interval, which empties the queue with 500 bytes to spare, flushes that away,
// and then shows that a freshly queued packet cannot ride the 500 bytes.
void TestSendPacer::testFlushReleasesEverything() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(8000.0);
    pacer.setEnabled(true);

    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 5; ++marker)
        messages.push_back(payloadPacket(1500, marker));
    pacer.outgoing(messages, transport.callback());
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{5});

    pacer.flush();

    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4,5"));
    const auto flushed = pacer.stats();
    QCOMPARE(flushed.queuedPackets, uint64_t{0});
    QCOMPARE(flushed.queuedBytes, uint64_t{0});
    QCOMPARE(flushed.releasedPackets, uint64_t{5});
    QCOMPARE(flushed.overflowPackets, uint64_t{0});

    auto three = messagesOf({{1500, 6}, {1500, 7}, {1500, 8}});
    pacer.outgoing(three, transport.callback());

    const auto start = Clock::now();
    pacer.drain(start + std::chrono::milliseconds(5));
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4,5,6,7,8"));
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{0});

    pacer.flush();

    auto one = messagesOf({{1500, 9}});
    pacer.outgoing(one, transport.callback());
    pacer.drain(start + std::chrono::milliseconds(5));
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4,5,6,7,8"));
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{1});

    pacer.drain(start + std::chrono::milliseconds(10));
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4,5,6,7,8,9"));
    QCOMPARE(pacer.stats().releasedPackets, uint64_t{9});
}

// Changing the rate changes the NEXT interval's budget. At 1000 kbps an interval
// earns 125_000 B/s * 5 ms = 625 bytes, so one 2000-byte packet goes out (the
// permitted overshoot) and the credit falls to -1375. Raised to 8000 kbps the next
// interval earns 5000 bytes, which covers that debt and two more packets.
//
// The 12000-byte queue could hold four times the 1000 kbps bound of 6250 bytes, so
// a drop to 1000 kbps would trim it -- that is
// testKbpsDropTrimsTheOverflowedQueueWithNoOutgoing, and it is a separate case on
// purpose. This one stays on the budget: 12000 bytes is still under the 8000 kbps
// bound of 93750, so setKbps has nothing to trim and the counts below are the
// budget's doing alone.
void TestSendPacer::testKbpsChangeTakesEffect() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(8000.0);
    pacer.setEnabled(true);

    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 6; ++marker)
        messages.push_back(payloadPacket(2000, marker));
    pacer.outgoing(messages, transport.callback());

    const auto start = Clock::now();

    // Back to a rate whose bound the queue is still inside: this leaves the rate
    // stored at 8000 and the queue untouched, so what follows is only about the
    // budget the rate buys.
    pacer.setKbps(8000.0);
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{6});
    QCOMPARE(pacer.stats().overflowPackets, uint64_t{0});

    pacer.setKbps(1000.0);
    // The drop trims 12000 bytes down to the 6250-byte bound: the oldest three
    // leave unpaced, which is the repair this case used to lack.
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3"));
    QCOMPARE(pacer.stats().overflowPackets, uint64_t{3});
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{3});

    pacer.drain(start + std::chrono::milliseconds(5));

    // One interval at the new rate is 625 bytes, so one more packet leaves on the
    // permitted overshoot and no more: a pacer still spending the 8000 kbps budget
    // would release all of what is left.
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4"));
    QCOMPARE(pacer.stats().releasedPackets, uint64_t{1});
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{2});

    pacer.setKbps(8000.0);
    pacer.drain(start + std::chrono::milliseconds(10));

    // Raised again, the next interval earns 5000 bytes, which carries the debt from
    // the overshoot and releases the rest of what the trim left behind.
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4,5,6"));
    const auto stats = pacer.stats();
    QCOMPARE(stats.releasedPackets, uint64_t{3});
    QCOMPARE(stats.queuedPackets, uint64_t{0});
    verifyPacketsConserved(stats, 6, "a rate change moves nothing out of the account");
}

// A rate drop must re-trim the queue, even when no further frame ever arrives.
//
// The bound is only enforced when a frame is enqueued, so a queue that was legal
// at the old rate survives a drop untouched: the client supports a mid-session rate
// change (reapplySendPacingRate) and a paused capture calls `outgoing` never, so
// `drain` would spend the backlog at the new, slower rate and hold the OLD bound's
// worth of latency -- about 0.94 s of it at 15 Mbps trimmed to 1 Mbps, against the
// 50 ms the queue bound promises.
//
// The pacer is left at 8000 kbps first because that is what makes the queue legal
// when it arrives; the drop to 1000 kbps then lowers the bound to 6250 bytes under
// 16000 bytes of queue, and the trim has to release the oldest 10000 bytes of it.
// Nothing is ever discarded: the released packets arrive at the transport, in
// order, and every one of the eight is accounted for.
//
// The first drain is what proves the trim happened inside setKbps rather than being
// deferred: at 1000 kbps it earns only 625 bytes of credit, which releases the one
// packet it overshoots on and no more.
void TestSendPacer::testKbpsDropTrimsTheOverflowedQueueWithNoOutgoing() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(8000.0);
    pacer.setEnabled(true);

    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 8; ++marker)
        messages.push_back(payloadPacket(2000, marker));
    pacer.outgoing(messages, transport.callback());

    // 16000 bytes at 8000 kbps is inside the 93750-byte bound, so nothing has been
    // released yet and the drop below is the only thing that can release anything.
    QVERIFY(transport.markers.empty());
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{8});

    pacer.setKbps(1000.0);

    // The bound at 1000 kbps is 6250 bytes, so packets 1..5 have to leave now,
    // unpaced, and count as overflow rather than as paced releases.
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4,5"));
    const auto trimmed = pacer.stats();
    QCOMPARE(trimmed.overflowPackets, uint64_t{5});
    QCOMPARE(trimmed.releasedPackets, uint64_t{0});
    QCOMPARE(trimmed.queuedPackets, uint64_t{3});
    QCOMPARE(trimmed.queuedBytes, uint64_t{6000});

    const auto start = Clock::now();
    pacer.drain(start + std::chrono::milliseconds(5));

    // One interval at the new rate is 625 bytes, so exactly one more packet leaves
    // on the permitted overshoot and the queue empties.
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4,5,6"));
    const auto afterDrain = pacer.stats();
    QCOMPARE(afterDrain.releasedPackets, uint64_t{1});
    QCOMPARE(afterDrain.queuedPackets, uint64_t{2});
    verifyPacketsConserved(afterDrain, 8, "a rate drop trims rather than stranding");
}

// The 1000 kbps floor is a property of the pacer, not of the policy function that
// happens to compute most configurations. A construction path that bypasses
// sendPacingKbps() must not be able to produce an enabled pacer running at 0 B/s:
// the queue bound at zero is zero, so every packet would overflow unpaced while
// sendPacingActive() reported true -- "reports healthy while nothing is paced",
// which is the failure this feature exists to remove.
void TestSendPacer::testConstructorAppliesTheKbpsFloor() {
    const versus::webrtc::SendPacer defaulted;
    QCOMPARE(defaulted.kbps(), static_cast<double>(versus::webrtc::kSendPacingMinBitrateKbps));

    const versus::webrtc::SendPacer explicitZero(0.0);
    QCOMPARE(explicitZero.kbps(), static_cast<double>(versus::webrtc::kSendPacingMinBitrateKbps));

    const versus::webrtc::SendPacer negative(-500.0);
    QCOMPARE(negative.kbps(), static_cast<double>(versus::webrtc::kSendPacingMinBitrateKbps));

    // Above the floor the configured rate is carried through unchanged, so the
    // floor is a floor and not a clamp.
    const versus::webrtc::SendPacer configured(15000.0);
    QCOMPARE(configured.kbps(), 15000.0);
}

// And the same floor on the live-update path, for the same reason.
void TestSendPacer::testSetKbpsAppliesTheKbpsFloor() {
    versus::webrtc::SendPacer pacer(8000.0);
    QCOMPARE(pacer.kbps(), 8000.0);

    pacer.setKbps(0.0);
    QCOMPARE(pacer.kbps(), static_cast<double>(versus::webrtc::kSendPacingMinBitrateKbps));

    pacer.setKbps(-1.0);
    QCOMPARE(pacer.kbps(), static_cast<double>(versus::webrtc::kSendPacingMinBitrateKbps));

    pacer.setKbps(15000.0);
    QCOMPARE(pacer.kbps(), 15000.0);

    // A floored pacer really does pace rather than overflow every packet: ten
    // 1000-byte packets at the floor bound of 6250 bytes leave four unpaced and
    // queue six, exactly as an explicit 1000 kbps pacer does.
    FakeTransport transport;
    pacer.setKbps(0.0);
    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 10; ++marker)
        messages.push_back(payloadPacket(1000, marker));
    pacer.outgoing(messages, transport.callback());

    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4"));
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{6});
}

// The latency bound is now an operator setting, so the one thing that must not
// move is the default. A pacer built with no argument has to overflow at exactly
// the byte the policy constant says, or every existing session's added latency
// changes: ten 1000-byte packets at 1000 kbps (125_000 B/s) leave 6250 bytes =
// 50 ms, so the four oldest go out unpaced and six stay queued -- the same split
// testOverflowIsReleasedUnpacedAndCounted pins.
void TestSendPacer::testDefaultLatencyBoundIsThePolicyDefault() {
    namespace webrtc = versus::webrtc;
    QCOMPARE(webrtc::sendPacingMaxQueuedBytes(125000.0),
             125000.0 * webrtc::kSendPacingMaxQueueSeconds);

    FakeTransport transport;
    versus::webrtc::SendPacer pacer(1000.0);

    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 10; ++marker)
        messages.push_back(payloadPacket(1000, marker));
    pacer.outgoing(messages, transport.callback());

    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4"));
    const auto stats = pacer.stats();
    QCOMPARE(stats.overflowPackets, uint64_t{4});
    QCOMPARE(stats.queuedBytes, uint64_t{6000});
    verifyPacketsConserved(stats, 10, "the default bound is the policy default");
}

// Raising the bound is the operator trading latency for smoothness, and it has to be
// visible in what the queue holds rather than only in a getter.
//
// The burst is chosen so the case can actually fail. Ten packets is only 80 ms of
// backlog at this rate, so a 200 ms bound and an unbounded queue both hold all ten --
// the assertion would pass against a mutant that ignored the argument entirely. At
// 30 packets the burst is 240 ms, which is *over* the 200 ms bound: the contrast is
// then between 200 ms (0 overflowed) and the 50 ms default (24 overflowed), and only
// the real bound produces both numbers.
void TestSendPacer::testRaisedLatencyBoundQueuesMoreBeforeOverflowing() {
    const auto burstOf = [](int count) {
        rtc::message_vector messages;
        for (int marker = 1; marker <= count; ++marker)
            messages.push_back(payloadPacket(1000, static_cast<std::uint8_t>(marker)));
        return messages;
    };

    FakeTransport raisedTransport;
    versus::webrtc::SendPacer raised(1000.0, 200.0);
    auto raisedMessages = burstOf(30);
    raised.outgoing(raisedMessages, raisedTransport.callback());

    // 200 ms at 125_000 B/s is 25_000 bytes; the 30_000-byte burst is over it, so
    // the oldest 5_000 bytes go out unpaced and the rest stay queued.
    QCOMPARE(raisedTransport.sequence(), QStringLiteral("1,2,3,4,5"));
    const auto raisedStats = raised.stats();
    QCOMPARE(raisedStats.overflowPackets, uint64_t{5});
    QCOMPARE(raisedStats.queuedPackets, uint64_t{25});
    verifyPacketsConserved(raisedStats, 30, "a raised bound holds more of the burst");

    // The same burst against the 50 ms default releases far more of it, so the
    // figure above is the configured bound doing work and not an unchecked queue.
    FakeTransport defaultTransport;
    versus::webrtc::SendPacer defaulted(1000.0);
    auto defaultMessages = burstOf(30);
    defaulted.outgoing(defaultMessages, defaultTransport.callback());

    QCOMPARE(defaultTransport.sequence(), QStringLiteral("1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24"));
    const auto defaultStats = defaulted.stats();
    QCOMPARE(defaultStats.overflowPackets, uint64_t{24});
    QCOMPARE(defaultStats.queuedPackets, uint64_t{6});
}

// And lowering it re-trims on the spot, through the same never-drop release: the
// packets that no longer fit leave unpaced now rather than waiting for the next
// frame, and not one of them is discarded.
//
// The bound chosen here is load-bearing. At 1000 kbps the rate is 125_000 B/s, so a
// 10 ms bound is 1250 bytes: trimming 6000 bytes stops with ONE 1000-byte packet
// still queued, because it fits. That is what makes this case able to tell a real
// bound from a mutant that ignores the argument and flushes the queue to zero --
// with a smaller bound (say 5 ms = 625 bytes) both implementations empty the queue
// and the case cannot fail.
void TestSendPacer::testLoweringTheLatencyBoundTrimsImmediately() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(1000.0);
    pacer.setEnabled(true);

    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 10; ++marker)
        messages.push_back(payloadPacket(1000, marker));
    pacer.outgoing(messages, transport.callback());
    // The 50 ms default bound is 6250 bytes, so four packets overflowed unpaced.
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{6});
    QCOMPARE(pacer.stats().overflowPackets, uint64_t{4});

    pacer.setMaxQueueMs(10.0);

    // The five oldest of the six left unpaced, oldest first; the last one fits
    // inside the new bound and stays queued.
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4,5,6,7,8,9"));
    const auto stats = pacer.stats();
    QCOMPARE(stats.queuedPackets, uint64_t{1});
    QCOMPARE(stats.queuedBytes, uint64_t{1000});
    QCOMPARE(stats.overflowPackets, uint64_t{9});
    verifyPacketsConserved(stats, 10, "lowering the bound trims rather than discarding");
}

// A zero or negative bound is "unset", not "hold nothing": the floor in the
// pacer keeps the default, so a caller that passes a value it never validated
// cannot accidentally make every packet overflow.
void TestSendPacer::testNonPositiveLatencyBoundKeepsTheDefault() {
    for (const double bound : {0.0, -5.0}) {
        FakeTransport transport;
        versus::webrtc::SendPacer pacer(1000.0, bound);

        rtc::message_vector messages;
        for (std::uint8_t marker = 1; marker <= 10; ++marker)
            messages.push_back(payloadPacket(1000, marker));
        pacer.outgoing(messages, transport.callback());

        QCOMPARE(transport.sequence(), QStringLiteral("1,2,3,4"));
        QCOMPARE(pacer.stats().queuedBytes, uint64_t{6000});
    }

    // The same on the live-update path.
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(1000.0);
    pacer.setMaxQueueMs(0.0);

    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 10; ++marker)
        messages.push_back(payloadPacket(1000, marker));
    pacer.outgoing(messages, transport.callback());

    QCOMPARE(pacer.stats().queuedBytes, uint64_t{6000});
}

// The library's chain callback is void(message_ptr) and throws away whether the
// transport accepted the packet, so a throwing callback is the only send failure
// the pacer can observe. On the drain path it has to be counted rather than
// swallowed, must not escape -- drain runs on the scheduler's thread once Task 3
// lands, and nothing there could receive it -- and must leave the queue usable.
void TestSendPacer::testSendFailureInDrainIsCountedAndSwallowed() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(8000.0);
    pacer.setEnabled(true);

    rtc::message_callback send = [&transport](rtc::message_ptr message) {
        const auto marker = static_cast<std::uint8_t>((*message)[0]);
        if (marker == 2)
            throw std::runtime_error("transport refused the packet");
        transport.markers.push_back(marker);
        transport.bytes += message->size();
    };

    auto messages = messagesOf({{1000, 1}, {1000, 2}, {1000, 3}});
    pacer.outgoing(messages, send);

    const auto start = Clock::now();
    pacer.drain(start + std::chrono::milliseconds(5));

    const auto stats = pacer.stats();
    QCOMPARE(stats.sendFailures, uint64_t{1});
    QCOMPARE(stats.releasedPackets, uint64_t{3});
    QCOMPARE(stats.queuedPackets, uint64_t{0});
    // Packet 2 threw -- counted as a failure -- but it still left the queue: the
    // pacer releases, it never discards, even when the send fails.
    verifyPacketsConserved(stats, 3, "a throwing release still leaves the queue");
    QCOMPARE(transport.sequence(), QStringLiteral("1,3"));

    auto later = messagesOf({{1000, 4}});
    pacer.outgoing(later, send);
    pacer.drain(start + std::chrono::milliseconds(10));

    QCOMPARE(transport.sequence(), QStringLiteral("1,3,4"));
    QCOMPARE(pacer.stats().releasedPackets, uint64_t{4});
    QCOMPARE(pacer.stats().sendFailures, uint64_t{1});
    verifyPacketsConserved(pacer.stats(), 4, "drain after a failed release");
}

// The overflow release is the one exception: it runs synchronously inside
// `outgoing`, on the app's own thread, and an escaping exception is that thread's
// only transport-failure signal. WebRtcClient::sendVideo discards Track::send's
// bool return, catches the throw and returns false (webrtc_client.cpp:1472-1480);
// the app's caller counts that false in videoSendFailures_ (versus_app.cpp:7047).
// If the pacer swallowed here, a `Track is not open` throw would be invisible with
// pacing on and counted with pacing off -- the same failure reported or not
// depending only on the switch. So it is counted here too, and then rethrown.
//
// At 1000 kbps the queue bound is 6250 bytes, so ten 1000-byte packets overflow
// and the four oldest have to go. Packet 2 throws; the loop keeps going, releases
// packets 3 and 4, and only then does `outgoing` rethrow -- so the packet is out
// of the queue and the queue is back inside its bound when the exception unwinds,
// and the next drain must still release from what is left.
void TestSendPacer::testOverflowSendFailureIsCountedAndRethrows() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(1000.0);
    pacer.setEnabled(true);

    rtc::message_callback send = [&transport](rtc::message_ptr message) {
        const auto marker = static_cast<std::uint8_t>((*message)[0]);
        if (marker == 2)
            throw std::runtime_error("transport refused the packet");
        transport.markers.push_back(marker);
        transport.bytes += message->size();
    };

    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 10; ++marker)
        messages.push_back(payloadPacket(1000, marker));

    bool threw = false;
    try {
        pacer.outgoing(messages, send);
    } catch (const std::exception &) {
        threw = true;
    }

    QVERIFY2(threw, "the overflow release must not swallow the transport's failure");

    const auto overflowed = pacer.stats();
    QCOMPARE(overflowed.sendFailures, uint64_t{1});
    QCOMPARE(overflowed.overflowPackets, uint64_t{4});
    QCOMPARE(overflowed.queuedPackets, uint64_t{6});
    QCOMPARE(overflowed.queuedBytes, uint64_t{6000});
    verifyPacketsConserved(overflowed, 10, "two throwing releases still accounted for");
    QCOMPARE(transport.sequence(), QStringLiteral("1,3,4"));
    QVERIFY(messages.empty());

    // The failed packet left the queue before it threw and the loop still finished,
    // so the drain that follows finds an intact, in-bound queue: at 1000 kbps one
    // interval is 625 bytes, so packet 5 goes out as the permitted overshoot and
    // packet 6 does not.
    const auto start = Clock::now();
    pacer.drain(start + std::chrono::milliseconds(5));

    QCOMPARE(transport.sequence(), QStringLiteral("1,3,4,5"));
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{5});
    QCOMPARE(pacer.stats().sendFailures, uint64_t{1});
    // Four successful sends of 1000 bytes; the refused packet is counted as a
    // packet and a failure but never as bytes.
    QCOMPARE(transport.bytes, uint64_t{4000});
}

// A throwing overflow release has to do two things at once: report the transport
// failure to the app, and leave the queue back inside its latency bound. A rethrow
// from inside the loop does the first and abandons the second -- the loop stops at
// the first throwing send with the queue still above its bound, so on a transport
// that keeps failing every incoming call enqueues more than that one release takes
// out and the queue grows. The bound is the whole safety argument for never
// dropping a packet, so it cannot be traded away for the signal. The loop must
// instead count each failed attempt, remember the first exception, run to
// completion, and rethrow once afterwards.
//
// At 1000 kbps the bound is 125_000 B/s * 50 ms = 6250 bytes, so ten 1000-byte
// packets are 3750 bytes over it and the four oldest have to leave. Markers 2 and
// 4 both throw, which pins the counting as well: two failed attempts, one escaping
// exception.
void TestSendPacer::testOverflowFailureRestoresTheBoundAndCountsEveryAttempt() {
    constexpr std::size_t kPacketBytes = 1000;
    constexpr double kKbps = 1000.0;

    FakeTransport transport;
    versus::webrtc::SendPacer pacer(kKbps);
    pacer.setEnabled(true);

    rtc::message_callback send = [&transport](rtc::message_ptr message) {
        const auto marker = static_cast<std::uint8_t>((*message)[0]);
        if (marker == 2 || marker == 4)
            throw std::runtime_error("transport refused the packet");
        transport.markers.push_back(marker);
        transport.bytes += message->size();
    };

    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 10; ++marker)
        messages.push_back(payloadPacket(kPacketBytes, marker));

    int escaped = 0;
    try {
        pacer.outgoing(messages, send);
    } catch (const std::exception &) {
        ++escaped;
    }

    const auto stats = pacer.stats();
    const double bound = versus::webrtc::sendPacingMaxQueuedBytes(kKbps * 1000.0 / 8.0);

    // The point of this case. A rethrow from inside the loop stops at marker 2 and
    // leaves 8000 bytes / 8 packets queued, both above the 6250-byte bound; the
    // deferred rethrow lets the loop finish and leaves 6000 bytes / 6 packets.
    QVERIFY2(static_cast<double>(stats.queuedBytes) <= bound,
             "the overflow loop must run to completion: a throwing release cannot leave the "
             "queue above its latency bound");
    QVERIFY2(static_cast<double>(stats.queuedPackets) <= static_cast<double>(bound) / kPacketBytes,
             "the overflow loop must run to completion: a throwing release cannot leave the "
             "queue above its latency bound");

    // The app-level signal survives -- and it is one signal per outgoing call, not
    // one per failed packet.
    QCOMPARE(escaped, 1);
    // Every failed attempt is counted, including the ones after the first.
    QCOMPARE(stats.sendFailures, uint64_t{2});
    // Every packet the loop released is counted, including the failed releases.
    QCOMPARE(stats.overflowPackets, uint64_t{4});
    QCOMPARE(stats.queuedPackets, uint64_t{6});
    QCOMPARE(stats.queuedBytes, uint64_t{6000});
    verifyPacketsConserved(stats, 10, "the overflow loop ran to completion");
    QCOMPARE(transport.sequence(), QStringLiteral("1,3"));
    // Bytes, not just markers: the two refused releases are counted as packets but
    // contribute no bytes, so a pacer that credited a refused send with delivery
    // would leave this at 4000.
    QCOMPARE(transport.bytes, uint64_t{2000});
    QVERIFY(messages.empty());
}

// Disabling mid-stream discards the banked credit as well as the queue. Without
// that, a re-enable could spend the pre-disable interval's leftover budget on top
// of the burst the disable release just created.
//
// The discard is only observable when the queue is empty with credit still
// banked, so this drains two 1000-byte packets from a 5000-byte interval --
// emptying the queue with 3000 bytes to spare -- then disables and re-enables and
// drains again at the *same* instant, where zero elapsed time earns nothing. The
// queued packet must wait for the next interval; a pacer that kept the 3000 bytes
// releases it immediately.
void TestSendPacer::testDisableDiscardsBankedCredit() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(8000.0);
    pacer.setEnabled(true);

    auto two = messagesOf({{1000, 1}, {1000, 2}});
    pacer.outgoing(two, transport.callback());

    const auto start = Clock::now();
    pacer.drain(start + std::chrono::milliseconds(5));
    QCOMPARE(transport.sequence(), QStringLiteral("1,2"));
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{0});

    pacer.setEnabled(false);
    pacer.setEnabled(true);

    auto one = messagesOf({{1000, 3}});
    pacer.outgoing(one, transport.callback());
    pacer.drain(start + std::chrono::milliseconds(5));

    QCOMPARE(transport.sequence(), QStringLiteral("1,2"));
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{1});

    pacer.drain(start + std::chrono::milliseconds(10));
    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3"));
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{0});
}

// A pacer starts enabled: its whole contract is pacing, and the owner constructs
// one only when it means to pace. Getting the default wrong would make the pacer
// a no-op handler that Task 4 could wire in and never notice.
void TestSendPacer::testDefaultConstructedPacerIsEnabled() {
    versus::webrtc::SendPacer pacer;
    QVERIFY(pacer.enabled());
}

// How long stop() and the destructor are allowed to take before a test says so
// instead of hanging: ctest's own timeout is minutes long, so a shutdown that
// joins a thread which never wakes would otherwise sit there until the whole
// suite is killed, with no case named. Ten intervals is 250 ms; the bound is a
// non-zero allowance for a slow machine, not a performance claim. It cannot
// rescue a genuinely deadlocked test (nothing runs during the join), but it turns
// an unbounded hang into a named failure whenever shutdown merely overruns.
constexpr qint64 kShutdownBoundMs = 250;

// The scheduler exists for exactly this: a queued packet reaches the transport
// without anyone calling drain by hand. The interval is 2 ms so ten intervals is
// 20 ms, and the wait is generous enough that a correct thread passes on any
// machine while a scheduler that never ticks still fails rather than being
// excused.
//
// The assertion is the observable effect -- the packet left, counted as a paced
// release -- not the timing. Nothing here asserts that a tick happened within an
// interval: drain blocks for the duration of a socket write, so the interval is
// a floor and the test must not turn it into a guarantee.
//
// The quiet window before start() is the other half: construction and add() must
// not tick. A scheduler that started in its constructor would release the packet
// during those 30 ms -- fifteen intervals -- and the first assertion below fails.
void TestSendPacer::testSchedulerDrainsRegisteredPacers() {
    FakeTransport transport;
    auto pacer = std::make_shared<versus::webrtc::SendPacer>(8000.0);
    pacer->setEnabled(true);

    auto messages = messagesOf({{1000, 1}});
    pacer->outgoing(messages, transport.callback());
    QCOMPARE(pacer->stats().queuedPackets, uint64_t{1});

    versus::webrtc::PacerScheduler scheduler(std::chrono::milliseconds(2));
    scheduler.add(pacer);
    QCOMPARE(scheduler.pacerCount(), std::size_t{1});

    // Not started yet: nothing may have moved.
    QTest::qWait(30);
    QVERIFY(transport.markers.empty());
    QCOMPARE(pacer->stats().releasedPackets, uint64_t{0});
    QCOMPARE(pacer->stats().queuedPackets, uint64_t{1});

    scheduler.start();  // idempotent: called more than once on purpose
    scheduler.start();

    QTRY_COMPARE_WITH_TIMEOUT(transport.sequence(), QStringLiteral("1"), 200);
    QTRY_COMPARE_WITH_TIMEOUT(pacer->stats().releasedPackets, uint64_t{1}, 200);
    QCOMPARE(pacer->stats().queuedPackets, uint64_t{0});

    QElapsedTimer shutdown;
    shutdown.start();
    scheduler.stop();
    QVERIFY2(shutdown.elapsed() < kShutdownBoundMs,
             "stop() did not return promptly: the tick thread was not joined");
}

// stop() has to be safe to call twice, safe before start(), and safe while the
// thread is blocked in its wait -- and it has to end the thread's work rather
// than let it take one last tick.
//
// The pacer is queued *after* the thread has had time to enter its wait, so the
// stop signal is what wakes it. A scheduler that drains once on its way out --
// treating stop() as "drain now" rather than "shut down" -- releases the packet
// there, and the count below catches it.
//
// The interval here is 500 ms, not the 5 ms used elsewhere, and that is
// load-bearing. sendPacingAllowsSend deliberately ignores packet size and needs
// only credit > 0 (pacing_policy.h:80-82), so any tick that lands between add()
// and stop() releases this packet: at 1000 kbps a 5 ms interval earns 625 bytes
// and the packet still goes out on the permitted overshoot. The window between
// add() and stop() is microseconds, but a preempted test thread can stretch it
// past a 5 ms deadline and turn this case red against a correct scheduler. At
// 500 ms the parked wait cannot expire inside that window, so the only way the
// packet leaves is a drain after the stop signal -- the mutant this case exists
// to kill, which at ~20 ms elapsed still earns credit and still fails the count
// below.
//
// The arithmetic, so it can be checked rather than trusted: the cap is
// `intervalSeconds * bytesPerSecond` (pacing_policy.h:98) and this scheduler was
// built with a 500 ms interval, so at 1000 kbps = 125_000 B/s the cap is
// 0.5 * 125_000 = 62_500 B. Twenty milliseconds earns ~2_500 B, far under it. The
// 625 B figure belongs to the 5 ms kSendPacingInterval used elsewhere, which this
// drain does not use; a reader who assumed the default interval here would get the
// credit wrong by a factor of a hundred.
void TestSendPacer::testStopIsIdempotentAndJoins() {
    // The first half is about stop() on a scheduler whose thread this test cannot
    // see: a scheduler whose start() does nothing and whose stop() returns at once
    // satisfies every assertion here, so the shutdown bound below proves no join on
    // its own. What it does prove is worth having -- it turns an unbounded hang into
    // a named failure -- but the join is pinned by the second half, where a packet
    // is queued and the thread has to be alive to be stopped.
    versus::webrtc::PacerScheduler scheduler(std::chrono::milliseconds(5));

    scheduler.stop();  // before start()
    scheduler.start();
    QTest::qWait(20);  // long enough for the thread to enter its wait
    scheduler.stop();
    scheduler.stop();
    QElapsedTimer shutdown;
    shutdown.start();
    scheduler.stop();  // after the first stop, repeatedly
    QVERIFY2(shutdown.elapsed() < kShutdownBoundMs,
             "a repeated stop() did not return promptly: a stop that needed to join took too long");

    // Now with a live pacer whose packet must survive the stop. The interval is
    // long (see the comment above): the wait parked at start() must not be able
    // to expire before stop() is called.
    versus::webrtc::PacerScheduler running(std::chrono::milliseconds(500));
    FakeTransport transport;
    auto pacer = std::make_shared<versus::webrtc::SendPacer>(1000.0);
    pacer->setEnabled(true);

    running.start();
    QTest::qWait(20);  // the thread is blocked in wait_until by now

    auto messages = messagesOf({{2000, 1}});
    pacer->outgoing(messages, transport.callback());
    running.add(pacer);
    running.stop();  // this is what wakes the thread; it must not drain

    const auto stopped = pacer->stats();
    QCOMPARE(stopped.releasedPackets, uint64_t{0});
    QCOMPARE(stopped.queuedPackets, uint64_t{1});

    // stop() joined the thread, so a further wait must change nothing. The window
    // has to be longer than the parked interval to have teeth: the mutant this
    // catches is a scheduler that never joined and keeps ticking, and a 500 ms tick
    // cannot fire inside a window shorter than 500 ms. Two intervals plus a margin
    // means a surviving thread gets two chances to release the packet, so the counts
    // below can only stay put if the thread really is gone.
    QTest::qWait(1100);

    const auto settled = pacer->stats();
    QCOMPARE(settled.releasedPackets, uint64_t{0});
    QCOMPARE(settled.queuedPackets, uint64_t{1});
    QVERIFY(transport.markers.empty());
}

// remove() has to take the pacer out of the rotation. Registration happens
// first, then removal, then start(): the case covers removal from an idle
// scheduler, and the wait afterwards is several intervals long, so if remove()
// missed the entry the thread would drain the packet inside that window.
//
// It does not cover remove() racing a live tick. remove() returns while a tick
// that already snapshotted the pacer can still be inside drain() -- the header
// says so -- so this case cannot claim that ordering.
void TestSendPacer::testRemovedPacerIsNoLongerDrained() {
    versus::webrtc::PacerScheduler scheduler(std::chrono::milliseconds(2));
    FakeTransport transport;
    auto pacer = std::make_shared<versus::webrtc::SendPacer>(8000.0);
    pacer->setEnabled(true);

    auto messages = messagesOf({{1000, 1}});
    pacer->outgoing(messages, transport.callback());

    scheduler.add(pacer);
    scheduler.remove(pacer.get());
    QCOMPARE(scheduler.pacerCount(), std::size_t{0});

    scheduler.start();
    QTest::qWait(50);
    scheduler.stop();

    const auto stats = pacer->stats();
    QCOMPARE(stats.releasedPackets, uint64_t{0});
    QCOMPARE(stats.queuedPackets, uint64_t{1});
    QVERIFY(transport.markers.empty());

    // remove() of something that was never registered is a no-op.
    scheduler.remove(pacer.get());
    QCOMPARE(scheduler.pacerCount(), std::size_t{0});
}

// Destroying the scheduler must join its thread, and it must do so with a
// non-empty queue: the destructor has to interrupt a thread that would otherwise
// keep draining. "Did not hang" is "this test finished"; "did not keep draining"
// is the unchanged queue and the empty transport after the scope closed, which
// would be non-empty if the thread outlived the object.
//
// A non-empty queue at the destructor is NOT automatic, and getting it wrong makes
// the whole case vacuous: a tick credits up to one `kSendPacingInterval` of bytes, so
// at a high rate a single tick releases the entire backlog and the destructor then
// runs against an empty queue -- where "nothing drained afterwards" cannot fail,
// because there is nothing left to drain. The rate here is therefore the floor
// (125 kB/s, so 625 B per 5 ms credit cap -- less than one 1000-byte packet) and the
// tick interval is 20 ms: one tick can release at most one packet, and the bounded
// backlog only empties after several ticks. The explicit non-empty assertion below is
// what keeps this from silently regressing to the vacuous version.
void TestSendPacer::testDestructorWithQueuedPacketsDoesNotHang() {
    FakeTransport transport;
    auto pacer = std::make_shared<versus::webrtc::SendPacer>(1000.0);
    pacer->setEnabled(true);

    // Seven 1000-byte packets at the floor rate: the bound is 6250 B, so one is
    // released immediately as overflow and six stay queued.
    auto messages = messagesOf({{1000, 1}, {1000, 2}, {1000, 3}, {1000, 4},
                                {1000, 5}, {1000, 6}, {1000, 7}});
    pacer->outgoing(messages, transport.callback());
    verifyPacketsConserved(pacer->stats(), 7, "seven packets handed over");

    QElapsedTimer shutdown;
    shutdown.start();
    {
        versus::webrtc::PacerScheduler scheduler(std::chrono::milliseconds(20));
        scheduler.add(pacer);
        scheduler.start();

        // The thread really is running before the destructor: this returns once a tick
        // has released something. Without it the bound below would pass on a scheduler
        // whose start() never created a thread at all, and the assertion would be about
        // nothing.
        QVERIFY2(QTest::qWaitFor([&pacer] { return pacer->stats().releasedPackets > 0; }, 500),
                 "the destructor case never got a live tick, so it proves no join");

        // The case is only about teardown if there is still something to strand. One
        // tick spends 625 B of credit against 1000-byte packets, so five of the six
        // remain. This is the assertion that fails if a change lets a single tick empty
        // the backlog -- and it is what makes the checks after the scope meaningful
        // rather than vacuous.
        QVERIFY2(pacer->stats().queuedPackets > 0,
                 "the destructor case has an empty queue, so it proves nothing about teardown");

        // Measured across the destructor only: the liveness wait above is the test's
        // own and must not be charged to shutdown.
        shutdown.restart();
    }  // destructor runs here, with the queue non-empty
    const auto destroyMs = shutdown.elapsed();
    QVERIFY2(destroyMs < kShutdownBoundMs,
             "the destructor did not join its thread promptly with a non-empty queue");

    const auto stats = pacer->stats();
    verifyPacketsConserved(stats, 7, "destructor with a queued backlog");

    // Nothing may still be draining. A packet released after the destructor returned
    // would land in the transport during this window, and the window spans three tick
    // intervals so a thread that survived the destructor gets several chances to do it.
    // `releasedPackets` moving is the signal; the conservation sum alone cannot show
    // it, because it is invariant under a release.
    const auto markersAtDestroy = transport.markers.size();
    const auto releasedAtDestroy = pacer->stats().releasedPackets;
    QTest::qWait(60);

    const auto after = pacer->stats();
    QCOMPARE(transport.markers.size(), markersAtDestroy);
    QCOMPARE(after.releasedPackets, releasedAtDestroy);
    verifyPacketsConserved(after, 7, "nothing drained after the destructor returned");
}

// A pacer destroyed while registered must not be drained: the registry holds a
// weak_ptr, so the entry expires with the pacer and the tick has nothing to call.
//
// This case makes the lifetime property observable rather than argued. It keeps a
// weak_ptr observer on the pacer, lets several ticks run while the pacer is still
// alive (30 ms against a 2 ms interval), and only then lets the pacer die. The
// observer is the witness: a scheduler that captures a strong reference in its
// tick -- a static cache, an owning registry -- keeps the pacer alive past the
// pacer's scope and the expiry check below fails.
//
// Nothing is queued on purpose. A packet would make the drain's side effects the
// subject and would collapse the pacer's lifetime to the sub-microsecond window
// between add() and the end of the scope, which is far too short for a tick to
// capture anything: that is why the earlier version of this case survived a
// strong-reference mutant.
void TestSendPacer::testSchedulerDoesNotKeepDestroyedPacersAlive() {
    versus::webrtc::PacerScheduler scheduler(std::chrono::milliseconds(2));
    scheduler.start();

    std::weak_ptr<versus::webrtc::SendPacer> observer;
    {
        auto pacer = std::make_shared<versus::webrtc::SendPacer>(8000.0);
        pacer->setEnabled(true);
        observer = pacer;

        scheduler.add(pacer);
        QCOMPARE(scheduler.pacerCount(), std::size_t{1});

        // Several ticks run while the pacer is alive. Under a scheduler that
        // captures a strong reference in the tick, this is the window in which it
        // does so.
        QTest::qWait(30);
    }  // the strongest reference the test itself holds dies here

    // QTRY, not QVERIFY: an in-flight snapshot legitimately holds one strong
    // reference for the duration of one tick, and that must not read as a leak.
    QTRY_VERIFY_WITH_TIMEOUT(observer.expired(), 200);
    QCOMPARE(scheduler.pacerCount(), std::size_t{0});

    scheduler.stop();
}

// Nothing registered, nothing to drain, nothing to go wrong: start and stop still
// have to be safe and must not spin up work that outlives them.
//
// `pacerCount() == 0` against an empty registry cannot show that by itself -- an
// implementation whose start() and stop() never touch a thread passes it just as
// well, which is what the second half is for. A registered pacer is added and the
// same start/stop pair has to make it tick; that is the evidence the empty case
// cannot provide, and it is what "start and stop are safe here" rests on.
void TestSendPacer::testSchedulerWithNoPacersIsClean() {
    versus::webrtc::PacerScheduler scheduler(std::chrono::milliseconds(2));
    QCOMPARE(scheduler.pacerCount(), std::size_t{0});

    scheduler.start();
    QTest::qWait(20);
    QCOMPARE(scheduler.pacerCount(), std::size_t{0});

    scheduler.stop();
    scheduler.stop();
    QCOMPARE(scheduler.pacerCount(), std::size_t{0});

    // Same safety with something registered: start() has to make the thread tick,
    // or "clean" above was clean because nothing ever ran.
    FakeTransport transport;
    auto pacer = std::make_shared<versus::webrtc::SendPacer>(8000.0);
    pacer->setEnabled(true);
    auto messages = messagesOf({{1000, 1}});
    pacer->outgoing(messages, transport.callback());

    scheduler.add(pacer);
    QCOMPARE(scheduler.pacerCount(), std::size_t{1});
    scheduler.start();
    QVERIFY2(QTest::qWaitFor([&transport] { return !transport.markers.empty(); }, 500),
             "start() with a registered pacer never ticked, so the empty-registry case proves nothing");
    scheduler.stop();
    QCOMPARE(scheduler.pacerCount(), std::size_t{1});
}

// One shared timer drains every viewer's pacer. The starting peer has to rotate
// each tick (so no viewer is always last) without blocking on wall-clock sleeps
// inside `drainTick(now)`. The order is asserted exactly: tick 1 starts at pacer
// 0, tick 2 at pacer 1, tick 3 releases nothing (credit is in debt), tick 4
// wraps back to pacer 0.
//
// The credit arithmetic at 1000 kbps: one 5 ms interval earns 625 bytes and one
// 1000-byte packet leaves on the permitted overshoot, so each pacer releases one
// packet on a tick, is in debt for one tick (no release), and recovers after --
// giving 1, 11, 21 in tick 1; 12, 22, 2 in tick 2; and 3, 13, 23 in tick 4.
// Synthetic future timestamps verify both exact credit math and that `drainTick`
// never sleeps until `now`.
void TestSendPacer::testMultiPacerTickRotatesFairly() {
    FakeTransport transport;
    std::vector<std::shared_ptr<versus::webrtc::SendPacer>> pacers;
    for (int i = 0; i < 3; ++i) {
        auto pacer = std::make_shared<versus::webrtc::SendPacer>(1000.0);
        pacer->setEnabled(true);
        rtc::message_vector messages;
        for (int j = 1; j <= 3; ++j)
            messages.push_back(payloadPacket(1000, static_cast<std::uint8_t>(i * 10 + j)));
        pacer->outgoing(messages, transport.callback());
        QCOMPARE(pacer->stats().queuedPackets, uint64_t{3});
        pacers.push_back(pacer);
    }

    versus::webrtc::PacerScheduler scheduler(std::chrono::milliseconds(5));
    for (const auto &pacer : pacers) scheduler.add(pacer);
    QCOMPARE(scheduler.pacerCount(), std::size_t{3});

    const auto wallStart = Clock::now();
    const auto base = wallStart + std::chrono::seconds(1);
    for (int tick = 1; tick <= 4; ++tick) {
        // Exact 5 ms steps from a future base keep credit arithmetic deterministic
        // and prove drainTick(now) does not sleep on wall time.
        const auto now = base + std::chrono::milliseconds(5 * tick);
        scheduler.drainTick(now);
    }
    const auto wallElapsed = Clock::now() - wallStart;
    QVERIFY2(wallElapsed < std::chrono::milliseconds(200),
             "drainTick blocked on synthetic timestamps");

    QCOMPARE(transport.sequence(),
             QStringLiteral("1,11,21,12,22,2,3,13,23"));
    for (const auto &pacer : pacers) {
        QCOMPARE(pacer->stats().queuedPackets, uint64_t{0});
        QCOMPARE(pacer->stats().releasedPackets, uint64_t{3});
        verifyPacketsConserved(pacer->stats(), 3, "multi-pacer tick released all three");
    }
}

// Expired and removed peers must leave no hole in the rotation: a tick after
// removal drains only the live pacer, prunes the expired registration, and a
// tick with nothing live is a safe no-op.
void TestSendPacer::testMultiPacerTickPrunesExpiredAndRemovedPacers() {
    FakeTransport transport;
    auto live = std::make_shared<versus::webrtc::SendPacer>(8000.0);
    live->setEnabled(true);
    auto removed = std::make_shared<versus::webrtc::SendPacer>(8000.0);
    auto expired = std::make_shared<versus::webrtc::SendPacer>(8000.0);
    for (const auto &pacer : {live, removed, expired}) {
        auto messages = messagesOf({{1000, 7}});
        pacer->outgoing(messages, transport.callback());
    }

    versus::webrtc::PacerScheduler scheduler(std::chrono::milliseconds(5));
    scheduler.add(live);
    scheduler.add(removed);
    scheduler.add(expired);
    QCOMPARE(scheduler.pacerCount(), std::size_t{3});

    scheduler.remove(removed.get());
    QCOMPARE(scheduler.pacerCount(), std::size_t{2});
    expired.reset();  // weak registration expires without remove()
    QCOMPARE(scheduler.pacerCount(), std::size_t{1});

    QTest::qWait(6);
    scheduler.drainTick(Clock::now());
    QCOMPARE(scheduler.pacerCount(), std::size_t{1});
    QCOMPARE(live->stats().releasedPackets, uint64_t{1});
    QCOMPARE(live->stats().queuedPackets, uint64_t{0});
    QCOMPARE(transport.sequence(), QStringLiteral("7"));

    scheduler.remove(live.get());
    QCOMPARE(scheduler.pacerCount(), std::size_t{0});
    scheduler.drainTick(Clock::now());
}

QTEST_MAIN(TestSendPacer)
#include "test_send_pacer.moc"

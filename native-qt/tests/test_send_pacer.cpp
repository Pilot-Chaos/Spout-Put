#include <QtTest/QtTest>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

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
    void testSendFailureInDrainIsCountedAndSwallowed();
    void testOverflowSendFailureIsCountedAndRethrows();
    void testDisableDiscardsBankedCredit();
    void testDefaultConstructedPacerIsEnabled();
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
    QCOMPARE(stats.droppedPackets, uint64_t{0});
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
    QCOMPARE(stats.droppedPackets, uint64_t{0});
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
    QCOMPARE(stats.droppedPackets, uint64_t{0});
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
    QCOMPARE(stats.droppedPackets, uint64_t{0});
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

// Changing the rate changes the next interval's budget; it must not release
// anything by itself, even when the queued bytes now exceed the new rate's queue
// bound. At 1000 kbps an interval earns 125_000 B/s * 5 ms = 625 bytes, so one
// 2000-byte packet goes out (the permitted overshoot) and the credit falls to
// -1375. Raised to 8000 kbps the next interval earns 5000 bytes, which covers
// that debt and two more packets.
void TestSendPacer::testKbpsChangeTakesEffect() {
    FakeTransport transport;
    versus::webrtc::SendPacer pacer(8000.0);
    pacer.setEnabled(true);

    rtc::message_vector messages;
    for (std::uint8_t marker = 1; marker <= 6; ++marker)
        messages.push_back(payloadPacket(2000, marker));
    pacer.outgoing(messages, transport.callback());

    const auto start = Clock::now();
    pacer.setKbps(1000.0);
    pacer.drain(start + std::chrono::milliseconds(5));

    QCOMPARE(transport.sequence(), QStringLiteral("1"));
    QCOMPARE(pacer.stats().releasedPackets, uint64_t{1});
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{5});

    pacer.setKbps(8000.0);
    pacer.drain(start + std::chrono::milliseconds(10));

    QCOMPARE(transport.sequence(), QStringLiteral("1,2,3"));
    const auto stats = pacer.stats();
    QCOMPARE(stats.releasedPackets, uint64_t{3});
    QCOMPARE(stats.queuedPackets, uint64_t{3});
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
    QCOMPARE(stats.droppedPackets, uint64_t{0});
    QCOMPARE(transport.sequence(), QStringLiteral("1,3"));

    auto later = messagesOf({{1000, 4}});
    pacer.outgoing(later, send);
    pacer.drain(start + std::chrono::milliseconds(10));

    QCOMPARE(transport.sequence(), QStringLiteral("1,3,4"));
    QCOMPARE(pacer.stats().releasedPackets, uint64_t{4});
    QCOMPARE(pacer.stats().sendFailures, uint64_t{1});
}

// The overflow release is the one exception: it runs synchronously inside
// `outgoing`, on the app's own thread, and an escaping exception is that thread's
// only transport-failure signal. WebRtcClient::sendVideo ignores Track::send's
// bool return and returns false only from its catch
// (webrtc_client.cpp:1475-1480), which is what increments videoSendFailures_. If
// the pacer swallowed here, a `Track is not open` throw would be invisible with
// pacing on and counted with pacing off -- the same failure reported or not
// depending only on the switch. So it is counted here too, and then rethrown.
//
// At 1000 kbps the queue bound is 6250 bytes, so ten 1000-byte packets overflow:
// packet 1 goes out, packet 2 throws, and the throw ends `outgoing`. The packet
// is already out of the queue, so the remaining state is consistent, and the next
// drain must still release from it.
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
    QCOMPARE(overflowed.overflowPackets, uint64_t{2});
    QCOMPARE(overflowed.queuedPackets, uint64_t{8});
    QCOMPARE(overflowed.queuedBytes, uint64_t{8000});
    QCOMPARE(overflowed.droppedPackets, uint64_t{0});
    QCOMPARE(transport.sequence(), QStringLiteral("1"));
    QVERIFY(messages.empty());

    // The failed packet left the queue before it threw, so the drain that follows
    // finds an intact queue: at 1000 kbps one interval is 625 bytes, so packet 3
    // goes out as the permitted overshoot and packet 4 does not.
    const auto start = Clock::now();
    pacer.drain(start + std::chrono::milliseconds(5));

    QCOMPARE(transport.sequence(), QStringLiteral("1,3"));
    QCOMPARE(pacer.stats().queuedPackets, uint64_t{7});
    QCOMPARE(pacer.stats().sendFailures, uint64_t{1});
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

QTEST_MAIN(TestSendPacer)
#include "test_send_pacer.moc"

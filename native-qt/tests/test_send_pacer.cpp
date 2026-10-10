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
    void testOverflowFailureRestoresTheBoundAndCountsEveryAttempt();
    void testDisableDiscardsBankedCredit();
    void testDefaultConstructedPacerIsEnabled();
    void testSchedulerDrainsRegisteredPacers();
    void testStopIsIdempotentAndJoins();
    void testRemovedPacerIsNoLongerDrained();
    void testDestructorWithQueuedPacketsDoesNotHang();
    void testSchedulerDoesNotKeepDestroyedPacersAlive();
    void testSchedulerWithNoPacersIsClean();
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
    QCOMPARE(overflowed.droppedPackets, uint64_t{0});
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
    QCOMPARE(stats.droppedPackets, uint64_t{0});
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
// to kill, which at ~20 ms elapsed still earns 2500 bytes of credit and still
// fails the count below.
void TestSendPacer::testStopIsIdempotentAndJoins() {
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
             "a repeated stop() did not return promptly: the tick thread was not joined");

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

    // stop() joined the thread, so a further wait must change nothing. A mutant
    // that kept ticking (or never joined) would release the packet in this
    // window; the wait is a settling window, not the interval.
    QTest::qWait(50);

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
void TestSendPacer::testDestructorWithQueuedPacketsDoesNotHang() {
    FakeTransport transport;
    auto pacer = std::make_shared<versus::webrtc::SendPacer>(8000.0);
    pacer->setEnabled(true);

    auto messages = messagesOf({{1000, 1}, {1000, 2}});
    pacer->outgoing(messages, transport.callback());
    QCOMPARE(pacer->stats().queuedPackets, uint64_t{2});

    QElapsedTimer shutdown;
    shutdown.start();
    {
        versus::webrtc::PacerScheduler scheduler(std::chrono::milliseconds(2));
        scheduler.add(pacer);
        scheduler.start();
    }  // destructor runs here, with the queue non-empty
    const auto destroyMs = shutdown.elapsed();
    QVERIFY2(destroyMs < kShutdownBoundMs,
             "the destructor did not join its thread promptly with a non-empty queue");

    const auto stats = pacer->stats();
    QCOMPARE(stats.droppedPackets, uint64_t{0});
    QCOMPARE(stats.queuedPackets + stats.releasedPackets + stats.overflowPackets, uint64_t{2});

    // Nothing may still be draining. Any packet the thread released after the
    // destructor returned would land in the transport during this window.
    QTest::qWait(30);
    QCOMPARE(pacer->stats().queuedPackets + pacer->stats().releasedPackets +
                 pacer->stats().overflowPackets,
             uint64_t{2});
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
void TestSendPacer::testSchedulerWithNoPacersIsClean() {
    versus::webrtc::PacerScheduler scheduler(std::chrono::milliseconds(2));
    QCOMPARE(scheduler.pacerCount(), std::size_t{0});

    scheduler.start();
    QTest::qWait(20);
    QCOMPARE(scheduler.pacerCount(), std::size_t{0});

    scheduler.stop();
    scheduler.stop();
    QCOMPARE(scheduler.pacerCount(), std::size_t{0});
}

QTEST_MAIN(TestSendPacer)
#include "test_send_pacer.moc"

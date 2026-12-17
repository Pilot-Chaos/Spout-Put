#include <QtTest/QtTest>

#include <rtc/rtp.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

#include "versus/receiver/receive_media_pipeline.h"
#include "versus/receiver/rtp_reorder.h"

using versus::receiver::AccessUnit;
using versus::receiver::parseRtpPacket;
using versus::receiver::ReceiveCodec;
using versus::receiver::ReceiveMediaPipeline;
using versus::receiver::RtpFrame;
using versus::receiver::RtpPacket;
using versus::receiver::RtpReorderBuffer;

namespace {

constexpr std::uint32_t kSsrc = 0x11223344u;
constexpr std::uint8_t kH264PayloadType = 96;
constexpr std::uint8_t kH264RtxPayloadType = 98;
constexpr std::uint8_t kH265PayloadType = 97;

// Minimal RTP header plus payload: V=2, no CSRC, no extension, no padding.
std::vector<std::uint8_t> makeRtp(std::uint16_t sequenceNumber, std::uint32_t timestamp,
                                  bool marker, std::uint8_t payloadType,
                                  const std::vector<std::uint8_t> &payload,
                                  std::uint32_t ssrc = kSsrc)
{
    std::vector<std::uint8_t> packet(12 + payload.size());
    packet[0] = 0x80;
    packet[1] = static_cast<std::uint8_t>((marker ? 0x80 : 0x00) | (payloadType & 0x7F));
    packet[2] = static_cast<std::uint8_t>(sequenceNumber >> 8);
    packet[3] = static_cast<std::uint8_t>(sequenceNumber & 0xFF);
    packet[4] = static_cast<std::uint8_t>(timestamp >> 24);
    packet[5] = static_cast<std::uint8_t>(timestamp >> 16);
    packet[6] = static_cast<std::uint8_t>(timestamp >> 8);
    packet[7] = static_cast<std::uint8_t>(timestamp & 0xFF);
    packet[8] = static_cast<std::uint8_t>(ssrc >> 24);
    packet[9] = static_cast<std::uint8_t>(ssrc >> 16);
    packet[10] = static_cast<std::uint8_t>(ssrc >> 8);
    packet[11] = static_cast<std::uint8_t>(ssrc & 0xFF);
    std::copy(payload.begin(), payload.end(), packet.begin() + 12);
    return packet;
}

// Same header with the P bit set and a trailing padding run whose last byte is its own length.
std::vector<std::uint8_t> makePaddedRtp(std::uint16_t sequenceNumber, std::uint32_t timestamp,
                                        bool marker, std::uint8_t payloadType,
                                        const std::vector<std::uint8_t> &payload,
                                        std::uint8_t paddingBytes, std::uint32_t ssrc = kSsrc)
{
    std::vector<std::uint8_t> packet = makeRtp(sequenceNumber, timestamp, marker, payloadType,
                                               payload, ssrc);
    packet[0] = static_cast<std::uint8_t>(packet[0] | 0x20);
    packet.insert(packet.end(), paddingBytes, 0x00);
    packet.back() = paddingBytes;
    return packet;
}

RtpPacket fromBytes(const std::vector<std::uint8_t> &bytes, std::int64_t arrivalMs = 0)
{
    auto parsed = parseRtpPacket(bytes.data(), bytes.size(), arrivalMs);
    if (!parsed) {
        throw std::runtime_error("test RTP bytes did not parse");
    }
    return *parsed;
}

RtpPacket packet(std::uint16_t sequenceNumber, std::uint32_t timestamp, bool marker,
                 const std::vector<std::uint8_t> &payload = {0x41, 0x9A},
                 std::uint8_t payloadType = kH264PayloadType, std::int64_t arrivalMs = 0)
{
    const std::vector<std::uint8_t> bytes =
        makeRtp(sequenceNumber, timestamp, marker, payloadType, payload);
    auto parsed = parseRtpPacket(bytes.data(), bytes.size(), arrivalMs);
    if (!parsed) {
        throw std::runtime_error("test RTP packet did not parse");
    }
    return *parsed;
}

// RTX (RFC 4588) packet: the original sequence number is the first two payload bytes.
RtpPacket rtxPacket(std::uint16_t rtxSequenceNumber, std::uint32_t timestamp, bool marker,
                    std::uint16_t originalSequenceNumber,
                    const std::vector<std::uint8_t> &originalPayload, std::uint32_t ssrc = kSsrc,
                    std::int64_t arrivalMs = 0)
{
    std::vector<std::uint8_t> payload{static_cast<std::uint8_t>(originalSequenceNumber >> 8),
                                      static_cast<std::uint8_t>(originalSequenceNumber & 0xFF)};
    payload.insert(payload.end(), originalPayload.begin(), originalPayload.end());
    const std::vector<std::uint8_t> bytes = makeRtp(rtxSequenceNumber, timestamp, marker,
                                                   kH264RtxPayloadType, payload, ssrc);
    auto parsed = parseRtpPacket(bytes.data(), bytes.size(), arrivalMs);
    if (!parsed) {
        throw std::runtime_error("test RTX packet did not parse");
    }
    return *parsed;
}

std::vector<std::uint16_t> sequencesOf(const RtpFrame &frame)
{
    std::vector<std::uint16_t> result;
    for (const RtpPacket &packet : frame.packets) {
        result.push_back(packet.sequenceNumber);
    }
    return result;
}

// H.264 single NAL unit, type 5 (IDR slice) or 1 (non-IDR slice).
std::vector<std::uint8_t> h264Nal(std::uint8_t nalType, std::size_t bodyBytes = 4)
{
    std::vector<std::uint8_t> nal{nalType};
    nal.resize(1 + bodyBytes, 0x00);
    return nal;
}

// H.264 FU-A fragment of one NAL unit: FU indicator + FU header + body. The indicator carries the
// NRI bits a real IDR has (0x60), so the reassembled header is 0x65.
std::vector<std::uint8_t> h264FuA(std::uint8_t nalType, bool start, bool end,
                                  const std::vector<std::uint8_t> &body)
{
    const std::uint8_t indicator = static_cast<std::uint8_t>(28 | 0x60);
    std::uint8_t header = static_cast<std::uint8_t>(nalType & 0x1F);
    if (start) {
        header = static_cast<std::uint8_t>(header | 0x80);
    }
    if (end) {
        header = static_cast<std::uint8_t>(header | 0x40);
    }
    std::vector<std::uint8_t> payload{indicator, header};
    payload.insert(payload.end(), body.begin(), body.end());
    return payload;
}

// H.265 single NAL unit with a two-byte NAL header; type 19 is IDR_W_RADL.
std::vector<std::uint8_t> h265Nal(std::uint8_t nalType, std::size_t bodyBytes = 4)
{
    std::vector<std::uint8_t> nal{static_cast<std::uint8_t>(nalType << 1), 0x01};
    nal.resize(2 + bodyBytes, 0x00);
    return nal;
}

}  // namespace

class TestRtpReorder : public QObject {
    Q_OBJECT

  private slots:
    void parseReadsHeaderFields();
    void restoredRtxCounterCountsOnlyAcceptedPackets();
    void parseRtpPacketRecordsThePayloadOffsetAndPadding();
    void parseRejectsShortPacket();

    void reordersPacketsWithinTheBuffer();
    void splitsFramesOnMarkerBit();
    void dropsLatePacketAfterExpiry();
    void countsDuplicateSequenceNumbers();
    void appliesBufferMsChange();
    void zeroBufferWaitsForTheMarkerOfTheSameFrame();
    void zeroBufferStillExpiresWhenANewerFrameArrives();

    void reportsNackForGap();
    void clearsNackWhenPacketArrives();
    void restoresOriginalSequenceFromRtx();
    void requestsKeyframeOnFirstPacket();
    void requestsKeyframeAfterLoss();

    void pipelineEmitsH264AccessUnit();
    void pipelineEmitsH265AccessUnit();
    void pipelineAssemblesH264Fragments();
    void pipelineBoundsItsOutputQueue();
    void pipelineSendsNackAndPliFeedback();

    // Repair round 2: wrap-around, NACK field grouping, PLI pacing, media SSRC, dropped frames,
    // unmapped RTX, cross-thread use and the buffer counters the worker reports.
    void wrapsSequenceNumbersAcrossTheSixteenBitBoundary();
    void dropsLatePacketAfterTheWrap();
    void groupsConsecutiveGapsIntoOneNackField();
    void pipelineEncodesConsecutiveGapsAsOneNackField();
    void pacesKeyframeRequests();
    void reportsMediaSsrcNotRtxSsrc();
    void pipelineDropsIncompleteFrameAndRequestsKeyframe();
    void emitsWholeAccessUnitsAcrossThreads();
    void exposesBufferCounters();

    // Foundation review: frame completeness (B4), depacketizer recovery (B6), RTX filtering (H1),
    // timestamp/sequence robustness (H2) and feedback sender safety (H3).
    void holdsFrameWithLeadingGapUntilTheMissingPacketArrives();
    void expiresFrameWithLeadingLossAsIncomplete();
    void pipelineRecoversFromMalformedH264Stap();
    void pipelineRecoversFromTruncatedH265Nal();
    void dropsEmptyRtxKeepalive();
    void dropsPaddingOnlyRtxProbe();
    void dropsRtxWhenNoMappingIsKnown();
    void unwrapsTimestampsAcrossThe32BitBoundary();
    void handlesSequenceNumbersNearZero();
    void capsNacksForAHugeGap();
    void resetClearsReadyFrames();
    void skipsFeedbackBeforeMediaSsrc();
    void retainsFeedbackUntilTheMediaSsrcIsKnown();
    void throwingFeedbackSenderDoesNotAbortTheBurst();
    void feedbackSinkMayCallBackIntoThePipeline();
    void pushBurstReleasesFeedbackSender();

    // R2: a lost marker or a wholly lost frame must not discard the next intact frame, while a frame
    // whose own head is missing stays incomplete.
    void reanchorsAfterALostMarkerPacket();
    void reanchorsAfterAWhollyLostFrame();
    void holdsFrameWhoseFirstPacketIsAContinuation();
    void reanchorsH265AfterALostFrame();
    void reorderedKeyframePiecesWaitForTheBuffer();
    void pacedKeyframeLongerThanBufferMsCompletesIntact();
    void av1PipelineReordersRestoresRtxAndUpdatesBufferLive();
    void playoutBufferZeroMsReleasesImmediately();
    void playoutBufferSmoothsJitterBurstsAndUpdatesLive();
    void playoutBufferReanchorsAfterPauseAndFramerateChange();
    void playoutBufferDoesNotResetAnchorAtOneSecond();
    void popAccessUnitAtPreservesPendingPliUntilFeedbackSenderBound();
    void popAccessUnitAtNeverUsesTheTransientBurstSender();

    void adaptiveRecoveryWaitsForHighRttRtxEvenWithZeroBuffer();
    void adaptiveRecoveryReNacksLostPacketsWhileWaiting();
    void adaptiveRecoveryAddsZeroDelayToCompleteFrames();
};

void TestRtpReorder::parseRtpPacketRecordsThePayloadOffsetAndPadding()
{
    // Review 02#7: RtpPacket::data is the whole packet, header included. Recording where the payload
    // starts (and where the sender's padding ends) is what lets a payload parser take a wire packet and a
    // hand-built one through the same path instead of reading the RTP version byte as a codec header.
    const std::uint8_t header[] = {0x80, 0x60, 0x00, 0x2A, 0x00, 0x00, 0x23, 0x28,
                                   0xDE, 0xAD, 0xBE, 0xEF};
    const std::uint8_t payload[] = {0x10, 0x0A, 0x03, 0x41, 0x42, 0x43};
    std::vector<std::uint8_t> wire(std::begin(header), std::end(header));
    wire.insert(wire.end(), std::begin(payload), std::end(payload));

    const auto packet = versus::receiver::parseRtpPacket(wire.data(), wire.size(), 0);
    QVERIFY(packet.has_value());
    QCOMPARE(packet->payloadOffset, std::size_t{12});
    QCOMPARE(packet->paddingBytes, std::size_t{0});
    QCOMPARE(packet->payloadSize(), std::size_t{sizeof(payload)});
    QCOMPARE(std::vector<std::uint8_t>(packet->payloadBegin(),
                                       packet->payloadBegin() +
                                           static_cast<std::ptrdiff_t>(packet->payloadSize())),
             std::vector<std::uint8_t>(std::begin(payload), std::end(payload)));

    // With the P bit set, the last byte counts the trailing padding (itself included) and the payload
    // view stops short of it.
    std::vector<std::uint8_t> padded(std::begin(header), std::end(header));
    padded[0] = 0xA0;  // V=2 | P=1
    padded.insert(padded.end(), std::begin(payload), std::end(payload));
    padded.insert(padded.end(), {0x00, 0x00, 0x00, 0x04});
    const auto paddedPacket = versus::receiver::parseRtpPacket(padded.data(), padded.size(), 0);
    QVERIFY(paddedPacket.has_value());
    QCOMPARE(paddedPacket->paddingBytes, std::size_t{4});
    QCOMPARE(paddedPacket->payloadSize(), std::size_t{sizeof(payload)});

    // A 3-byte header-plus-extension packet offsets further, not at a fixed 12.
    std::vector<std::uint8_t> extended(wire);
    extended[0] = 0x90;  // V=2 | X=1
    extended.insert(extended.begin() + 12, {0xBE, 0xDE, 0x00, 0x01, 0x11, 0x22, 0x33, 0x44});
    const auto extendedPacket = versus::receiver::parseRtpPacket(extended.data(), extended.size(), 0);
    QVERIFY(extendedPacket.has_value());
    QCOMPARE(extendedPacket->payloadOffset, std::size_t{20});
    QCOMPARE(extendedPacket->payloadSize(), std::size_t{sizeof(payload)});
}
void TestRtpReorder::parseReadsHeaderFields()
{
    const std::vector<std::uint8_t> payload{0x65, 0x01, 0x02};
    const std::vector<std::uint8_t> bytes = makeRtp(0xBEEF, 0x01020304u, true, 96, payload);

    const auto parsed = parseRtpPacket(bytes.data(), bytes.size(), 42);

    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->sequenceNumber, static_cast<std::uint16_t>(0xBEEF));
    QCOMPARE(parsed->timestamp, 0x01020304u);
    QCOMPARE(parsed->payloadType, static_cast<std::uint8_t>(96));
    QCOMPARE(parsed->ssrc, kSsrc);
    QVERIFY(parsed->marker);
    QCOMPARE(parsed->arrivalMs, static_cast<std::int64_t>(42));
    // The raw bytes are kept verbatim: libdatachannel's depacketizer parses the header itself.
    QCOMPARE(parsed->data.size(), bytes.size());
    QCOMPARE(parsed->data, bytes);
}

void TestRtpReorder::parseRejectsShortPacket()
{
    const std::vector<std::uint8_t> bytes(11, 0x00);
    QVERIFY(!parseRtpPacket(bytes.data(), bytes.size(), 0).has_value());
}

void TestRtpReorder::reordersPacketsWithinTheBuffer()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    // Sequence 2 is delayed behind 3; the marker arrives with the highest sequence number.
    buffer.push(packet(1, 900, false));
    buffer.push(packet(3, 900, true));
    buffer.push(packet(2, 900, false));

    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(1));
    QVERIFY(frames[0].complete);
    QCOMPARE(sequencesOf(frames[0]), (std::vector<std::uint16_t>{1, 2, 3}));
    QCOMPARE(frames[0].timestamp, 900u);
    QCOMPARE(buffer.lateDropped(), std::uint64_t(0));
}

void TestRtpReorder::splitsFramesOnMarkerBit()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    buffer.push(packet(1, 900, false));
    buffer.push(packet(2, 900, true));
    buffer.push(packet(3, 1800, false));
    buffer.push(packet(4, 1800, true));

    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(2));
    QCOMPARE(sequencesOf(frames[0]), (std::vector<std::uint16_t>{1, 2}));
    QCOMPARE(sequencesOf(frames[1]), (std::vector<std::uint16_t>{3, 4}));
    QCOMPARE(frames[0].timestamp, 900u);
    QCOMPARE(frames[1].timestamp, 1800u);
}

void TestRtpReorder::zeroBufferWaitsForTheMarkerOfTheSameFrame()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(0);

    // A multi-packet frame whose packets arrive a millisecond apart. With a zero buffer the second
    // packet is already 1 ms past the first, and treating that as "expired" dropped the frame
    // mid-frame, counted it lost and asked for a keyframe (review 02#12).
    buffer.push(packet(1, 900, false, {0x41, 0x01}, kH264PayloadType, 0));
    buffer.push(packet(2, 900, false, {0x41, 0x02}, kH264PayloadType, 1));
    QVERIFY2(buffer.takeFrames().empty(), "an incomplete frame must wait for its own marker");

    // The first packet of a stream latches one keyframe request; that is separate from frame loss.

    buffer.push(packet(3, 900, true, {0x41, 0x03}, kH264PayloadType, 2));
    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(1));
    QCOMPARE(sequencesOf(frames[0]), (std::vector<std::uint16_t>{1, 2, 3}));
    QVERIFY(frames[0].complete);
    QCOMPARE(frames[0].timestamp, 900u);
    QCOMPARE(buffer.framesLost(), std::uint64_t(0));
}

void TestRtpReorder::zeroBufferStillExpiresWhenANewerFrameArrives()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(0);

    // The head of the next frame is the signal that the old one is not coming: with a zero buffer a
    // newer frame must still expire the incomplete one, or a lost packet would hold the queue forever.
    buffer.push(packet(1, 900, false, {0x41, 0x01}, kH264PayloadType, 0));
    buffer.push(packet(3, 1800, true, {0x41, 0x03}, kH264PayloadType, 1));
    // The newer frame is the signal that the old one is not coming: the incomplete head is released
    // as lost. (The newer frame itself then waits for its own head, which is the anchor rule.)
    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(1));
    QVERIFY(!frames[0].complete);
    QCOMPARE(sequencesOf(frames[0]), (std::vector<std::uint16_t>{1}));
    QCOMPARE(frames[0].timestamp, 900u);
    QCOMPARE(buffer.framesLost(), std::uint64_t(1));
}

void TestRtpReorder::dropsLatePacketAfterExpiry()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(50);

    // Frame at timestamp 900 is missing sequence 2 and holds the frame back only until 50 ms.
    buffer.push(packet(1, 900, false, {0x41, 0x01}, kH264PayloadType, 0));
    buffer.push(packet(3, 900, true, {0x41, 0x03}, kH264PayloadType, 0));
    QVERIFY(buffer.takeFrames().empty());

    // A newer frame, well past the window, expires the incomplete one.
    buffer.push(packet(4, 1800, true, {0x41, 0x04}, kH264PayloadType, 100));
    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(2));
    QVERIFY(!frames[0].complete);
    QCOMPARE(sequencesOf(frames[0]), (std::vector<std::uint16_t>{1, 3}));
    QVERIFY(frames[1].complete);
    QCOMPARE(buffer.framesLost(), std::uint64_t(1));
    QVERIFY(buffer.takeKeyframeRequest());

    // The retransmission for sequence 2 finally arrives, but its frame is gone.
    buffer.push(packet(2, 900, false, {0x41, 0x02}, kH264PayloadType, 150));
    QCOMPARE(buffer.lateDropped(), std::uint64_t(1));
    QVERIFY(buffer.takeFrames().empty());
}

void TestRtpReorder::countsDuplicateSequenceNumbers()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    buffer.push(packet(1, 900, false));
    buffer.push(packet(1, 900, false));
    buffer.push(packet(2, 900, true));

    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(1));
    QCOMPARE(frames[0].packets.size(), std::size_t(2));
    QCOMPARE(buffer.duplicatesDropped(), std::uint64_t(1));
}

void TestRtpReorder::appliesBufferMsChange()
{
    RtpReorderBuffer buffer;

    // Zero wait: an incomplete frame is released as soon as a later packet arrives.
    buffer.setBufferMs(0);
    QCOMPARE(buffer.bufferMs(), 0);
    buffer.push(packet(1, 900, false, {0x41, 0x01}, kH264PayloadType, 0));
    buffer.push(packet(3, 1800, true, {0x41, 0x03}, kH264PayloadType, 20));
    buffer.push(packet(4, 2700, true, {0x41, 0x04}, kH264PayloadType, 40));
    auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(3));
    QVERIFY(!frames[0].complete);

    // A longer window holds the same gap open instead.
    buffer.reset();
    buffer.setBufferMs(200);
    QCOMPARE(buffer.bufferMs(), 200);
    buffer.push(packet(5, 2700, false, {0x41, 0x05}, kH264PayloadType, 0));
    buffer.push(packet(7, 3600, true, {0x41, 0x07}, kH264PayloadType, 20));
    QVERIFY(buffer.takeFrames().empty());

    // Still nothing at 150 ms, then the gap expires at 201 ms.
    buffer.push(packet(8, 3600, false, {0x41, 0x08}, kH264PayloadType, 150));
    QVERIFY(buffer.takeFrames().empty());
    buffer.push(packet(9, 4500, true, {0x41, 0x09}, kH264PayloadType, 201));
    frames = buffer.takeFrames();
    QVERIFY(!frames.empty());
    QVERIFY(std::any_of(frames.begin(), frames.end(),
                        [](const RtpFrame &frame) { return !frame.complete; }));
}

void TestRtpReorder::reportsNackForGap()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    buffer.push(packet(1, 900, false));
    buffer.push(packet(2, 900, false));
    buffer.push(packet(5, 900, true));

    const auto nacks = buffer.takeNackSequenceNumbers();
    QCOMPARE(nacks, (std::vector<std::uint16_t>{3, 4}));
    // Draining the request does not re-issue the same numbers.
    QVERIFY(buffer.takeNackSequenceNumbers().empty());
}

void TestRtpReorder::clearsNackWhenPacketArrives()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    buffer.push(packet(1, 900, false));
    buffer.push(packet(3, 900, true));
    QCOMPARE(buffer.takeNackSequenceNumbers(), (std::vector<std::uint16_t>{2}));

    // The retransmission fills the hole; the frame completes and nothing new is requested.
    buffer.push(packet(2, 900, false));
    QVERIFY(buffer.takeNackSequenceNumbers().empty());
    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(1));
    QVERIFY(frames[0].complete);
}

void TestRtpReorder::restoredRtxCounterCountsOnlyAcceptedPackets()
{
    // Review 02#16: rtxPacketsRestored_ was incremented before accept(), so a late or duplicate RTX
    // packet inflated it. The counter means "restored into a frame", which is what a loss statistic
    // reads it as.
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);
    buffer.setRtxPayloadType(kH264RtxPayloadType, kH264PayloadType);

    buffer.push(packet(1, 900, false, {0x41, 0x01}));
    buffer.push(packet(3, 900, true, {0x41, 0x03}));
    QCOMPARE(buffer.takeNackSequenceNumbers(), (std::vector<std::uint16_t>{2}));

    // The genuine retransmission is counted once.
    buffer.pushRtx(rtxPacket(77, 900, false, 2, {0x41, 0x02}));
    QCOMPARE(buffer.rtxPacketsRestored(), std::uint64_t{1});

    // A duplicate of the same original sequence number. Which rejection counter it lands in depends on
    // how far the window has moved (after the marker the frame is closed, so it reads as late), so the
    // assertion is the contract that matters: it is rejected, and it is not counted as restored.
    buffer.pushRtx(rtxPacket(78, 900, false, 2, {0x41, 0x02}));
    QCOMPARE(buffer.lateDropped() + buffer.duplicatesDropped(), std::uint64_t{1});
    QCOMPARE(buffer.rtxPacketsRestored(), std::uint64_t{1});

    // A late one, for a frame that has already been taken: same rule.
    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t{1});
    QVERIFY(frames[0].complete);
    buffer.push(packet(5, 1000, true, {0x41, 0x05}));
    buffer.pushRtx(rtxPacket(79, 900, false, 1, {0x41, 0x01}));
    QCOMPARE(buffer.lateDropped() + buffer.duplicatesDropped(), std::uint64_t{2});
    QCOMPARE(buffer.rtxPacketsRestored(), std::uint64_t{1});
}
void TestRtpReorder::restoresOriginalSequenceFromRtx()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);
    buffer.setRtxPayloadType(kH264RtxPayloadType, kH264PayloadType);

    buffer.push(packet(1, 900, false, {0x41, 0x01}));
    buffer.push(packet(3, 900, true, {0x41, 0x03}));
    QCOMPARE(buffer.takeNackSequenceNumbers(), (std::vector<std::uint16_t>{2}));

    // RTX packet 77 carries the missing original packet 2.
    buffer.pushRtx(rtxPacket(77, 900, false, 2, {0x41, 0x02}));

    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(1));
    QVERIFY(frames[0].complete);
    QCOMPARE(sequencesOf(frames[0]), (std::vector<std::uint16_t>{1, 2, 3}));
    // The restored packet carries the media payload type and the original sequence number, so it
    // can go straight into the depacketizer.
    QCOMPARE(frames[0].packets[1].payloadType, kH264PayloadType);
    QCOMPARE(buffer.rtxPacketsRestored(), std::uint64_t(1));
}

void TestRtpReorder::requestsKeyframeOnFirstPacket()
{
    RtpReorderBuffer buffer;
    QVERIFY(!buffer.takeKeyframeRequest());

    buffer.push(packet(1, 900, false));
    QVERIFY(buffer.takeKeyframeRequest());
    QVERIFY(!buffer.takeKeyframeRequest());
}

void TestRtpReorder::requestsKeyframeAfterLoss()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(10);
    buffer.push(packet(1, 900, false, {0x41, 0x01}, kH264PayloadType, 0));
    QVERIFY(buffer.takeKeyframeRequest());
    QVERIFY(buffer.takeFrames().empty());

    // Sequence 2 never arrives; the next frame expires the incomplete one.
    buffer.push(packet(3, 1800, true, {0x41, 0x03}, kH264PayloadType, 500));
    QCOMPARE(buffer.framesLost(), std::uint64_t(1));
    QVERIFY(buffer.takeKeyframeRequest());
}

void TestRtpReorder::pipelineEmitsH264AccessUnit()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(100);

    const std::vector<std::uint8_t> idr = h264Nal(5);
    const std::vector<std::uint8_t> bytes = makeRtp(1, 900, true, kH264PayloadType, idr);
    pipeline.pushRtp(bytes.data(), bytes.size(), 0);

    const auto accessUnit = pipeline.popAccessUnit();
    QVERIFY(accessUnit.has_value());
    QCOMPARE(accessUnit->timestamp, 900u);
    QVERIFY(accessUnit->keyframe);
    QVERIFY(accessUnit->data.size() >= idr.size());
    // Annex B start code then the NAL header byte.
    QCOMPARE(accessUnit->data[0], std::uint8_t(0x00));
    QCOMPARE(accessUnit->data[1], std::uint8_t(0x00));
    QCOMPARE(accessUnit->data[2], std::uint8_t(0x00));
    QCOMPARE(accessUnit->data[3], std::uint8_t(0x01));
    QCOMPARE(accessUnit->data[4], std::uint8_t(5));
    QVERIFY(!pipeline.popAccessUnit().has_value());
}

void TestRtpReorder::pipelineEmitsH265AccessUnit()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H265);
    pipeline.setBufferMs(100);

    const std::vector<std::uint8_t> idr = h265Nal(19);
    const std::vector<std::uint8_t> bytes = makeRtp(1, 900, true, kH265PayloadType, idr);
    pipeline.pushRtp(bytes.data(), bytes.size(), 0);

    const auto accessUnit = pipeline.popAccessUnit();
    QVERIFY(accessUnit.has_value());
    QCOMPARE(accessUnit->timestamp, 900u);
    QVERIFY(accessUnit->keyframe);
    QCOMPARE(accessUnit->data[4], std::uint8_t(19 << 1));
}

void TestRtpReorder::pipelineAssemblesH264Fragments()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(100);

    const std::vector<std::uint8_t> first = h264FuA(5, true, false, {0xAA, 0xBB});
    const std::vector<std::uint8_t> middle = h264FuA(5, false, false, {0xCC});
    const std::vector<std::uint8_t> last = h264FuA(5, false, true, {0xDD});
    for (std::uint16_t i = 0; i < 3; ++i) {
        const std::vector<std::uint8_t> bytes =
            makeRtp(static_cast<std::uint16_t>(1 + i), 900, i == 2, kH264PayloadType,
                    i == 0 ? first : (i == 1 ? middle : last));
        pipeline.pushRtp(bytes.data(), bytes.size(), 0);
    }

    const auto accessUnit = pipeline.popAccessUnit();
    QVERIFY(accessUnit.has_value());
    QVERIFY(accessUnit->keyframe);
    // Reassembled NAL: start code, reconstructed header (0x65) and the three fragment bodies.
    QCOMPARE(accessUnit->data[4], std::uint8_t(0x65));
    QCOMPARE(accessUnit->data.size(), std::size_t(4 + 1 + 4));
    QCOMPARE(accessUnit->data[5], std::uint8_t(0xAA));
    QCOMPARE(accessUnit->data[6], std::uint8_t(0xBB));
    QCOMPARE(accessUnit->data[7], std::uint8_t(0xCC));
    QCOMPARE(accessUnit->data[8], std::uint8_t(0xDD));
}

void TestRtpReorder::pipelineBoundsItsOutputQueue()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264, 2);
    pipeline.setBufferMs(0);

    for (std::uint16_t i = 0; i < 4; ++i) {
        const std::vector<std::uint8_t> bytes =
            makeRtp(static_cast<std::uint16_t>(1 + i), static_cast<std::uint32_t>(900 * (i + 1)),
                    true, kH264PayloadType, h264Nal(1));
        pipeline.pushRtp(bytes.data(), bytes.size(), i * 10);
    }

    QCOMPARE(pipeline.droppedAccessUnits(), std::uint64_t(2));
    // The queue keeps the newest two; the oldest retained one comes out first.
    const auto oldestRetained = pipeline.popAccessUnit();
    QVERIFY(oldestRetained.has_value());
    QCOMPARE(oldestRetained->timestamp, 2700u);
    const auto latest = pipeline.popAccessUnit();
    QVERIFY(latest.has_value());
    QCOMPARE(latest->timestamp, 3600u);
    QVERIFY(!pipeline.popAccessUnit().has_value());
}

void TestRtpReorder::pipelineSendsNackAndPliFeedback()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(100);
    std::vector<std::vector<std::uint8_t>> sent;
    pipeline.setFeedbackSink([&sent](std::vector<std::uint8_t> bytes) {
        sent.push_back(std::move(bytes));
    });

    const std::vector<std::uint8_t> first = makeRtp(1, 900, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(first.data(), first.size(), 0);

    // The very first packet asks for a keyframe.
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t(1));
    QVERIFY(!sent.empty());
    QCOMPARE(sent.back()[1], std::uint8_t(206));  // PSFB
    QCOMPARE(sent.back()[0] & 0x1F, std::uint8_t(1));  // PLI

    // A gap produces one NACK for the missing sequence number.
    const std::vector<std::uint8_t> third = makeRtp(3, 900, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(third.data(), third.size(), 20);
    QVERIFY(pipeline.nackPacketsSent() >= 1);
    bool sawNack = false;
    for (const auto &bytes : sent) {
        if (bytes.size() >= sizeof(rtc::RtcpNack) && bytes[1] == 205) {
            // RtcpNackPart's accessors are non-const in libdatachannel; the bytes are ours here.
            auto *nack = const_cast<rtc::RtcpNack *>(
                reinterpret_cast<const rtc::RtcpNack *>(bytes.data()));
            QCOMPARE(nack->parts[0].pid(), static_cast<std::uint16_t>(2));
            sawNack = true;
        }
    }
    QVERIFY(sawNack);
}

void TestRtpReorder::wrapsSequenceNumbersAcrossTheSixteenBitBoundary()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    buffer.push(packet(0xFFFE, 900, false));
    buffer.push(packet(0xFFFF, 900, false));
    buffer.push(packet(0x0000, 900, false));
    buffer.push(packet(0x0001, 900, true));

    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(1));
    QVERIFY(frames[0].complete);
    QCOMPARE(sequencesOf(frames[0]),
             (std::vector<std::uint16_t>{0xFFFE, 0xFFFF, 0x0000, 0x0001}));
    QCOMPARE(buffer.framesLost(), std::uint64_t(0));
    QCOMPARE(buffer.lateDropped(), std::uint64_t(0));
}

void TestRtpReorder::dropsLatePacketAfterTheWrap()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    buffer.push(packet(0xFFFE, 900, false));
    buffer.push(packet(0xFFFF, 900, false));
    buffer.push(packet(0x0000, 900, false));
    buffer.push(packet(0x0001, 900, true));
    QCOMPARE(buffer.takeFrames().size(), std::size_t(1));

    // Already emitted: the whole frame is gone, so a retransmission of it is late, not a new frame.
    buffer.push(packet(0xFFFF, 900, false, {0x41, 0x02}, kH264PayloadType, 50));
    QCOMPARE(buffer.lateDropped(), std::uint64_t(1));
    QVERIFY(buffer.takeFrames().empty());
}

void TestRtpReorder::groupsConsecutiveGapsIntoOneNackField()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    buffer.push(packet(1, 900, false));
    buffer.push(packet(7, 900, true));  // five consecutive missing: 2..6

    QCOMPARE(buffer.takeNackSequenceNumbers(),
             (std::vector<std::uint16_t>{2, 3, 4, 5, 6}));
}

void TestRtpReorder::pipelineEncodesConsecutiveGapsAsOneNackField()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(100);
    std::vector<std::vector<std::uint8_t>> sent;
    pipeline.setFeedbackSink([&sent](std::vector<std::uint8_t> bytes) {
        sent.push_back(std::move(bytes));
    });

    const std::vector<std::uint8_t> first = makeRtp(1, 900, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(first.data(), first.size(), 0);
    const std::vector<std::uint8_t> seventh = makeRtp(7, 900, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(seventh.data(), seventh.size(), 0);

    bool sawNack = false;
    for (const auto &bytes : sent) {
        if (bytes.size() < sizeof(rtc::RtcpNack) || bytes[1] != 205) {
            continue;
        }
        // Five consecutive sequence numbers are one FCI field (pid plus a bitmask), so the RTCP
        // length must say one field, not five.
        auto *nack = const_cast<rtc::RtcpNack *>(
            reinterpret_cast<const rtc::RtcpNack *>(bytes.data()));
        QCOMPARE(nack->getSeqNoCount(), 1u);
        QCOMPARE(nack->parts[0].getSequenceNumbers(),
                 (std::vector<std::uint16_t>{2, 3, 4, 5, 6}));
        sawNack = true;
    }
    QVERIFY(sawNack);
    QCOMPARE(pipeline.nackPacketsSent(), std::uint64_t(1));
}

void TestRtpReorder::pacesKeyframeRequests()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(10);
    std::vector<std::vector<std::uint8_t>> sent;
    pipeline.setFeedbackSink([&sent](std::vector<std::uint8_t> bytes) {
        sent.push_back(std::move(bytes));
    });
    const auto pliCount = [&sent]() {
        std::size_t count = 0;
        for (const auto &bytes : sent) {
            if (bytes.size() >= 2 && bytes[1] == 206 && (bytes[0] & 0x1F) == 1) {
                ++count;
            }
        }
        return count;
    };

    // The first packet asks for a keyframe; that one goes out.
    const std::vector<std::uint8_t> first = makeRtp(1, 900, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(first.data(), first.size(), 0);
    QCOMPARE(pliCount(), std::size_t(1));

    // Two frames expire inside the pacing window: both raise the flag, only one PLI is sent.
    const std::vector<std::uint8_t> marker = makeRtp(3, 1800, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(marker.data(), marker.size(), 20);
    const std::vector<std::uint8_t> open = makeRtp(5, 2700, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(open.data(), open.size(), 40);
    const std::vector<std::uint8_t> closing = makeRtp(7, 3600, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(closing.data(), closing.size(), 60);
    QCOMPARE(pliCount(), std::size_t(1));

    // Past the interval, another loss is worth another PLI.
    const std::vector<std::uint8_t> laterOpen = makeRtp(9, 4500, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(laterOpen.data(), laterOpen.size(), 400);
    const std::vector<std::uint8_t> laterClose =
        makeRtp(11, 5400, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(laterClose.data(), laterClose.size(), 420);
    QCOMPARE(pliCount(), std::size_t(2));
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t(2));
}

void TestRtpReorder::reportsMediaSsrcNotRtxSsrc()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(100);
    pipeline.setRtxPayloadType(kH264RtxPayloadType, kH264PayloadType);
    std::vector<std::vector<std::uint8_t>> sent;
    pipeline.setFeedbackSink([&sent](std::vector<std::uint8_t> bytes) {
        sent.push_back(std::move(bytes));
    });

    const std::vector<std::uint8_t> first = makeRtp(1, 900, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(first.data(), first.size(), 0);

    // A retransmission travels on its own SSRC and restores a *higher* sequence number, so the gap
    // is discovered on the RTX packet itself. Feedback that quoted the RTX SSRC would be ignored.
    constexpr std::uint32_t kRtxSsrc = 0xDEADBEEFu;
    const std::vector<std::uint8_t> rtx =
        makeRtp(77, 900, false, kH264RtxPayloadType,
                {0x00, 0x05, 0x41, 0x02}, kRtxSsrc);
    pipeline.pushRtp(rtx.data(), rtx.size(), 10);
    QCOMPARE(pipeline.rtxPacketsRestored(), std::uint64_t(1));

    bool sawNack = false;
    for (const auto &bytes : sent) {
        if (bytes.size() < sizeof(rtc::RtcpNack) || bytes[1] != 205) {
            continue;
        }
        auto *nack = const_cast<rtc::RtcpNack *>(
            reinterpret_cast<const rtc::RtcpNack *>(bytes.data()));
        QCOMPARE(nack->header.packetSenderSSRC(), kSsrc);
        QCOMPARE(nack->header.mediaSourceSSRC(), kSsrc);
        QCOMPARE(nack->parts[0].getSequenceNumbers(),
                 (std::vector<std::uint16_t>{2, 3, 4}));
        sawNack = true;
    }
    QVERIFY(sawNack);
}

void TestRtpReorder::pipelineDropsIncompleteFrameAndRequestsKeyframe()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(10);
    std::vector<std::vector<std::uint8_t>> sent;
    pipeline.setFeedbackSink([&sent](std::vector<std::uint8_t> bytes) {
        sent.push_back(std::move(bytes));
    });

    // Timestamp 900 loses its middle packet and expires when the marker is 20 ms late.
    const std::vector<std::uint8_t> first = makeRtp(1, 900, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(first.data(), first.size(), 0);
    const std::vector<std::uint8_t> third = makeRtp(3, 900, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(third.data(), third.size(), 20);

    // Nothing decodable came out of that timestamp, and the one PLI covers the loss.
    QVERIFY(!pipeline.popAccessUnit().has_value());
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t(1));
    QCOMPARE(pipeline.framesLost(), std::uint64_t(1));

    // The next whole frame is emitted normally.
    const std::vector<std::uint8_t> next = makeRtp(4, 1800, true, kH264PayloadType, h264Nal(5));
    pipeline.pushRtp(next.data(), next.size(), 30);
    const auto unit = pipeline.popAccessUnit();
    QVERIFY(unit.has_value());
    QCOMPARE(unit->timestamp, 1800u);
    QVERIFY(unit->keyframe);
}

void TestRtpReorder::emitsWholeAccessUnitsAcrossThreads()
{
    // pushRtp runs on libdatachannel's RTC thread; popAccessUnit runs on the worker's decode thread.
    // Every access unit must come out whole and exactly once, with no corrupt queue.
    constexpr int kFrames = 1000;
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264, 4096);
    pipeline.setBufferMs(0);

    std::atomic<bool> producerDone{false};
    std::thread producer([&pipeline, &producerDone]() {
        for (int i = 0; i < kFrames; ++i) {
            const auto sequence = static_cast<std::uint16_t>(i + 1);
            const std::vector<std::uint8_t> bytes =
                makeRtp(sequence, static_cast<std::uint32_t>(900 * (i + 1)), true,
                        kH264PayloadType, h264Nal(i == 0 ? 5 : 1));
            pipeline.pushRtp(bytes.data(), bytes.size(), i * 10);
        }
        producerDone.store(true, std::memory_order_release);
    });

    std::set<std::uint32_t> timestamps;
    int whole = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((!producerDone.load(std::memory_order_acquire) || whole < kFrames) &&
           std::chrono::steady_clock::now() < deadline) {
        const auto unit = pipeline.popAccessUnit();
        if (!unit.has_value()) {
            std::this_thread::yield();
            continue;
        }
        // A whole access unit: start code, one NAL header and the padded body.
        QCOMPARE(unit->data.size(), std::size_t(9));
        QCOMPARE(unit->data[0], std::uint8_t(0x00));
        QCOMPARE(unit->data[2], std::uint8_t(0x00));
        QCOMPARE(unit->data[3], std::uint8_t(0x01));
        QVERIFY(timestamps.insert(unit->timestamp).second);
        ++whole;
    }
    producer.join();

    QCOMPARE(whole, kFrames);
    QCOMPARE(timestamps.size(), std::size_t(kFrames));
    QVERIFY(!pipeline.popAccessUnit().has_value());
}

void TestRtpReorder::exposesBufferCounters()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(0);
    pipeline.setRtxPayloadType(kH264RtxPayloadType, kH264PayloadType);

    // Same packet twice while the frame is still open: a retransmission of a packet we hold.
    const std::vector<std::uint8_t> first = makeRtp(1, 900, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(first.data(), first.size(), 0);
    pipeline.pushRtp(first.data(), first.size(), 0);
    QCOMPARE(pipeline.duplicatesDropped(), std::uint64_t(1));

    // Missing 2 expires the frame at timestamp 900 once a newer packet arrives.
    const std::vector<std::uint8_t> third = makeRtp(3, 1800, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(third.data(), third.size(), 50);
    QCOMPARE(pipeline.framesLost(), std::uint64_t(1));

    // An RTX packet restores the gap in a later frame and is counted.
    const std::vector<std::uint8_t> fourth = makeRtp(4, 2700, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(fourth.data(), fourth.size(), 60);
    const std::vector<std::uint8_t> rtx = makeRtp(78, 2700, false, kH264RtxPayloadType,
                                                  {0x00, 0x05, 0x41, 0x02});
    pipeline.pushRtp(rtx.data(), rtx.size(), 70);
    QCOMPARE(pipeline.rtxPacketsRestored(), std::uint64_t(1));
}

void TestRtpReorder::holdsFrameWithLeadingGapUntilTheMissingPacketArrives()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    // The first frame settles what the next frame must start with.
    buffer.push(packet(1, 900, false));
    buffer.push(packet(2, 900, true));
    QCOMPARE(buffer.takeFrames().size(), std::size_t(1));

    // The next frame's first received packet is a FU-A continuation, so its head is genuinely
    // missing: contiguous and marker-terminated, and still not complete.
    buffer.push(packet(4, 1800, false, h264FuA(5, false, false, {0x11})));
    buffer.push(packet(5, 1800, true, h264FuA(5, false, true, {0x22})));
    QVERIFY(buffer.takeFrames().empty());
    QCOMPARE(buffer.framesLost(), std::uint64_t(0));

    buffer.push(packet(3, 1800, false, h264FuA(5, true, false, {0x33})));
    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(1));
    QVERIFY(frames[0].complete);
    QCOMPARE(sequencesOf(frames[0]), (std::vector<std::uint16_t>{3, 4, 5}));
}

void TestRtpReorder::expiresFrameWithLeadingLossAsIncomplete()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(50);

    buffer.push(packet(1, 900, false, {0x41, 0x01}, kH264PayloadType, 0));
    buffer.push(packet(2, 900, true, {0x41, 0x02}, kH264PayloadType, 0));
    QCOMPARE(buffer.takeFrames().size(), std::size_t(1));
    QVERIFY(buffer.takeKeyframeRequest());

    // The frame's head packets 3 and 4 never arrive, and the first packet that did arrive is a
    // FU-A continuation: the head is provably gone, so the window lets the frame go as incomplete.
    buffer.push(packet(5, 1800, false, h264FuA(5, false, false, {0x11}), kH264PayloadType, 0));
    buffer.push(packet(6, 1800, true, h264FuA(5, false, true, {0x22}), kH264PayloadType, 0));
    QVERIFY(buffer.takeFrames().empty());

    // Expiry of the headless frame moves the anchor to 7, so the next intact frame is whole again.
    buffer.push(packet(7, 2700, false, {0x41, 0x07}, kH264PayloadType, 100));
    buffer.push(packet(8, 2700, true, {0x41, 0x08}, kH264PayloadType, 100));

    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(2));
    QVERIFY(!frames[0].complete);
    QCOMPARE(buffer.framesLost(), std::uint64_t(1));
    QVERIFY(buffer.takeKeyframeRequest());
    // The frame after the loss is whole again: the lost head only costs its own frame.
    QVERIFY(frames[1].complete);
    QCOMPARE(sequencesOf(frames[1]), (std::vector<std::uint16_t>{7, 8}));
}

void TestRtpReorder::pipelineRecoversFromMalformedH264Stap()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(100);
    std::vector<std::vector<std::uint8_t>> sent;
    pipeline.setFeedbackSink([&sent](std::vector<std::uint8_t> bytes) {
        sent.push_back(std::move(bytes));
    });

    // STAP-A whose declared NAL length runs past the payload: libdatachannel throws from
    // reassemble(). Catching alone would leave its internal buffer holding this timestamp.
    const std::vector<std::uint8_t> stap = makeRtp(1, 900, true, kH264PayloadType,
                                                  {0x18, 0x00, 0x20, 0x65});
    pipeline.pushRtp(stap.data(), stap.size(), 0);
    QCOMPARE(pipeline.depacketizerRestarts(), std::uint64_t(1));
    QVERIFY(pipeline.keyframeRequests() >= 1);

    const std::vector<std::uint8_t> idr = makeRtp(2, 1800, true, kH264PayloadType, h264Nal(5));
    pipeline.pushRtp(idr.data(), idr.size(), 20);
    const auto unit = pipeline.popAccessUnit();
    QVERIFY(unit.has_value());
    QCOMPARE(unit->timestamp, 1800u);
    QVERIFY(unit->keyframe);
}

void TestRtpReorder::pipelineRecoversFromTruncatedH265Nal()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H265);
    pipeline.setBufferMs(100);
    pipeline.setFeedbackSink([](std::vector<std::uint8_t>) {});

    // A one-byte H.265 payload is shorter than the two-byte NAL header and throws.
    const std::vector<std::uint8_t> truncated =
        makeRtp(1, 900, true, kH265PayloadType, {0x26});
    pipeline.pushRtp(truncated.data(), truncated.size(), 0);
    QCOMPARE(pipeline.depacketizerRestarts(), std::uint64_t(1));

    const std::vector<std::uint8_t> idr = makeRtp(2, 1800, true, kH265PayloadType, h265Nal(19));
    pipeline.pushRtp(idr.data(), idr.size(), 20);
    const auto unit = pipeline.popAccessUnit();
    QVERIFY(unit.has_value());
    QCOMPARE(unit->timestamp, 1800u);
    QVERIFY(unit->keyframe);
}

void TestRtpReorder::dropsEmptyRtxKeepalive()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);
    buffer.setRtxPayloadType(kH264RtxPayloadType, kH264PayloadType);

    // A keepalive carries the original sequence number and nothing else: no media payload, so it must
    // never be injected into the media stream under the RTX sequence number.
    buffer.pushRtx(rtxPacket(77, 900, false, 5, {}));
    QVERIFY(buffer.takeFrames().empty());
    QCOMPARE(buffer.rtxPacketsRestored(), std::uint64_t(0));
}

void TestRtpReorder::dropsPaddingOnlyRtxProbe()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);
    buffer.setRtxPayloadType(kH264RtxPayloadType, kH264PayloadType);

    // OSRC plus padding, no media: after padding is removed the payload is exactly the two bytes of
    // the original sequence number, which is a probe, not a packet.
    const std::vector<std::uint8_t> bytes =
        makePaddedRtp(77, 900, false, kH264RtxPayloadType, {0x00, 0x05}, 4);
    buffer.pushRtx(fromBytes(bytes));
    QVERIFY(buffer.takeFrames().empty());
    QCOMPARE(buffer.rtxPacketsRestored(), std::uint64_t(0));
}

void TestRtpReorder::dropsRtxWhenNoMappingIsKnown()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    // Without the SDP mapping an RTX packet cannot be normalised, so it is dropped rather than
    // accepted with a sequence number from the retransmission stream.
    const RtpPacket original = rtxPacket(77, 900, true, 3, {0x41, 0x02});
    buffer.pushRtx(original);
    QVERIFY(buffer.takeFrames().empty());
    QCOMPARE(buffer.rtxPacketsRestored(), std::uint64_t(0));
}

void TestRtpReorder::unwrapsTimestampsAcrossThe32BitBoundary()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    buffer.push(packet(1, 0xFFFFFFF0u, false));
    buffer.push(packet(2, 0xFFFFFFF0u, true));
    buffer.push(packet(3, 0x00000010u, false));
    buffer.push(packet(4, 0x00000010u, true));

    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(2));
    QCOMPARE(frames[0].timestamp, 0xFFFFFFF0u);
    QVERIFY(frames[0].complete);
    // The wrapped timestamp is later, not earlier: a raw 32-bit key would have emitted it first.
    QCOMPARE(frames[1].timestamp, 0x00000010u);
    QVERIFY(frames[1].complete);
    QCOMPARE(buffer.framesLost(), std::uint64_t(0));
}

void TestRtpReorder::handlesSequenceNumbersNearZero()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    buffer.push(packet(65534, 900, false));
    buffer.push(packet(65535, 900, true));
    QCOMPARE(buffer.takeFrames().size(), std::size_t(1));

    // 5 after 65535 leaves 0..4 missing across the rollover.
    buffer.push(packet(5, 1800, true));
    QCOMPARE(buffer.takeNackSequenceNumbers(),
             (std::vector<std::uint16_t>{0, 1, 2, 3, 4}));

    // And the other direction: 65535 after 5 is a packet from before the frame already settled, not a
    // 65 000-packet jump forward. Signed extension must treat it as late instead of asking for a gap
    // that does not exist.
    RtpReorderBuffer reverse;
    reverse.setBufferMs(100);
    reverse.push(packet(5, 900, true));
    QCOMPARE(reverse.takeFrames().size(), std::size_t(1));
    reverse.push(packet(65535, 1800, true));
    QVERIFY(reverse.takeNackSequenceNumbers().empty());
    QCOMPARE(reverse.lateDropped(), std::uint64_t(1));
    QVERIFY(reverse.takeFrames().empty());
}

void TestRtpReorder::capsNacksForAHugeGap()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    buffer.push(packet(1, 900, false));
    buffer.push(packet(3000, 900, true));

    const auto nacks = buffer.takeNackSequenceNumbers();
    QVERIFY(!nacks.empty());
    QVERIFY(nacks.size() <= 64);  // a lost burst must not turn into an RTCP flood
    QCOMPARE(nacks.front(), static_cast<std::uint16_t>(2));
}

void TestRtpReorder::resetClearsReadyFrames()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(100);

    buffer.push(packet(1, 900, false));
    buffer.push(packet(2, 900, true));
    buffer.push(packet(3, 1800, false));
    buffer.push(packet(4, 1800, true));
    // Both frames are ready and still untaken, so only reset() can empty them.
    buffer.reset();
    QVERIFY(buffer.takeFrames().empty());
    QVERIFY(buffer.takeNackSequenceNumbers().empty());
    QVERIFY(!buffer.takeKeyframeRequest());
    QCOMPARE(buffer.framesLost(), std::uint64_t(0));
    QCOMPARE(buffer.lateDropped(), std::uint64_t(0));
}

void TestRtpReorder::skipsFeedbackBeforeMediaSsrc()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(100);
    pipeline.setRtxPayloadType(kH264RtxPayloadType, kH264PayloadType);
    std::vector<std::vector<std::uint8_t>> sent;
    pipeline.setFeedbackSink([&sent](std::vector<std::uint8_t> bytes) {
        sent.push_back(std::move(bytes));
    });

    // An RTX packet before any media packet: there is no media SSRC to name, so the gap it reports
    // must not produce a NACK, and the first-packet keyframe request must not produce a PLI.
    const std::vector<std::uint8_t> rtx =
        makeRtp(77, 900, false, kH264RtxPayloadType, {0x00, 0x05, 0x41, 0x02});
    pipeline.pushRtp(rtx.data(), rtx.size(), 0);
    QVERIFY(sent.empty());
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t(0));
    QCOMPARE(pipeline.nackPacketsSent(), std::uint64_t(0));

    // Once a media packet has named the SSRC, a gap produces a NACK that carries it.
    const std::vector<std::uint8_t> first = makeRtp(6, 1800, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(first.data(), first.size(), 20);
    // The keyframe request raised before the SSRC was known was held back, not dropped.
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t(1));
    QCOMPARE(pipeline.nackPacketsSent(), std::uint64_t(0));
    const std::vector<std::uint8_t> third = makeRtp(8, 1800, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(third.data(), third.size(), 20);
    QVERIFY(!sent.empty());
    QCOMPARE(pipeline.nackPacketsSent(), std::uint64_t(1));

    bool sawNack = false;
    for (const auto &bytes : sent) {
        if (bytes.size() < sizeof(rtc::RtcpNack) || bytes[1] != 205) {
            continue;
        }
        auto *nack = const_cast<rtc::RtcpNack *>(
            reinterpret_cast<const rtc::RtcpNack *>(bytes.data()));
        QCOMPARE(nack->header.mediaSourceSSRC(), kSsrc);
        sawNack = true;
    }
    QVERIFY(sawNack);
}

void TestRtpReorder::retainsFeedbackUntilTheMediaSsrcIsKnown()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(100);
    pipeline.setRtxPayloadType(kH264RtxPayloadType, kH264PayloadType);
    std::vector<std::vector<std::uint8_t>> sent;
    pipeline.setFeedbackSink([&sent](std::vector<std::uint8_t> bytes) {
        sent.push_back(std::move(bytes));
    });

    // An RTX packet arrives before any media packet. It is the first packet the buffer sees, so it
    // raises the keyframe request (there is no gap to report yet), and that request cannot be sent
    // while no media SSRC is known. It must be kept, not consumed.
    const std::vector<std::uint8_t> rtx =
        makeRtp(77, 900, false, kH264RtxPayloadType, {0x00, 0x05, 0x41, 0x02});
    pipeline.pushRtp(rtx.data(), rtx.size(), 0);
    QVERIFY(sent.empty());
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t(0));

    // The first media packet names the SSRC, and the retained request goes out with it.
    const std::vector<std::uint8_t> first = makeRtp(6, 1800, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(first.data(), first.size(), 20);
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t(1));

    bool sawPli = false;
    for (const auto &bytes : sent) {
        if (bytes.size() >= 2 && bytes[1] == 206 && (bytes[0] & 0x1F) == 1) {
            sawPli = true;
        }
    }
    QVERIFY(sawPli);
}

void TestRtpReorder::throwingFeedbackSenderDoesNotAbortTheBurst()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(100);

    // A sender that throws must not take the burst down with it: the access units still arrive and
    // the failure is counted so the worker can report it.
    const std::vector<std::uint8_t> first = makeRtp(1, 900, true, kH264PayloadType, h264Nal(5));
    pipeline.pushBurstForTesting({first}, [](std::vector<std::uint8_t>) {
        throw std::runtime_error("sender exploded");
    }, 0);

    QCOMPARE(pipeline.feedbackDeliveryFailures(), std::uint64_t(1));
    const auto unit = pipeline.popAccessUnit();
    QVERIFY(unit.has_value());
    QCOMPARE(unit->timestamp, 900u);
    QVERIFY(unit->keyframe);
}

void TestRtpReorder::feedbackSinkMayCallBackIntoThePipeline()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(100);
    // RTCP is sent after the pipeline's lock is released, so a sink may ask the pipeline something.
    // If the send still happened under the mutex this would deadlock and the test would time out.
    pipeline.setFeedbackSink([&pipeline](std::vector<std::uint8_t>) {
        (void)pipeline.keyframeRequests();
        (void)pipeline.bufferMs();
    });

    const std::vector<std::uint8_t> first = makeRtp(1, 900, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(first.data(), first.size(), 0);
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t(1));
}

void TestRtpReorder::pushBurstReleasesFeedbackSender()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(100);
    std::vector<std::vector<std::uint8_t>> sent;

    // One burst, exactly as the track handler runs it: the send callback is bound for the duration
    // and must be released again even for the caller that passed it.
    const std::vector<std::uint8_t> first = makeRtp(1, 900, false, kH264PayloadType, h264Nal(1));
    pipeline.pushBurstForTesting({first}, [&sent](std::vector<std::uint8_t> bytes) {
        sent.push_back(std::move(bytes));
    }, 0);

    QVERIFY(!pipeline.feedbackSenderBound());
    QVERIFY(!sent.empty());
    QCOMPARE(sent.front()[1], std::uint8_t(206));  // the PLI for the first packet
}

void TestRtpReorder::reanchorsAfterALostMarkerPacket()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(20);
    pipeline.setFeedbackSink([](std::vector<std::uint8_t>) {});

    // Frame 1 is whole and settles the anchor at sequence 2.
    const std::vector<std::uint8_t> one = makeRtp(1, 900, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(one.data(), one.size(), 0);
    QVERIFY(pipeline.popAccessUnit().has_value());

    // Frame 2 is {2, 3(M)}; sequence 3, its marker, is lost. Only sequence 2 arrives.
    const std::vector<std::uint8_t> two = makeRtp(2, 1800, false, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(two.data(), two.size(), 10);

    // Frame 3 is an intact single-packet IDR starting at sequence 4. It must not be thrown away just
    // because the anchor still points at 3 — but it also must not jump the queue: a frame that does
    // not start at the anchor waits for the window like any other.
    const std::vector<std::uint8_t> idr = makeRtp(4, 2700, true, kH264PayloadType, h264Nal(5));
    pipeline.pushRtp(idr.data(), idr.size(), 10);
    QVERIFY(!pipeline.popAccessUnit().has_value());

    // A later frame expires both: frame 2 as incomplete (the real loss), frame 3 re-anchored as whole
    // because the sequence it was missing belonged to frame 2's lost marker.
    const std::vector<std::uint8_t> later = makeRtp(5, 4500, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(later.data(), later.size(), 100);

    QCOMPARE(pipeline.framesLost(), std::uint64_t(1));  // frame 2, the one that really lost its marker
    // The incomplete frame is dropped by the pipeline, so the first access unit is frame 3, whole.
    const auto unit = pipeline.popAccessUnit();
    QVERIFY(unit.has_value());
    QCOMPARE(unit->timestamp, 2700u);
    QVERIFY(unit->keyframe);
}

void TestRtpReorder::reanchorsAfterAWhollyLostFrame()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(20);
    pipeline.setFeedbackSink([](std::vector<std::uint8_t>) {});

    const std::vector<std::uint8_t> one = makeRtp(1, 900, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(one.data(), one.size(), 0);
    QVERIFY(pipeline.popAccessUnit().has_value());

    // Frame 2 was a single packet on sequence 2 and never arrived at all.
    // Frame 3 is two intact packets on 3 and 4; the evidence that the frame starts here is in the
    // packet itself, but only the buffer window may act on it.
    const std::vector<std::uint8_t> idrFirst = makeRtp(3, 1800, false, kH264PayloadType, h264Nal(5));
    const std::vector<std::uint8_t> idrLast = makeRtp(4, 1800, true, kH264PayloadType, h264Nal(5));
    pipeline.pushRtp(idrFirst.data(), idrFirst.size(), 10);
    pipeline.pushRtp(idrLast.data(), idrLast.size(), 10);
    QVERIFY(!pipeline.popAccessUnit().has_value());

    // A later frame lets the window expire, and only then does the re-anchor happen.
    const std::vector<std::uint8_t> later = makeRtp(5, 2700, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(later.data(), later.size(), 100);

    const auto unit = pipeline.popAccessUnit();
    QVERIFY(unit.has_value());
    QCOMPARE(unit->timestamp, 1800u);
    QVERIFY(unit->keyframe);
    QCOMPARE(pipeline.framesLost(), std::uint64_t(0));  // the lost frame was never seen, so not counted
}

void TestRtpReorder::holdsFrameWhoseFirstPacketIsAContinuation()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(100);
    pipeline.setFeedbackSink([](std::vector<std::uint8_t>) {});

    const std::vector<std::uint8_t> one = makeRtp(1, 900, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(one.data(), one.size(), 0);
    QVERIFY(pipeline.popAccessUnit().has_value());

    // The frame's first packet is a FU-A continuation, so its head is genuinely missing: this is the
    // hole the buffer must not accept, whatever the anchor says.
    const std::vector<std::uint8_t> continuation = makeRtp(
        3, 1800, false, kH264PayloadType, h264FuA(5, false, false, {0x11}));
    const std::vector<std::uint8_t> end =
        makeRtp(4, 1800, true, kH264PayloadType, h264FuA(5, false, true, {0x22}));
    pipeline.pushRtp(continuation.data(), continuation.size(), 10);
    pipeline.pushRtp(end.data(), end.size(), 10);
    QVERIFY(!pipeline.popAccessUnit().has_value());

    // The head arrives and the frame completes normally.
    const std::vector<std::uint8_t> start =
        makeRtp(2, 1800, false, kH264PayloadType, h264FuA(5, true, false, {0x33}));
    pipeline.pushRtp(start.data(), start.size(), 10);
    const auto unit = pipeline.popAccessUnit();
    QVERIFY(unit.has_value());
    QCOMPARE(unit->timestamp, 1800u);
    QVERIFY(unit->keyframe);
}

void TestRtpReorder::reanchorsH265AfterALostFrame()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H265);
    pipeline.setBufferMs(20);
    pipeline.setFeedbackSink([](std::vector<std::uint8_t>) {});

    const std::vector<std::uint8_t> one = makeRtp(1, 900, true, kH265PayloadType, h265Nal(19));
    pipeline.pushRtp(one.data(), one.size(), 0);
    QVERIFY(pipeline.popAccessUnit().has_value());

    // H.265 single NAL (type 19) on sequence 3 after sequence 2 was lost: the same re-anchor, and the
    // same rule that it waits for the window.
    const std::vector<std::uint8_t> idr = makeRtp(3, 1800, true, kH265PayloadType, h265Nal(19));
    pipeline.pushRtp(idr.data(), idr.size(), 10);
    QVERIFY(!pipeline.popAccessUnit().has_value());

    const std::vector<std::uint8_t> later = makeRtp(5, 2700, true, kH265PayloadType, h265Nal(19));
    pipeline.pushRtp(later.data(), later.size(), 100);

    const auto unit = pipeline.popAccessUnit();
    QVERIFY(unit.has_value());
    QCOMPARE(unit->timestamp, 1800u);
    QVERIFY(unit->keyframe);
}

void TestRtpReorder::reorderedKeyframePiecesWaitForTheBuffer()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(50);
    pipeline.setFeedbackSink([](std::vector<std::uint8_t>) {});

    const std::vector<std::uint8_t> one = makeRtp(1, 900, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(one.data(), one.size(), 0);
    QVERIFY(pipeline.popAccessUnit().has_value());

    // A keyframe access unit of two NALs: SPS on sequence 2, IDR (with the marker) on sequence 3.
    // They arrive as 3 then 2, which is ordinary reordering inside the buffer window.
    const std::vector<std::uint8_t> idr = makeRtp(3, 1800, true, kH264PayloadType, h264Nal(5));
    const std::vector<std::uint8_t> sps = makeRtp(2, 1800, false, kH264PayloadType, h264Nal(7));
    pipeline.pushRtp(idr.data(), idr.size(), 10);

    // The marker arriving first must not be enough: the anchor says sequence 2 is still expected, and
    // deciding on arrival would emit the IDR alone and drop the SPS as late.
    QVERIFY(!pipeline.popAccessUnit().has_value());

    pipeline.pushRtp(sps.data(), sps.size(), 10);
    const auto unit = pipeline.popAccessUnit();
    QVERIFY(unit.has_value());
    QCOMPARE(unit->timestamp, 1800u);
    // Both NALs in one access unit: start code + 5-byte SPS + start code + 5-byte IDR. The helper
    // writes a bare NAL type byte (0x07 and 0x05), which is all the keyframe test reads.
    QCOMPARE(unit->data.size(), std::size_t(18));
    QCOMPARE(unit->data[4], std::uint8_t(0x07));
    QCOMPARE(unit->data[13], std::uint8_t(0x05));
    QVERIFY(unit->keyframe);
    QCOMPARE(pipeline.lateDropped(), std::uint64_t(0));
}

void TestRtpReorder::pacedKeyframeLongerThanBufferMsCompletesIntact()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(30);

    // A 60-packet paced keyframe arriving over 75 ms (longer than the 30 ms jitter buffer) with no
    // newer frame behind it must never be expired by its own in-flight packets.
    for (int i = 0; i < 60; ++i) {
        const bool isLast = (i == 59);
        const std::int64_t arrivalMs = (i * 75) / 59;
        buffer.push(packet(static_cast<std::uint16_t>(1 + i), 900, isLast, {0x65, 0x01},
                           kH264PayloadType, arrivalMs));
    }

    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t(1));
    QVERIFY2(frames[0].complete, "paced keyframe was expired mid-arrival before its marker packet");
    QCOMPARE(frames[0].packets.size(), std::size_t(60));
    QCOMPARE(buffer.framesLost(), std::uint64_t(0));
    QCOMPARE(buffer.lateDropped(), std::uint64_t(0));
}

void TestRtpReorder::av1PipelineReordersRestoresRtxAndUpdatesBufferLive()
{
    constexpr std::uint8_t kAv1Pt = 45;
    constexpr std::uint8_t kAv1RtxPt = 46;
    ReceiveMediaPipeline pipeline(ReceiveCodec::AV1);
    QVERIFY(pipeline.codecSupported());
    QVERIFY(pipeline.codecRefusal().empty());
    pipeline.setBufferMs(100);
    pipeline.setRtxPayloadType(kAv1RtxPt, kAv1Pt);

    std::vector<std::vector<std::uint8_t>> sentFeedback;
    pipeline.setFeedbackSink(
        [&sentFeedback](std::vector<std::uint8_t> bytes) { sentFeedback.push_back(std::move(bytes)); });

    // Keyframe on seq 1 arrives out-of-band / triggers initial PLI once, releases immediately at buffer=0
    // or on due time at 100 ms. Here first test RTX repair on fragmented AV1 keyframe (seq 2 + seq 3).
    const std::vector<std::uint8_t> f1 = makeRtp(
        1, 900, true, kAv1Pt, {0x18, 0x0A, 0x03, 0x41, 0x42, 0x43});
    pipeline.pushRtp(f1.data(), f1.size(), 1000);
    QVERIFY(!pipeline.popAccessUnitAt(1050).has_value());
    const auto au1 = pipeline.popAccessUnitAt(1100);
    QVERIFY(au1.has_value());
    QVERIFY(au1->keyframe);
    QCOMPARE(au1->data, (std::vector<std::uint8_t>{0x0A, 0x03, 0x41, 0x42, 0x43}));

    // Fragmented frame 2 across seq 2 (Y=1, W=1) and seq 3 (Z=1, W=1): seq 3 arrives first, gap on 2.
    const std::vector<std::uint8_t> f2Part2 =
        makeRtp(3, 2400, true, kAv1Pt, {0x90, 0x43});
    pipeline.pushRtp(f2Part2.data(), f2Part2.size(), 1020);
    QVERIFY(pipeline.nackPacketsSent() >= 1);
    QVERIFY(!pipeline.popAccessUnitAt(1110).has_value());

    // Repair seq 2 via RTX (seq 500, apt=2) at t=1035, within the 100 ms buffer window.
    const std::vector<std::uint8_t> rtxPayload{0x00, 0x02, 0x58, 0x0A, 0x03, 0x41, 0x42};
    const std::vector<std::uint8_t> rtxPkt =
        makeRtp(500, 2400, false, kAv1RtxPt, rtxPayload, kSsrc + 1);
    pipeline.pushRtp(rtxPkt.data(), rtxPkt.size(), 1035);
    QCOMPARE(pipeline.rtxPacketsRestored(), std::uint64_t(1));

    // Frame 2 PTS delta is (2400-900)/90 = 16.67 ms -> due around 1000 + 17 + 100 = 1117 ms.
    QVERIFY(!pipeline.popAccessUnitAt(1110).has_value());
    const auto au2 = pipeline.popAccessUnitAt(1120);
    QVERIFY(au2.has_value());
    QVERIFY(au2->keyframe);
    QCOMPARE(au2->data, (std::vector<std::uint8_t>{0x0A, 0x03, 0x41, 0x42, 0x43}));

    // Live buffer change must apply immediately without reset.
    pipeline.setBufferMs(30);
    QCOMPARE(pipeline.bufferMs(), 30);
}

void TestRtpReorder::playoutBufferZeroMsReleasesImmediately()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(0);

    const std::vector<std::uint8_t> f1 = makeRtp(1, 900, true, kH264PayloadType, h264Nal(5));
    pipeline.pushRtp(f1.data(), f1.size(), 5000);
    const auto nextDelay = pipeline.nextReleaseDelayMs(5000);
    QVERIFY(nextDelay.has_value());
    QCOMPARE(*nextDelay, std::int64_t(0));
    const auto au1 = pipeline.popAccessUnitAt(5000);
    QVERIFY(au1.has_value());
    QCOMPARE(au1->timestamp, 900u);
}

void TestRtpReorder::playoutBufferSmoothsJitterBurstsAndUpdatesLive()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(30);

    // 60 fps = 1500 ticks per frame (16.67 ms).
    // Frame 1 arrives on time at t=1000. Scheduled release = 1000 + 30 = 1030.
    const std::vector<std::uint8_t> f1 = makeRtp(1, 9000, true, kH264PayloadType, h264Nal(5));
    pipeline.pushRtp(f1.data(), f1.size(), 1000);
    QVERIFY(!pipeline.popAccessUnitAt(1010).has_value());
    const auto delayBeforeDue = pipeline.nextReleaseDelayMs(1010);
    QVERIFY(delayBeforeDue.has_value());
    QCOMPARE(*delayBeforeDue, std::int64_t(20));
    QVERIFY(pipeline.popAccessUnitAt(1030).has_value());

    // Simulate network burst: Frames 2 (ts=10500) and 3 (ts=12000) arrive together at t=1042.
    // Expected release times: Frame 2 at 1000 + 16.67 + 30 = 1047, Frame 3 at 1000 + 33.33 + 30 = 1063.
    const std::vector<std::uint8_t> f2 = makeRtp(2, 10500, true, kH264PayloadType, h264Nal(1));
    const std::vector<std::uint8_t> f3 = makeRtp(3, 12000, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(f2.data(), f2.size(), 1042);
    pipeline.pushRtp(f3.data(), f3.size(), 1042);

    // Neither dumps immediately on arrival at t=1042.
    QVERIFY(!pipeline.popAccessUnitAt(1042).has_value());
    // Frame 2 releases at t=1048, while Frame 3 still waits smoothly until ~1063.
    const auto au2 = pipeline.popAccessUnitAt(1048);
    QVERIFY(au2.has_value());
    QCOMPARE(au2->timestamp, 10500u);
    QVERIFY(!pipeline.popAccessUnitAt(1055).has_value());
    const auto au3 = pipeline.popAccessUnitAt(1065);
    QVERIFY(au3.has_value());
    QCOMPARE(au3->timestamp, 12000u);

    // Raise buffer live to 250 ms and queue Frame 4 (ts=13500 -> +50 ms from anchor -> 1000+50+250 = 1300).
    pipeline.setBufferMs(250);
    const std::vector<std::uint8_t> f4 = makeRtp(4, 13500, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(f4.data(), f4.size(), 1050);
    QVERIFY(!pipeline.popAccessUnitAt(1200).has_value());

    // Lower buffer live back to 30 ms -> due time shifts down to 1080, releasing immediately at t=1200.
    pipeline.setBufferMs(30);
    const auto au4 = pipeline.popAccessUnitAt(1200);
    QVERIFY(au4.has_value());
    QCOMPARE(au4->timestamp, 13500u);
}

void TestRtpReorder::playoutBufferReanchorsAfterPauseAndFramerateChange()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(30);

    // Phase 1: 60 fps (1500 ticks / frame) starting at ts=9000, t=1000.
    for (int i = 0; i < 4; ++i) {
        const auto pkt = makeRtp(static_cast<std::uint16_t>(1 + i),
                                 static_cast<std::uint32_t>(9000 + i * 1500), true,
                                 kH264PayloadType, h264Nal(i == 0 ? 5 : 1));
        const std::int64_t t = 1000 + static_cast<std::int64_t>(std::llround(i * 16.67));
        pipeline.pushRtp(pkt.data(), pkt.size(), t);
        QVERIFY(pipeline.popAccessUnitAt(t + 31).has_value());
    }
    QVERIFY(pipeline.estimatedFrameIntervalMs() < 20.0);

    // Simulate stream temporarily taken down & brought back up after 1500 ms with a new timestamp base
    // and dropped to 30 fps (3000 ticks / frame). Must re-anchor to the new stream rather than wait for
    // the old clock, and adapt frame interval to ~33.3 ms.
    const std::int64_t restartAtMs = 2600;
    for (int i = 0; i < 4; ++i) {
        const auto pkt = makeRtp(static_cast<std::uint16_t>(100 + i),
                                 static_cast<std::uint32_t>(500000 + i * 3000), true,
                                 kH264PayloadType, h264Nal(i == 0 ? 5 : 1));
        const std::int64_t t = restartAtMs + static_cast<std::int64_t>(std::llround(i * 33.33));
        pipeline.pushRtp(pkt.data(), pkt.size(), t);
        // Must NOT release before its 30 ms buffer, and MUST release right at +30 ms.
        QVERIFY(!pipeline.popAccessUnitAt(t + 10).has_value());
        const auto au = pipeline.popAccessUnitAt(t + 31);
        QVERIFY(au.has_value());
        QCOMPARE(au->timestamp, static_cast<std::uint32_t>(500000 + i * 3000));
    }
    QVERIFY2(pipeline.estimatedFrameIntervalMs() > 28.0,
             "Expected frame interval estimator to adapt from 60 fps to 30 fps after rate drop");
}

void TestRtpReorder::playoutBufferDoesNotResetAnchorAtOneSecond()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(30);

    // Stream 61 continuous frames (0..60) up to the 1.0 second mark.
    for (int i = 0; i <= 60; ++i) {
        const auto pkt = makeRtp(static_cast<std::uint16_t>(1 + i),
                                 static_cast<std::uint32_t>(9000 + i * 1500), true,
                                 kH264PayloadType, h264Nal(i == 0 ? 5 : 1));
        const std::int64_t t = 1000 + static_cast<std::int64_t>(std::llround(i * 1500.0 / 90.0));
        pipeline.pushRtp(pkt.data(), pkt.size(), t);
        QVERIFY(pipeline.popAccessUnitAt(t + 31).has_value());
    }

    // Frame 61 (deltaMs = 1016.67 ms > 1000 ms) arrives 20 ms late (t=2037 instead of 2017).
    // If the playout anchor falsely reset at deltaMs > 1000 ms, dueMs would become 2037 + 30 = 2067;
    // with the fix, the existing RTP anchor keeps dueMs near 2017 + 30 = 2047.
    const auto f61 = makeRtp(62, static_cast<std::uint32_t>(9000 + 61 * 1500), true,
                             kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(f61.data(), f61.size(), 2037);
    QVERIFY(!pipeline.popAccessUnitAt(2040).has_value());
    const auto au61 = pipeline.popAccessUnitAt(2050);
    QVERIFY(au61.has_value());
    QCOMPARE(au61->timestamp, static_cast<std::uint32_t>(9000 + 61 * 1500));

    // Continue through 2.5 seconds (frame 149) verifying steady RTP-anchored release.
    for (int i = 62; i < 150; ++i) {
        const auto pkt = makeRtp(static_cast<std::uint16_t>(1 + i),
                                 static_cast<std::uint32_t>(9000 + i * 1500), true,
                                 kH264PayloadType, h264Nal(1));
        const std::int64_t t = 1000 + static_cast<std::int64_t>(std::llround(i * 1500.0 / 90.0));
        pipeline.pushRtp(pkt.data(), pkt.size(), t);
        QVERIFY(pipeline.popAccessUnitAt(t + 32).has_value());
    }
}

void TestRtpReorder::popAccessUnitAtPreservesPendingPliUntilFeedbackSenderBound()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(30);

    std::vector<std::vector<std::uint8_t>> sentFeedback;
    auto collectFeedback = [&](std::vector<std::uint8_t> bytes) {
        sentFeedback.push_back(std::move(bytes));
    };

    // Frame 1 at t=1000 establishes the SSRC and consumes the initial stream-start PLI.
    const auto f1 = makeRtp(1, 9000, true, kH264PayloadType, h264Nal(5));
    pipeline.pushBurstForTesting({f1}, collectFeedback, 1000);
    QVERIFY(pipeline.popAccessUnitAt(1030).has_value());
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t(1));
    sentFeedback.clear();

    // Frame 2 arrives at t=1500 with seq=3 missing, so it stays incomplete in the reorder buffer
    // until the 30 ms window expires.
    const auto f2a = makeRtp(2, 12000, false, kH264PayloadType, h264Nal(1));
    const auto f2c = makeRtp(4, 12000, true, kH264PayloadType, h264Nal(1));
    pipeline.pushBurstForTesting({f2a, f2c}, collectFeedback, 1500);
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t(1));
    sentFeedback.clear();

    // Pump thread expires the incomplete frame with no feedbackSender or test sink bound.
    // The raised PLI must remain queued rather than being discarded before the next RTP burst.
    QVERIFY(!pipeline.popAccessUnitAt(1535).has_value());
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t(1));

    // Next RTP burst binds feedbackSender and delivers the pending PLI.
    const auto f3 = makeRtp(5, 13500, true, kH264PayloadType, h264Nal(1));
    pipeline.pushBurstForTesting({f3}, collectFeedback, 1540);
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t(2));
    bool sawPli = false;
    for (const auto &rtcp : sentFeedback) {
        if (rtcp.size() >= 2 && rtcp[1] == 206 && (rtcp[0] & 0x1F) == 1) {
            sawPli = true;
        }
    }
    QVERIFY2(sawPli, "Expected PLI raised inside popAccessUnitAt() to be delivered on next RTP burst");
}

void TestRtpReorder::popAccessUnitAtNeverUsesTheTransientBurstSender()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(30);

    int senderCalls = 0;
    int senderCallsDuringNestedPop = -1;
    bool nestedPop = false;
    std::uint64_t keyframeRequestsAfterNestedPop = 0;
    auto sender = [&](std::vector<std::uint8_t> bytes) {
        ++senderCalls;
        if (nestedPop) {
            return;
        }
        nestedPop = true;
        // The test sink is the caller of the RTP burst, so the burst-scoped sender is bound right
        // now. A popAccessUnitAt() from the pump thread in exactly this window is the review t1 H3
        // race: it must not deliver through that sender. Expire a frame so it would want to.
        const int before = senderCalls;
        pipeline.popAccessUnitAt(1560);
        senderCallsDuringNestedPop = senderCalls - before;
        keyframeRequestsAfterNestedPop = pipeline.keyframeRequests();
        (void)bytes;
    };

    // Frame 1 at t=1000: establishes the stream and sends the start-of-stream PLI.
    const auto f1 = makeRtp(1, 9000, true, kH264PayloadType, h264Nal(5));
    pipeline.pushBurstForTesting({f1}, sender, 1000);
    QCOMPARE(pipeline.keyframeRequests(), std::uint64_t{1});

    // An incomplete frame at t=1500: seq 10 arrives, seq 11 is missing, seq 12 carries the marker.
    // Its NACK is what the sender callback sees; the frame itself expires at 1530.
    const auto f2a = makeRtp(10, 12000, false, kH264PayloadType, h264Nal(1));
    const auto f2c = makeRtp(12, 12000, true, kH264PayloadType, h264Nal(1));
    pipeline.pushBurstForTesting({f2a, f2c}, sender, 1500);
    QVERIFY2(senderCalls >= 1, "the gap must have produced feedback for the sender");
    QCOMPARE(senderCallsDuringNestedPop, 0);
    QCOMPARE(keyframeRequestsAfterNestedPop, std::uint64_t{1});
}

void TestRtpReorder::adaptiveRecoveryWaitsForHighRttRtxEvenWithZeroBuffer()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(0);
    buffer.setRecoveryFloorEnabled(true);
    buffer.setRttMs(280);
    buffer.setRtxPayloadType(kH264RtxPayloadType, kH264PayloadType);
    // Floor at RTT=280 ms is clamp((280 * 5) / 2 + 150, 150, 1400) = 850 ms.
    QCOMPARE(buffer.effectiveRecoveryWindowMs(), 850);

    // Paced 100 ms H.264 IDR FU-A keyframe: seq 10 at t=0, seq 11 missing, seq 12 marker at t=100.
    const std::vector<std::uint8_t> fuStart{0x7C, 0x85, 0x01, 0x02};
    const std::vector<std::uint8_t> fuMid{0x7C, 0x05, 0x03, 0x04};
    const std::vector<std::uint8_t> fuEnd{0x7C, 0x45, 0x05, 0x06};

    buffer.push(packet(10, 900, false, fuStart, kH264PayloadType, 0));
    buffer.push(packet(12, 900, true, fuEnd, kH264PayloadType, 100));
    QCOMPARE(buffer.takeNackSequenceNumbers(), (std::vector<std::uint16_t>{11}));
    QVERIFY(buffer.takeFrames().empty());

    // Subsequent P-frame arrives at t=105..500; adaptive recovery must NOT expire at buffer_ms=0.
    buffer.push(packet(13, 3900, true, {0x41, 0x01}, kH264PayloadType, 105));
    buffer.expire(500);
    QVERIFY(buffer.takeFrames().empty());
    QCOMPARE(buffer.framesLost(), std::uint64_t{0});

    // RTX restoration arrives 300 ms after the marker (t=400).
    // Verify RTX arrival inside the 680 ms wait window restores and completes the keyframe.
    buffer.pushRtx(rtxPacket(500, 900, false, 11, fuMid, kSsrc, 400));
    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t{2});
    QVERIFY(frames[0].complete);
    QCOMPARE(sequencesOf(frames[0]), (std::vector<std::uint16_t>{10, 11, 12}));
    QVERIFY(frames[1].complete);
    QCOMPARE(sequencesOf(frames[1]), (std::vector<std::uint16_t>{13}));
    QCOMPARE(buffer.framesLost(), std::uint64_t{0});
    QCOMPARE(buffer.rtxPacketsRestored(), std::uint64_t{1});
}

void TestRtpReorder::adaptiveRecoveryReNacksLostPacketsWhileWaiting()
{
    RtpReorderBuffer buffer;
    buffer.setBufferMs(0);
    buffer.setRecoveryFloorEnabled(true);
    buffer.setRttMs(280);
    // reNackInterval = clamp(280 + 50, 80, 350) = 330 ms; recoveryWindow = 850 ms.

    buffer.push(packet(10, 900, false, {0x65, 0x01}, kH264PayloadType, 0));
    buffer.push(packet(12, 900, true, {0x65, 0x03}, kH264PayloadType, 20));
    QCOMPARE(buffer.takeNackSequenceNumbers(), (std::vector<std::uint16_t>{11}));

    // Before the re-NACK interval elapses, no duplicate NACK is queued.
    buffer.expire(200);
    QVERIFY(buffer.takeNackSequenceNumbers().empty());

    // After 330 ms (first NACK was at t=20 -> t=350), one re-NACK is queued.
    buffer.expire(350);
    QCOMPARE(buffer.takeNackSequenceNumbers(), (std::vector<std::uint16_t>{11}));
    QVERIFY(buffer.takeFrames().empty());

    // Test up to 3 re-NACK retries on a higher RTT window (RTT=1000 -> window=1400, reNack=350).
    buffer.reset();
    buffer.setRttMs(1000);
    QCOMPARE(buffer.effectiveRecoveryWindowMs(), 1400);
    buffer.push(packet(1, 900, false, {0x65, 0x01}, kH264PayloadType, 0));
    buffer.push(packet(3, 900, true, {0x65, 0x03}, kH264PayloadType, 20));
    QCOMPARE(buffer.takeNackSequenceNumbers(), (std::vector<std::uint16_t>{2}));

    buffer.expire(370);   // retry 1
    QCOMPARE(buffer.takeNackSequenceNumbers(), (std::vector<std::uint16_t>{2}));
    buffer.expire(720);   // retry 2
    QCOMPARE(buffer.takeNackSequenceNumbers(), (std::vector<std::uint16_t>{2}));
    buffer.expire(1070);  // retry 3
    QCOMPARE(buffer.takeNackSequenceNumbers(), (std::vector<std::uint16_t>{2}));

    // 4th attempt before window expiry (t=1419) must not queue a 4th NACK (3-retry cap),
    // and at t=1420 it expires as incomplete.
    buffer.expire(1419);
    QVERIFY(buffer.takeNackSequenceNumbers().empty());
    buffer.expire(1420);
    const auto frames = buffer.takeFrames();
    QCOMPARE(frames.size(), std::size_t{1});
    QVERIFY(!frames[0].complete);
    QCOMPARE(buffer.framesLost(), std::uint64_t{1});
}

void TestRtpReorder::adaptiveRecoveryAddsZeroDelayToCompleteFrames()
{
    ReceiveMediaPipeline pipeline(ReceiveCodec::H264);
    pipeline.setBufferMs(0);
    pipeline.setRecoveryFloorEnabled(true);
    pipeline.setRttMs(280);

    const auto f1 = makeRtp(1, 900, true, kH264PayloadType, h264Nal(5));
    const auto f2 = makeRtp(2, 3900, true, kH264PayloadType, h264Nal(1));
    pipeline.pushRtp(f1.data(), f1.size(), 100);
    pipeline.pushRtp(f2.data(), f2.size(), 105);

    QCOMPARE(pipeline.nextReleaseDelayMs(100), std::optional<std::int64_t>{0});
    const auto u1 = pipeline.popAccessUnitAt(100);
    const auto u2 = pipeline.popAccessUnitAt(105);
    QVERIFY(u1.has_value());
    QVERIFY(u2.has_value());
    QVERIFY(u1->keyframe);
    QVERIFY(!u2->keyframe);
}

QTEST_MAIN(TestRtpReorder)
#include "test_rtp_reorder.moc"
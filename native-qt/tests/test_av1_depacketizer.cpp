#include <QtTest/QtTest>

#include <cstdint>
#include <string>
#include <vector>

#include "versus/receiver/av1_depacketizer.h"

using versus::receiver::Av1AccessUnit;
using versus::receiver::Av1Depacketizer;
using versus::receiver::RtpPacket;

namespace {

// Vector rows are copied from .research/0.3-receiver/av1-depacketizer-plan.md section 8, which
// refs/check-vectors.ps1 machine-checked against the WebRTC parse rules.

std::vector<std::uint8_t> bytes(std::initializer_list<int> values)
{
    std::vector<std::uint8_t> out;
    out.reserve(values.size());
    for (int value : values) {
        out.push_back(static_cast<std::uint8_t>(value));
    }
    return out;
}

std::string hex(const std::vector<std::uint8_t> &data)
{
    static const char *digits = "0123456789ABCDEF";
    std::string out;
    for (std::uint8_t byte : data) {
        if (!out.empty()) {
            out.push_back(' ');
        }
        out.push_back(digits[(byte >> 4) & 0xF]);
        out.push_back(digits[byte & 0xF]);
    }
    return out;
}

// One temporal unit, packets in sequence order, last packet marked unless told otherwise.
std::vector<RtpPacket> unit(std::uint32_t timestamp, std::vector<std::vector<std::uint8_t>> payloads)
{
    std::vector<RtpPacket> packets;
    std::uint16_t sequence = 100;
    for (std::size_t index = 0; index < payloads.size(); ++index) {
        RtpPacket packet;
        packet.sequenceNumber = static_cast<std::uint16_t>(sequence + index);
        packet.timestamp = timestamp;
        packet.payloadType = 96;
        packet.marker = index + 1 == payloads.size();
        packet.data = payloads[index];
        packets.push_back(std::move(packet));
    }
    return packets;
}

std::optional<Av1AccessUnit> pushAll(Av1Depacketizer &depacketizer, std::vector<RtpPacket> packets)
{
    std::optional<Av1AccessUnit> result;
    for (auto &packet : packets) {
        depacketizer.push(packet);
        if (auto ready = depacketizer.pop()) {
            result = std::move(ready);
        }
    }
    return result;
}

}  // namespace

// AV1 over RTP has no payload descriptor: the payload is one aggregation header byte plus OBU
// elements, and that header must never reach the decoder. The dependency descriptor is an RTP
// header extension and is deliberately not parsed here.
class TestAv1Depacketizer : public QObject {
    Q_OBJECT

  private slots:
    // The 13-row vector table.
    void singleObuWithSizeField();
    void singleObuWithoutSizeField();
    void twoObusLastWithoutLength();
    void wZeroEveryElementHasLength();
    void fragmentedObuAcrossThreePackets();
    void midFrameLossRejectsTheUnit();
    void keyframeStartCannotBeAFragment();
    void headerOnlyPacketIsAnEmptyObu();
    void truncatedLeb128Rejects();
    void fragmentSizeBeyondThePayloadRejects();
    void obuSizeMismatchRejects();
    void dependencyDescriptorPresenceDoesNotChangeTheAccessUnit();
    void continuationWithoutAPredecessorRejects();

    // Boundaries and state.
    void markerEndsTheUnit();
    void timestampChangeEndsThePreviousUnit();
    void flushEmitsThePendingUnit();
    void rejectedUnitRequestsAKeyframe();
    void resetForgetsPendingState();
    void poisonsTheRestOfTheTemporalUnit();
    void headerOnlyPacketAfterAValidObuDropsTheUnit();
    void wirePacketsAreReadThroughTheirPayloadOffset();
    void paddingIsNotPartOfThePayload();
    void paddingOnlyPacketOnNewTimestampFinalizesPreviousAndPoisonsNew();
};

void TestAv1Depacketizer::singleObuWithSizeField()
{
    Av1Depacketizer depacketizer;
    const auto accessUnit = pushAll(depacketizer, unit(9000, {bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43})}));
    QVERIFY(accessUnit.has_value());
    QCOMPARE(QString::fromStdString(hex(accessUnit->data)), QStringLiteral("0A 03 41 42 43"));
    QCOMPARE(accessUnit->timestamp, std::uint32_t{9000});
}

void TestAv1Depacketizer::singleObuWithoutSizeField()
{
    // Senders clear obu_has_size_field (spec 4.5), so the depacketizer has to add it: 0x18|0x02 with
    // a leb128 payload size of 2.
    Av1Depacketizer depacketizer;
    const auto accessUnit = pushAll(depacketizer, unit(9001, {bytes({0x10, 0x18, 0x11, 0x22})}));
    QVERIFY(accessUnit.has_value());
    QCOMPARE(QString::fromStdString(hex(accessUnit->data)), QStringLiteral("1A 02 11 22"));
}

void TestAv1Depacketizer::twoObusLastWithoutLength()
{
    Av1Depacketizer depacketizer;
    const auto accessUnit =
        pushAll(depacketizer, unit(9002, {bytes({0x20, 0x04, 0x1A, 0x02, 0x11, 0x22, 0x22, 0x01, 0x33})}));
    QVERIFY(accessUnit.has_value());
    QCOMPARE(QString::fromStdString(hex(accessUnit->data)), QStringLiteral("1A 02 11 22 22 01 33"));
}

void TestAv1Depacketizer::wZeroEveryElementHasLength()
{
    Av1Depacketizer depacketizer;
    const auto accessUnit = pushAll(
        depacketizer, unit(9003, {bytes({0x00, 0x04, 0x1A, 0x02, 0x11, 0x22, 0x03, 0x22, 0x01, 0x33})}));
    QVERIFY(accessUnit.has_value());
    QCOMPARE(QString::fromStdString(hex(accessUnit->data)), QStringLiteral("1A 02 11 22 22 01 33"));
}

void TestAv1Depacketizer::fragmentedObuAcrossThreePackets()
{
    Av1Depacketizer depacketizer;
    const auto accessUnit = pushAll(depacketizer, unit(9004, {
        bytes({0x58, 0x0A, 0x03}),  // N=1, Y=1: starts a coded video sequence, more to come
        bytes({0xD0, 0x41}),        // Z=1, Y=1: continues
        bytes({0x90, 0x42, 0x43}),  // Z=1, ends
    }));
    QVERIFY(accessUnit.has_value());
    QCOMPARE(QString::fromStdString(hex(accessUnit->data)), QStringLiteral("0A 03 41 42 43"));
    QVERIFY(accessUnit->keyframe);
}

void TestAv1Depacketizer::midFrameLossRejectsTheUnit()
{
    // The middle packet of the fragment is missing: the reassembled OBU declares size 3 but carries
    // two bytes, so the unit is rejected instead of emitted short.
    Av1Depacketizer depacketizer;
    const auto accessUnit = pushAll(depacketizer, unit(9005, {
        bytes({0x50, 0x0A, 0x03}),
        bytes({0x90, 0x42, 0x43}),
    }));
    QVERIFY(!accessUnit.has_value());
    QVERIFY(depacketizer.droppedAccessUnits() >= 1);
}

void TestAv1Depacketizer::keyframeStartCannotBeAFragment()
{
    Av1Depacketizer depacketizer;
    const auto accessUnit = pushAll(depacketizer, unit(9006, {bytes({0x88, 0x0A, 0x03})}));
    QVERIFY(!accessUnit.has_value());
    QVERIFY(depacketizer.droppedAccessUnits() >= 1);
}

void TestAv1Depacketizer::headerOnlyPacketIsAnEmptyObu()
{
    Av1Depacketizer depacketizer;
    const auto accessUnit = pushAll(depacketizer, unit(9007, {bytes({0x10})}));
    QVERIFY(!accessUnit.has_value());
    QVERIFY(depacketizer.droppedAccessUnits() >= 1);
}

void TestAv1Depacketizer::truncatedLeb128Rejects()
{
    Av1Depacketizer depacketizer;
    const auto accessUnit = pushAll(depacketizer, unit(9008, {bytes({0x20, 0xFF})}));
    QVERIFY(!accessUnit.has_value());
    QVERIFY(depacketizer.droppedAccessUnits() >= 1);
}

void TestAv1Depacketizer::fragmentSizeBeyondThePayloadRejects()
{
    Av1Depacketizer depacketizer;
    const auto accessUnit = pushAll(depacketizer, unit(9009, {bytes({0x20, 0x09, 0x41, 0x42, 0x43})}));
    QVERIFY(!accessUnit.has_value());
    QVERIFY(depacketizer.droppedAccessUnits() >= 1);
}

void TestAv1Depacketizer::obuSizeMismatchRejects()
{
    Av1Depacketizer depacketizer;
    const auto accessUnit = pushAll(depacketizer, unit(9010, {bytes({0x10, 0x0A, 0x05, 0x41, 0x42, 0x43})}));
    QVERIFY(!accessUnit.has_value());
    QVERIFY(depacketizer.droppedAccessUnits() >= 1);
}

void TestAv1Depacketizer::dependencyDescriptorPresenceDoesNotChangeTheAccessUnit()
{
    // The dependency descriptor lives in the RTP header extension; the payload of this row is
    // byte-identical to singleObuWithSizeField, and no DD-aware field exists on the class at all.
    Av1Depacketizer depacketizer;
    RtpPacket packet;
    packet.sequenceNumber = 200;
    packet.timestamp = 9011;
    packet.payloadType = 96;
    packet.marker = true;
    packet.data = bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43});
    depacketizer.push(packet);
    const auto accessUnit = depacketizer.pop();
    QVERIFY(accessUnit.has_value());
    QCOMPARE(QString::fromStdString(hex(accessUnit->data)), QStringLiteral("0A 03 41 42 43"));
}

void TestAv1Depacketizer::continuationWithoutAPredecessorRejects()
{
    Av1Depacketizer depacketizer;
    const auto accessUnit = pushAll(depacketizer, unit(9012, {bytes({0x90, 0x41})}));
    QVERIFY(!accessUnit.has_value());
    QVERIFY(depacketizer.droppedAccessUnits() >= 1);
}

void TestAv1Depacketizer::markerEndsTheUnit()
{
    Av1Depacketizer depacketizer;
    RtpPacket packet;
    packet.sequenceNumber = 300;
    packet.timestamp = 9013;
    packet.data = bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43});
    packet.marker = false;
    depacketizer.push(packet);
    // No marker and no new timestamp yet: nothing is ready.
    QVERIFY(!depacketizer.pop().has_value());

    // A second packet of the same temporal unit, this one with the marker: both OBUs belong to the
    // unit and it becomes ready only now.
    RtpPacket last = packet;
    last.sequenceNumber = 301;
    last.marker = true;
    last.data = bytes({0x10, 0x18, 0x11, 0x22});
    depacketizer.push(last);
    const auto accessUnit = depacketizer.pop();
    QVERIFY(accessUnit.has_value());
    QCOMPARE(QString::fromStdString(hex(accessUnit->data)), QStringLiteral("0A 03 41 42 43 1A 02 11 22"));
}

void TestAv1Depacketizer::timestampChangeEndsThePreviousUnit()
{
    // The marker packet is lost; the next timestamp is the documented fallback (spec 4.2).
    Av1Depacketizer depacketizer;
    RtpPacket first;
    first.sequenceNumber = 400;
    first.timestamp = 9014;
    first.marker = false;
    first.data = bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43});
    depacketizer.push(first);
    QVERIFY(!depacketizer.pop().has_value());

    RtpPacket second;
    second.sequenceNumber = 401;
    second.timestamp = 9015;
    second.marker = true;
    second.data = bytes({0x10, 0x18, 0x11, 0x22});
    depacketizer.push(second);

    const auto previous = depacketizer.pop();
    QVERIFY(previous.has_value());
    QCOMPARE(previous->timestamp, std::uint32_t{9014});
    QCOMPARE(QString::fromStdString(hex(previous->data)), QStringLiteral("0A 03 41 42 43"));
    const auto current = depacketizer.pop();
    QVERIFY(current.has_value());
    QCOMPARE(QString::fromStdString(hex(current->data)), QStringLiteral("1A 02 11 22"));
}

void TestAv1Depacketizer::flushEmitsThePendingUnit()
{
    Av1Depacketizer depacketizer;
    RtpPacket packet;
    packet.sequenceNumber = 500;
    packet.timestamp = 9016;
    packet.marker = false;
    packet.data = bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43});
    depacketizer.push(packet);
    QVERIFY(!depacketizer.pop().has_value());
    depacketizer.flush();
    const auto accessUnit = depacketizer.pop();
    QVERIFY(accessUnit.has_value());
    QCOMPARE(QString::fromStdString(hex(accessUnit->data)), QStringLiteral("0A 03 41 42 43"));
}

void TestAv1Depacketizer::rejectedUnitRequestsAKeyframe()
{
    Av1Depacketizer depacketizer;
    pushAll(depacketizer, unit(9017, {bytes({0x88, 0x0A, 0x03})}));
    QVERIFY(depacketizer.takeKeyframeRequest());
    QVERIFY(!depacketizer.takeKeyframeRequest());
}

void TestAv1Depacketizer::resetForgetsPendingState()
{
    Av1Depacketizer depacketizer;
    RtpPacket packet;
    packet.sequenceNumber = 600;
    packet.timestamp = 9018;
    packet.data = bytes({0x58, 0x0A, 0x03});  // Y=1, so a continuation is expected next
    depacketizer.push(packet);
    depacketizer.reset();
    QVERIFY(!depacketizer.pop().has_value());
    // After a reset the continuity expectation is gone, so a fresh unit parses normally.
    const auto accessUnit = pushAll(depacketizer, unit(9019, {bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43})}));
    QVERIFY(accessUnit.has_value());
}

void TestAv1Depacketizer::poisonsTheRestOfTheTemporalUnit()
{
    // Review 02#6: a unit that fails mid-way must not leak its tail. The old rejectPending() cleared all
    // state, so a trailing packet of the same timestamp (Z=0, no marker yet) started a fresh unit and the
    // partial tail was emitted as a valid access unit.
    Av1Depacketizer depacketizer;
    RtpPacket first;
    first.sequenceNumber = 700;
    first.timestamp = 9100;
    first.marker = false;
    first.data = bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43});  // one valid OBU, unit continues
    depacketizer.push(first);

    RtpPacket malformed = first;
    malformed.sequenceNumber = 701;
    malformed.data = bytes({0x90, 0x41});  // Z=1 with no fragment in progress: rejected mid-unit
    depacketizer.push(malformed);
    QCOMPARE(depacketizer.droppedAccessUnits(), std::uint64_t{1});

    RtpPacket tail = first;
    tail.sequenceNumber = 702;
    tail.data = bytes({0x10, 0x18, 0x11, 0x22});  // same timestamp, no marker: the old code emitted this
    depacketizer.push(tail);
    QVERIFY2(!depacketizer.pop().has_value(), "a poisoned unit must not emit its tail");

    // The marker packet ends the poisoned unit; the next timestamp is a clean unit and decodes normally.
    RtpPacket endOfUnit = first;
    endOfUnit.sequenceNumber = 703;
    endOfUnit.marker = true;
    endOfUnit.data = bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43});
    depacketizer.push(endOfUnit);
    QVERIFY(!depacketizer.pop().has_value());

    RtpPacket next;
    next.sequenceNumber = 704;
    next.timestamp = 9101;
    next.marker = true;
    next.data = bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43});
    depacketizer.push(next);
    const auto recovered = depacketizer.pop();
    QVERIFY(recovered.has_value());
    QCOMPARE(recovered->timestamp, std::uint32_t{9101});
    QCOMPARE(QString::fromStdString(hex(recovered->data)), QStringLiteral("0A 03 41 42 43"));
    QCOMPARE(depacketizer.droppedAccessUnits(), std::uint64_t{1});
}

void TestAv1Depacketizer::headerOnlyPacketAfterAValidObuDropsTheUnit()
{
    // Same finding, second half: a 1-byte header-only packet used to return early when W == 1, so a unit
    // that already held an OBU emitted it on the marker instead of dropping the unit.
    Av1Depacketizer depacketizer;
    RtpPacket first;
    first.sequenceNumber = 710;
    first.timestamp = 9200;
    first.marker = false;
    first.data = bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43});
    depacketizer.push(first);

    RtpPacket headerOnly = first;
    headerOnly.sequenceNumber = 711;
    headerOnly.marker = true;
    headerOnly.data = bytes({0x10});  // declares an empty OBU: the unit cannot be assembled
    depacketizer.push(headerOnly);

    QVERIFY(!depacketizer.pop().has_value());
    QVERIFY(depacketizer.droppedAccessUnits() >= 1);
}

void TestAv1Depacketizer::wirePacketsAreReadThroughTheirPayloadOffset()
{
    // Review 02#7: RtpPacket::data is the whole packet, header included, but push() read data[0] as the
    // AV1 aggregation header - so a packet straight off the wire began with 0x80 (V=2) and was rejected as
    // Z=1. The offset is now explicit, and this asserts push() honours it. parseRtpPacket(), which is what
    // fills it, is asserted in test_rtp_reorder.cpp because that target links it.
    const std::vector<std::uint8_t> payload = bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43});
    RtpPacket packet;
    packet.sequenceNumber = 720;
    packet.timestamp = 9300;
    packet.marker = true;
    packet.data = {0x80, 0xE0, 0x00, 0x2C, 0x00, 0x00, 0x23, 0x2C, 0xDE, 0xAD, 0xBE, 0xEF};
    packet.data.insert(packet.data.end(), payload.begin(), payload.end());
    packet.payloadOffset = 12;

    Av1Depacketizer depacketizer;
    depacketizer.push(packet);
    const auto accessUnit = depacketizer.pop();
    QVERIFY2(accessUnit.has_value(),
             "a packet with a 12-byte RTP header must be parsed from its payload, not from byte 0");
    QCOMPARE(QString::fromStdString(hex(accessUnit->data)), QStringLiteral("0A 03 41 42 43"));
}

void TestAv1Depacketizer::paddingIsNotPartOfThePayload()
{
    // RFC 3550 padding: the P bit is set and the last byte counts the trailing bytes, itself included. The
    // padding must not reach the OBU accumulator, or every padded packet would fail its size field.
    const std::vector<std::uint8_t> payload = bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43});
    RtpPacket packet;
    packet.sequenceNumber = 721;
    packet.timestamp = 9301;
    packet.marker = true;
    packet.data = {0xA0, 0x60, 0x00, 0x2D, 0x00, 0x00, 0x23, 0x2D, 0xDE, 0xAD, 0xBE, 0xEF};
    packet.data.insert(packet.data.end(), payload.begin(), payload.end());
    packet.data.insert(packet.data.end(), {0x00, 0x00, 0x00, 0x04});  // 4 padding bytes, last one counts them
    packet.payloadOffset = 12;
    packet.paddingBytes = 4;

    Av1Depacketizer depacketizer;
    depacketizer.push(packet);
    const auto accessUnit = depacketizer.pop();
    QVERIFY(accessUnit.has_value());
    QCOMPARE(QString::fromStdString(hex(accessUnit->data)), QStringLiteral("0A 03 41 42 43"));
}

void TestAv1Depacketizer::paddingOnlyPacketOnNewTimestampFinalizesPreviousAndPoisonsNew()
{
    // A valid markerless unit at T1 followed by an empty/padding-only packet at T2 must finalize
    // T1 (not drop it) and poison T2 so trailing packets of T2 cannot emit a partial unit.
    Av1Depacketizer depacketizer;
    RtpPacket t1;
    t1.sequenceNumber = 800;
    t1.timestamp = 10000;
    t1.marker = false;
    t1.data = bytes({0x10, 0x0A, 0x03, 0x41, 0x42, 0x43});
    depacketizer.push(t1);

    RtpPacket emptyT2;
    emptyT2.sequenceNumber = 801;
    emptyT2.timestamp = 13000;
    emptyT2.marker = false;
    emptyT2.data = {0xA0, 0x60, 0x00, 0x2D, 0x00, 0x00, 0x23, 0x2D, 0xDE, 0xAD, 0xBE, 0xEF,
                    0x00, 0x00, 0x00, 0x04};
    emptyT2.payloadOffset = 12;
    emptyT2.paddingBytes = 4;  // payloadLength == 0
    depacketizer.push(emptyT2);

    const auto finalizedT1 = depacketizer.pop();
    QVERIFY2(finalizedT1.has_value(), "T1 must be finalized before rejecting empty T2");
    QCOMPARE(finalizedT1->timestamp, std::uint32_t{10000});
    QCOMPARE(depacketizer.droppedAccessUnits(), std::uint64_t{1});

    // A trailing packet for poisoned T2 must be dropped without emitting or double-counting.
    RtpPacket tailT2;
    tailT2.sequenceNumber = 802;
    tailT2.timestamp = 13000;
    tailT2.marker = true;
    tailT2.data = bytes({0x10, 0x0A, 0x02, 0x44, 0x45});
    depacketizer.push(tailT2);
    QVERIFY(!depacketizer.pop().has_value());
    QCOMPARE(depacketizer.droppedAccessUnits(), std::uint64_t{1});
}
QTEST_MAIN(TestAv1Depacketizer)
#include "test_av1_depacketizer.moc"

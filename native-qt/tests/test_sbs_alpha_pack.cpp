#include <QtTest/QtTest>

#include "versus/video/sbs_alpha_pack.h"

#include <cstdint>
#include <vector>

// The SBS packed frame is what the OBS shader in receiver/ expects:
//   encoded frame = 2W x H
//   LEFT  half (x = 0 .. W-1)     : colour, STRAIGHT (unassociated) alpha
//   RIGHT half (x = W .. 2W-1)    : alpha mask as greyscale, R = G = B = alpha
// The encoded frame is opaque, so the A byte is 255 on both halves. It is not
// transmitted by an alpha-less codec; it exists so the buffer is unambiguous
// if it is ever previewed or inspected.
//
// The colour half is straight alpha because the publisher normalises it: the
// receiver shader applies no colour maths to a current stream, and its legacy
// "un-premultiply colour" toggle is an escape hatch for pre-normalisation
// streams only. packSideBySideAlphaBgra() is the low-level primitive that copies
// whatever colour it is handed; packStraightAlphaSideBySideBgra() is the publisher
// entry point that produces the wire format, and it is the one the app calls.

class TestSbsAlphaPack : public QObject {
    Q_OBJECT

  private slots:
    void testPacksColourLeftAndAlphaRight();
    void testPackerCopiesColourBytesVerbatim();
    void testHonoursSourceStridePadding();
    void testRejectsInvalidInput();
    void testPackedWidthDoublesOnlyWhenPacking();
    void testOpaqueSourceProducesFlatWhiteMask();
    void testDetectsStraightAlphaFromASingleViolation();
    void testDetectorHonoursSourceStride();
    void testUnpremultiplyLeavesTransparentPixelsUntouched();
    void testAlphaHelpersRejectInvalidInput();
    void testDetectsOnlyProvenStraightAlpha();
    void testPackedColourHalfIsStraightAlpha();
};

namespace {

// 2x2 source, tightly packed (stride = 8).
// Pixel layout is BGRA.
std::vector<uint8_t> makeTwoByTwoSource() {
    return {
        10, 20, 30, 40,    50, 60, 70, 80,      // row 0
        90, 100, 110, 120, 130, 140, 150, 160,  // row 1
    };
}

int byteAt(const std::vector<uint8_t> &buf, int x, int y, int packedWidth, int channel) {
    const size_t index =
        static_cast<size_t>(y) * static_cast<size_t>(packedWidth) * 4u +
        static_cast<size_t>(x) * 4u +
        static_cast<size_t>(channel);
    if (index >= buf.size()) {
        return -1;
    }
    return static_cast<int>(buf[index]);
}

constexpr int kBlue = 0;
constexpr int kGreen = 1;
constexpr int kRed = 2;
constexpr int kAlpha = 3;

}  // namespace

void TestSbsAlphaPack::testPacksColourLeftAndAlphaRight() {
    const std::vector<uint8_t> source = makeTwoByTwoSource();
    std::vector<uint8_t> packed;

    QVERIFY(versus::video::packSideBySideAlphaBgra(
        source.data(), source.size(), 2, 2, 8, packed));

    // Output geometry: doubled width, same height, 4 bytes per pixel.
    QCOMPARE(packed.size(), static_cast<size_t>(4 * 2 * 4));

    constexpr int packedWidth = 4;

    // LEFT half carries the colour, at its original position.
    QCOMPARE(byteAt(packed, 0, 0, packedWidth, kBlue), 10);
    QCOMPARE(byteAt(packed, 0, 0, packedWidth, kGreen), 20);
    QCOMPARE(byteAt(packed, 0, 0, packedWidth, kRed), 30);
    QCOMPARE(byteAt(packed, 1, 0, packedWidth, kBlue), 50);
    QCOMPARE(byteAt(packed, 0, 1, packedWidth, kBlue), 90);
    QCOMPARE(byteAt(packed, 1, 1, packedWidth, kRed), 150);

    // RIGHT half carries the alpha, greyscale in all three colour channels,
    // horizontally aligned with the colour pixel it belongs to.
    QCOMPARE(byteAt(packed, 2, 0, packedWidth, kRed), 40);
    QCOMPARE(byteAt(packed, 2, 0, packedWidth, kGreen), 40);
    QCOMPARE(byteAt(packed, 2, 0, packedWidth, kBlue), 40);
    QCOMPARE(byteAt(packed, 3, 0, packedWidth, kRed), 80);
    QCOMPARE(byteAt(packed, 2, 1, packedWidth, kRed), 120);
    QCOMPARE(byteAt(packed, 3, 1, packedWidth, kRed), 160);

    // The mask must be neutral, not a copy of the colour: chroma stays at the
    // alpha value and never picks up the colour pixel's blue/red difference.
    QCOMPARE(byteAt(packed, 2, 0, packedWidth, kBlue),
             byteAt(packed, 2, 0, packedWidth, kRed));
}

void TestSbsAlphaPack::testPackerCopiesColourBytesVerbatim() {
    // A dim colour at reduced alpha - the shape a premultiplied sender would
    // produce. B=4, G=8, R=12, A=51 is roughly (20,40,60) at 20% opacity.
    const std::vector<uint8_t> source = {4, 8, 12, 51};
    std::vector<uint8_t> packed;

    QVERIFY(versus::video::packSideBySideAlphaBgra(
        source.data(), source.size(), 1, 1, 4, packed));

    // This primitive is association-agnostic: it copies the colour bytes it is
    // handed, for good or ill. Normalising to the straight-alpha wire format is
    // the publisher's job and happens before this call, in
    // packStraightAlphaSideBySideBgra(). The receiver applies no colour maths to
    // a current stream, which is the point of normalising on the publisher.
    QCOMPARE(byteAt(packed, 0, 0, 2, kBlue), 4);
    QCOMPARE(byteAt(packed, 0, 0, 2, kGreen), 8);
    QCOMPARE(byteAt(packed, 0, 0, 2, kRed), 12);

    // And the alpha travels separately in the right half.
    QCOMPARE(byteAt(packed, 1, 0, 2, kRed), 51);
}

void TestSbsAlphaPack::testHonoursSourceStridePadding() {
    // Source rows padded to 12 bytes; the extra 4 bytes are not pixel data and
    // must never be read as colour.
    const std::vector<uint8_t> padded = {
        10, 20, 30, 40,   50, 60, 70, 80,   0xEE, 0xEE, 0xEE, 0xEE,
        90, 100, 110, 120, 130, 140, 150, 160, 0xEE, 0xEE, 0xEE, 0xEE,
    };
    std::vector<uint8_t> packed;

    QVERIFY(versus::video::packSideBySideAlphaBgra(
        padded.data(), padded.size(), 2, 2, 12, packed));

    constexpr int packedWidth = 4;
    QCOMPARE(byteAt(packed, 0, 0, packedWidth, kBlue), 10);
    QCOMPARE(byteAt(packed, 1, 0, packedWidth, kRed), 70);
    QCOMPARE(byteAt(packed, 2, 0, packedWidth, kRed), 40);
    QCOMPARE(byteAt(packed, 0, 1, packedWidth, kBlue), 90);
    QCOMPARE(byteAt(packed, 3, 1, packedWidth, kRed), 160);
}

void TestSbsAlphaPack::testRejectsInvalidInput() {
    std::vector<uint8_t> packed;
    const std::vector<uint8_t> source = makeTwoByTwoSource();

    // Null source.
    QVERIFY(!versus::video::packSideBySideAlphaBgra(
        nullptr, source.size(), 2, 2, 8, packed));

    // Non-positive dimensions.
    QVERIFY(!versus::video::packSideBySideAlphaBgra(
        source.data(), source.size(), 0, 2, 8, packed));
    QVERIFY(!versus::video::packSideBySideAlphaBgra(
        source.data(), source.size(), 2, 0, 8, packed));
    QVERIFY(!versus::video::packSideBySideAlphaBgra(
        source.data(), source.size(), -2, 2, 8, packed));

    // Stride too small to hold a row of pixels.
    QVERIFY(!versus::video::packSideBySideAlphaBgra(
        source.data(), source.size(), 2, 2, 7, packed));

    // Buffer smaller than stride * height.
    QVERIFY(!versus::video::packSideBySideAlphaBgra(
        source.data(), 15, 2, 2, 8, packed));
}

void TestSbsAlphaPack::testPackedWidthDoublesOnlyWhenPacking() {
    using versus::video::AlphaPacking;
    using versus::video::packedWidth;

    QCOMPARE(packedWidth(1920, AlphaPacking::None), 1920);
    QCOMPARE(packedWidth(1920, AlphaPacking::SideBySideHorizontal), 3840);
    QCOMPARE(packedWidth(1280, AlphaPacking::SideBySideHorizontal), 2560);
    // A packed width is always even, which NV12 4:2:0 requires, for any
    // base width - including an odd one.
    QCOMPARE(packedWidth(1919, AlphaPacking::SideBySideHorizontal) % 2, 0);
}

void TestSbsAlphaPack::testOpaqueSourceProducesFlatWhiteMask() {
    // A window/camera source has alpha 255 on every pixel. The mask half must
    // then be uniformly 255, and the colour half must be untouched.
    const std::vector<uint8_t> opaque = {1, 2, 3, 255, 4, 5, 6, 255};
    std::vector<uint8_t> packed;
    QVERIFY(versus::video::packSideBySideAlphaBgra(
        opaque.data(), opaque.size(), 2, 1, 8, packed));

    QCOMPARE(byteAt(packed, 2, 0, 4, kRed), 255);
    QCOMPARE(byteAt(packed, 3, 0, 4, kRed), 255);
    QCOMPARE(byteAt(packed, 0, 0, 4, kRed), 3);
    QCOMPARE(byteAt(packed, 0, 0, 4, kAlpha), 255);
}

void TestSbsAlphaPack::testDetectsStraightAlphaFromASingleViolation() {
    // Premultiplied alpha cannot produce a colour channel above its own alpha,
    // so ONE pixel with max(R,G,B) > A proves straight (unassociated) alpha.
    // Pixel 2 is B=G=R=200 with A=100.
    const std::vector<uint8_t> oneViolation = {
        10, 10, 10, 100,    20, 20, 20, 100,
        200, 200, 200, 100, 30, 30, 30, 100,
    };
    QVERIFY(versus::video::isStraightAlphaBgra(
        oneViolation.data(), oneViolation.size(), 4, 1, 16));

    // A fully premultiplied frame: no channel rises above alpha. The detector
    // returns false, but that is NOT proof of premultiplication - it means only
    // that no violation was found.
    const std::vector<uint8_t> premultiplied = {50, 50, 50, 100, 50, 50, 50, 100};
    QVERIFY(!versus::video::isStraightAlphaBgra(
        premultiplied.data(), premultiplied.size(), 2, 1, 8));

    // The measured Warudo background: every pixel is A = 0 with RGB = 0. This
    // satisfies the premultiplied invariant, so the detector must not report
    // straight alpha by accident.
    const std::vector<uint8_t> transparentBlack = {0, 0, 0, 0, 0, 0, 0, 0};
    QVERIFY(!versus::video::isStraightAlphaBgra(
        transparentBlack.data(), transparentBlack.size(), 2, 1, 8));
}

void TestSbsAlphaPack::testDetectorHonoursSourceStride() {
    // Compliant frame, rows padded to 12 bytes. The padding is deliberately
    // shaped like a straight-alpha violation (A = 0 with colour above it), so a
    // detector that walked the buffer tightly instead of by stride would report
    // straight alpha for a premultiplied frame.
    const std::vector<uint8_t> padded = {
        50, 50, 50, 100, 50, 50, 50, 100, 0xFF, 0xFF, 0xFF, 0x00,
        50, 50, 50, 100, 50, 50, 50, 100, 0xFF, 0xFF, 0xFF, 0x00,
    };
    QVERIFY(!versus::video::isStraightAlphaBgra(
        padded.data(), padded.size(), 2, 2, 12));

    // A violation on a later row is still found, and blue alone is enough:
    // B=255 with A=10.
    const std::vector<uint8_t> lateViolation = {
        10, 10, 10, 100, 20, 20, 20, 100,
        30, 30, 30, 100, 255, 0, 0, 10,
    };
    QVERIFY(versus::video::isStraightAlphaBgra(
        lateViolation.data(), lateViolation.size(), 2, 2, 8));
}

void TestSbsAlphaPack::testUnpremultiplyLeavesTransparentPixelsUntouched() {
    // 50 * 255 / 200 = 63.75, truncated to 63 by integer division.
    std::vector<uint8_t> dim = {50, 50, 50, 200};
    versus::video::unpremultiplyBgraInPlace(dim.data(), 1);
    QCOMPARE(static_cast<int>(dim[0]), 63);
    QCOMPARE(static_cast<int>(dim[1]), 63);
    QCOMPARE(static_cast<int>(dim[2]), 63);
    // Alpha is not a colour channel and is not divided.
    QCOMPARE(static_cast<int>(dim[3]), 200);

    // Un-premultiplying cannot exceed full intensity: 100 * 255 / 100 = 255.
    std::vector<uint8_t> full = {100, 100, 100, 100};
    versus::video::unpremultiplyBgraInPlace(full.data(), 1);
    QCOMPARE(static_cast<int>(full[0]), 255);
    QCOMPARE(static_cast<int>(full[1]), 255);
    QCOMPARE(static_cast<int>(full[2]), 255);

    // A channel already above its alpha divides past 255; the result is clamped
    // rather than wrapped: 200 * 255 / 100 = 510 -> 255.
    std::vector<uint8_t> over = {200, 200, 200, 100};
    versus::video::unpremultiplyBgraInPlace(over.data(), 1);
    QCOMPARE(static_cast<int>(over[0]), 255);

    // A fully transparent pixel with non-zero colour is meaningless to divide:
    // the divisor is max(A, 1) = 1, so the pixel is left exactly as it was. The
    // publisher path does not rely on this: packStraightAlphaSideBySideBgra()
    // forces such pixels to black itself, because black under zero alpha is the
    // wire convention and the colour there is unobservable.
    std::vector<uint8_t> transparent = {77, 88, 99, 0};
    versus::video::unpremultiplyBgraInPlace(transparent.data(), 1);
    QCOMPARE(static_cast<int>(transparent[0]), 77);
    QCOMPARE(static_cast<int>(transparent[1]), 88);
    QCOMPARE(static_cast<int>(transparent[2]), 99);
    QCOMPARE(static_cast<int>(transparent[3]), 0);
}

void TestSbsAlphaPack::testAlphaHelpersRejectInvalidInput() {
    const std::vector<uint8_t> source = makeTwoByTwoSource();

    // A frame that cannot be read proves nothing, so the detector must not
    // claim straight alpha for it. A null buffer would otherwise be
    // dereferenced.
    QVERIFY(!versus::video::isStraightAlphaBgra(nullptr, source.size(), 2, 2, 8));
    QVERIFY(!versus::video::isStraightAlphaBgra(source.data(), source.size(), 0, 2, 8));
    QVERIFY(!versus::video::isStraightAlphaBgra(source.data(), source.size(), 2, 0, 8));
    QVERIFY(!versus::video::isStraightAlphaBgra(source.data(), source.size(), -2, 2, 8));
    QVERIFY(!versus::video::isStraightAlphaBgra(source.data(), 15, 2, 2, 8));

    // Stride 7 is one byte short of a row of 2 BGRA pixels. Read correctly, at
    // stride 8, this buffer is fully premultiplied and the detector says so.
    // Walked at the claimed 7, the pixels land on bytes 0/4/7/11 and bytes 7..10
    // read B=G=R=255 with A=0, which would be reported as straight alpha. So
    // this assertion fails if the stride guard is dropped.
    const std::vector<uint8_t> strideTrap = {
        10, 20, 30, 40, 0, 0, 0, 255,
        255, 255, 0, 255, 10, 10, 10, 100,
    };
    QVERIFY(!versus::video::isStraightAlphaBgra(strideTrap.data(), strideTrap.size(), 2, 2, 8));
    QVERIFY(!versus::video::isStraightAlphaBgra(strideTrap.data(), strideTrap.size(), 2, 2, 7));

    // Converting nothing is not an error, and a null buffer is ignored rather
    // than dereferenced.
    versus::video::unpremultiplyBgraInPlace(nullptr, 4);
    std::vector<uint8_t> pixel = {50, 50, 50, 200};
    versus::video::unpremultiplyBgraInPlace(pixel.data(), 0);
    QCOMPARE(static_cast<int>(pixel[0]), 50);
}

void TestSbsAlphaPack::testDetectsOnlyProvenStraightAlpha() {
    using versus::video::AlphaAssociation;
    using versus::video::detectAlphaAssociation;

    // One pixel with max(R,G,B) > A proves straight alpha.
    const std::vector<uint8_t> violation = {10, 10, 10, 100, 200, 200, 200, 100};
    AlphaAssociation verdict = AlphaAssociation::Premultiplied;
    QVERIFY(detectAlphaAssociation(violation.data(), violation.size(), 2, 1, 8, verdict));
    QCOMPARE(static_cast<int>(verdict), static_cast<int>(AlphaAssociation::Straight));

    // No violation is only CONSISTENT with premultiplied alpha: the detector is
    // one-sided, so the publisher defaults to un-premultiplying. That default is
    // what the app caches for the stream, and it carries the residual risk.
    const std::vector<uint8_t> compliant = {50, 50, 50, 100, 50, 50, 50, 100};
    verdict = AlphaAssociation::Straight;
    QVERIFY(detectAlphaAssociation(compliant.data(), compliant.size(), 2, 1, 8, verdict));
    QCOMPARE(static_cast<int>(verdict), static_cast<int>(AlphaAssociation::Premultiplied));

    // The measured Warudo background - every pixel A = 0, RGB = 0 - is
    // consistent with premultiplied too, so a packed stream whose first frame is
    // one of those is un-premultiplied (a no-op for black).
    const std::vector<uint8_t> transparentBlack = {0, 0, 0, 0, 0, 0, 0, 0};
    verdict = AlphaAssociation::Straight;
    QVERIFY(detectAlphaAssociation(transparentBlack.data(), transparentBlack.size(), 2, 1, 8, verdict));
    QCOMPARE(static_cast<int>(verdict), static_cast<int>(AlphaAssociation::Premultiplied));

    // A frame that cannot be read proves nothing, so it must report failure
    // rather than a verdict. The publisher caches only on success: caching
    // "premultiplied" from an unreadable frame would divide a straight sender's
    // colours for the rest of the recording and produce bright halos.
    verdict = AlphaAssociation::Straight;
    QVERIFY(!detectAlphaAssociation(nullptr, compliant.size(), 2, 1, 8, verdict));
    QCOMPARE(static_cast<int>(verdict), static_cast<int>(AlphaAssociation::Straight));
    // Two rows at stride 8 need 16 bytes; 15 cannot hold them.
    QVERIFY(!detectAlphaAssociation(compliant.data(), 15, 2, 2, 8, verdict));
    QCOMPARE(static_cast<int>(verdict), static_cast<int>(AlphaAssociation::Straight));
    QVERIFY(!detectAlphaAssociation(compliant.data(), compliant.size(), 0, 1, 8, verdict));
    QCOMPARE(static_cast<int>(verdict), static_cast<int>(AlphaAssociation::Straight));
}

void TestSbsAlphaPack::testPackedColourHalfIsStraightAlpha() {
    using versus::video::AlphaAssociation;
    using versus::video::packStraightAlphaSideBySideBgra;

    // The wire format is straight (unassociated) alpha, so a premultiplied
    // sender is divided by its own alpha before packing. 50 * 255 / 200 = 63
    // (truncated), and the opaque pixel is untouched.
    const std::vector<uint8_t> premultiplied = {
        50, 50, 50, 200,
        10, 20, 30, 255,
    };
    std::vector<uint8_t> packed;
    QVERIFY(packStraightAlphaSideBySideBgra(
        premultiplied.data(), premultiplied.size(), 2, 1, 8,
        AlphaAssociation::Premultiplied, packed));

    constexpr int packedWidth = 4;
    QCOMPARE(byteAt(packed, 0, 0, packedWidth, kBlue), 63);
    QCOMPARE(byteAt(packed, 0, 0, packedWidth, kGreen), 63);
    QCOMPARE(byteAt(packed, 0, 0, packedWidth, kRed), 63);
    QCOMPARE(byteAt(packed, 1, 0, packedWidth, kBlue), 10);
    QCOMPARE(byteAt(packed, 1, 0, packedWidth, kGreen), 20);
    QCOMPARE(byteAt(packed, 1, 0, packedWidth, kRed), 30);

    // The mask half still carries the source alpha, greyscale and aligned.
    QCOMPARE(byteAt(packed, 2, 0, packedWidth, kRed), 200);
    QCOMPARE(byteAt(packed, 3, 0, packedWidth, kRed), 255);
    QCOMPARE(byteAt(packed, 2, 0, packedWidth, kBlue),
             byteAt(packed, 2, 0, packedWidth, kRed));

    // Both halves are opaque, as the wire format requires.
    QCOMPARE(byteAt(packed, 0, 0, packedWidth, kAlpha), 255);
    QCOMPARE(byteAt(packed, 2, 0, packedWidth, kAlpha), 255);

    // A straight sender's partial pixel must be copied, not divided: dividing a
    // straight pixel by its alpha is exactly what brightens soft edges into
    // halos. B=50 with A=100 would otherwise become 127.
    const std::vector<uint8_t> straight = {50, 60, 70, 100};
    QVERIFY(packStraightAlphaSideBySideBgra(
        straight.data(), straight.size(), 1, 1, 4,
        AlphaAssociation::Straight, packed));
    QCOMPARE(byteAt(packed, 0, 0, 2, kBlue), 50);
    QCOMPARE(byteAt(packed, 0, 0, 2, kGreen), 60);
    QCOMPARE(byteAt(packed, 0, 0, 2, kRed), 70);
    QCOMPARE(byteAt(packed, 1, 0, 2, kRed), 100);

    // Fully transparent pixels are forced to black under BOTH conventions. Real
    // captures were measured carrying non-zero colour under A == 0 (3,066,462
    // such pixels in one capture, 60,227 in another), the colour is unobservable
    // there, and black under zero alpha is the wire convention the receiver
    // shader expects - so leaving stray colour in would only cost bitrate.
    const std::vector<uint8_t> strayColour = {77, 88, 99, 0};
    QVERIFY(packStraightAlphaSideBySideBgra(
        strayColour.data(), strayColour.size(), 1, 1, 4,
        AlphaAssociation::Straight, packed));
    QCOMPARE(byteAt(packed, 0, 0, 2, kBlue), 0);
    QCOMPARE(byteAt(packed, 0, 0, 2, kGreen), 0);
    QCOMPARE(byteAt(packed, 0, 0, 2, kRed), 0);
    QCOMPARE(byteAt(packed, 1, 0, 2, kRed), 0);

    QVERIFY(packStraightAlphaSideBySideBgra(
        strayColour.data(), strayColour.size(), 1, 1, 4,
        AlphaAssociation::Premultiplied, packed));
    QCOMPARE(byteAt(packed, 0, 0, 2, kBlue), 0);
    QCOMPARE(byteAt(packed, 0, 0, 2, kGreen), 0);
    QCOMPARE(byteAt(packed, 0, 0, 2, kRed), 0);

    // An unreadable frame fails without writing: the caller drops it rather than
    // sending a malformed packed frame.
    packed.assign(8, 0xAB);
    QVERIFY(!packStraightAlphaSideBySideBgra(
        nullptr, premultiplied.size(), 2, 1, 8,
        AlphaAssociation::Premultiplied, packed));
    QCOMPARE(packed.size(), static_cast<size_t>(8));
    QCOMPARE(static_cast<int>(packed[0]), 0xAB);
    // Two rows at stride 8 need 16 bytes; 15 cannot hold them.
    QVERIFY(!packStraightAlphaSideBySideBgra(
        premultiplied.data(), 15, 2, 2, 8,
        AlphaAssociation::Premultiplied, packed));
    QCOMPARE(packed.size(), static_cast<size_t>(8));
    QCOMPARE(static_cast<int>(packed[0]), 0xAB);
}

QTEST_MAIN(TestSbsAlphaPack)
#include "test_sbs_alpha_pack.moc"

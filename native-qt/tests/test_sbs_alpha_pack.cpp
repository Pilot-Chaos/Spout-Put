#include <QtTest/QtTest>

#include "versus/video/sbs_alpha_pack.h"

#include <cstdint>
#include <vector>

// The SBS packed frame is what the OBS shader in receiver/ expects:
//   encoded frame = 2W x H
//   LEFT  half (x = 0 .. W-1)     : colour, PREMULTIPLIED, copied unchanged
//   RIGHT half (x = W .. 2W-1)    : alpha mask as greyscale, R = G = B = alpha
// The encoded frame is opaque, so the A byte is 255 on both halves. It is not
// transmitted by an alpha-less codec; it exists so the buffer is unambiguous
// if it is ever previewed or inspected.

class TestSbsAlphaPack : public QObject {
    Q_OBJECT

  private slots:
    void testPacksColourLeftAndAlphaRight();
    void testPreservesPremultipliedColourUnchanged();
    void testHonoursSourceStridePadding();
    void testRejectsInvalidInput();
    void testPackedWidthDoublesOnlyWhenPacking();
    void testOpaqueSourceProducesFlatWhiteMask();
    void testDetectsStraightAlphaFromASingleViolation();
    void testDetectorHonoursSourceStride();
    void testUnpremultiplyLeavesTransparentPixelsUntouched();
    void testAlphaHelpersRejectInvalidInput();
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

void TestSbsAlphaPack::testPreservesPremultipliedColourUnchanged() {
    // A premultiplied edge pixel: dim colour at reduced alpha.
    // B=4, G=8, R=12, A=51 is roughly (20,40,60) at 20% opacity.
    const std::vector<uint8_t> source = {4, 8, 12, 51};
    std::vector<uint8_t> packed;

    QVERIFY(versus::video::packSideBySideAlphaBgra(
        source.data(), source.size(), 1, 1, 4, packed));

    // Un-premultiplying is the receiver's job. The packer must NOT touch the
    // colour, so the packed left half still reads exactly as the source did.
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
    // the divisor is max(A, 1) = 1, so the pixel is left exactly as it was.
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

QTEST_MAIN(TestSbsAlphaPack)
#include "test_sbs_alpha_pack.moc"

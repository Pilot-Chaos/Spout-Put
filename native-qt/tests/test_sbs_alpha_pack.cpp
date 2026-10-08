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

QTEST_MAIN(TestSbsAlphaPack)
#include "test_sbs_alpha_pack.moc"

#include <QtTest/QtTest>

#include <QByteArray>
#include <QString>

#include <cstdint>
#include <string>
#include <vector>

#include "versus/receiver/unpack_reference.h"

using namespace versus::receiver;

namespace {

// A packed frame built from raw codes, so a test can state the exact wire bytes a table row means.
struct PackedFixture {
    std::vector<std::uint8_t> luma;
    std::vector<std::uint8_t> chroma;
    PackedSbsFrame frame;

    void bind()
    {
        const std::size_t sampleBytes = frame.bitDepth == UnpackBitDepth::Ten ? 2u : 1u;
        frame.luma = luma.data();
        frame.lumaStride = static_cast<std::size_t>(frame.packedWidth) * sampleBytes;
        frame.chroma = chroma.data();
        frame.chromaStride = static_cast<std::size_t>(frame.packedWidth) * sampleBytes;
    }
};

// One displayed column: the colour sample at packed column 0 and the mask sample at column 1, split
// 0.5 on a 2-wide packed frame. Two display rows, because the wire is 2W x H and an NV12 frame needs
// an even height.
PackedFixture onePixel(int y, int u, int v, int mask, UnpackBitDepth depth = UnpackBitDepth::Eight)
{
    PackedFixture fixture;
    fixture.frame.packedWidth = 2;
    fixture.frame.packedHeight = 2;
    fixture.frame.displayWidth = 1;
    fixture.frame.displayHeight = 2;
    fixture.frame.bitDepth = depth;
    if (depth == UnpackBitDepth::Eight) {
        fixture.luma = {static_cast<std::uint8_t>(y), static_cast<std::uint8_t>(mask),
                        static_cast<std::uint8_t>(y), static_cast<std::uint8_t>(mask)};
        fixture.chroma = {static_cast<std::uint8_t>(u), static_cast<std::uint8_t>(v)};
    } else {
        // P010 stores the 10-bit code left-aligned in the 16-bit word: v10 << 6.
        const auto word = [](int code) {
            const auto value = static_cast<std::uint16_t>(code << 6);
            return std::vector<std::uint8_t>{static_cast<std::uint8_t>(value & 0xFF),
                                             static_cast<std::uint8_t>(value >> 8)};
        };
        for (const auto &bytes : {word(y), word(mask), word(y), word(mask)}) {
            fixture.luma.insert(fixture.luma.end(), bytes.begin(), bytes.end());
        }
        for (const auto &bytes : {word(u), word(v)}) {
            fixture.chroma.insert(fixture.chroma.end(), bytes.begin(), bytes.end());
        }
    }
    fixture.bind();
    return fixture;
}

QString describe(const std::vector<std::uint8_t> &bgra)
{
    if (bgra.size() < 4) {
        return QStringLiteral("<empty>");
    }
    return QStringLiteral("BGRA(%1,%2,%3,%4)")
        .arg(bgra[0])
        .arg(bgra[1])
        .arg(bgra[2])
        .arg(bgra[3]);
}

}  // namespace

class TestUnpackReference : public QObject {
    Q_OBJECT

  private slots:
    void parityTable_data();
    void parityTable();
    void splitColumnIsRoundedAndClamped();
    void splitPointMovesTheMaskColumn();
    void sbsGeometryIsEnforcedWithNamedReasons();
    void realisticFrameIsTwoWideAndWideAsItsDisplay();
    void opaqueFrameIsPassedThroughAtFullWidth();
    void opaqueGeometryIsWideAsTheFrame();
    void oddWidthOpaqueChromaIsRefusedInsteadOfReadPastTheRow();
    void p010MatchesEightBitOnShiftedCodes();
    void fullRangeUsesTheFullRangeTaps();
    void rejectsUnreadableGeometry();
};

void TestUnpackReference::parityTable_data()
{
    QTest::addColumn<int>("y");
    QTest::addColumn<int>("u");
    QTest::addColumn<int>("v");
    QTest::addColumn<int>("mask");
    QTest::addColumn<double>("gain");
    QTest::addColumn<double>("lift");
    QTest::addColumn<int>("depth");
    QTest::addColumn<int>("b");
    QTest::addColumn<int>("g");
    QTest::addColumn<int>("r");
    QTest::addColumn<int>("a");

    // sbs-unpack-test-plan.md section 4. Colour half Y98/U207/V89 is base BGRA (255,96,32); mask 235
    // is alpha 255 and mask 126 is alpha 128 on the wire.
    QTest::newRow("opaque") << 98 << 207 << 89 << 235 << 1.0 << 0.0 << 8 << 255 << 96 << 33 << 255;
    QTest::newRow("half-alpha") << 98 << 207 << 89 << 126 << 1.0 << 0.0 << 8 << 255 << 96 << 33 << 128;
    QTest::newRow("zero-alpha-is-transparent-black")
        << 16 << 128 << 128 << 16 << 1.0 << 0.0 << 8 << 0 << 0 << 0 << 0;
    QTest::newRow("grey-half-alpha") << 44 << 128 << 128 << 126 << 1.0 << 0.0 << 8 << 33 << 33 << 33 << 128;
    QTest::newRow("gain-zero") << 98 << 207 << 89 << 126 << 0.0 << 0.0 << 8 << 0 << 0 << 0 << 0;
    QTest::newRow("gain-four") << 98 << 207 << 89 << 126 << 4.0 << 0.0 << 8 << 255 << 96 << 33 << 255;
    QTest::newRow("lift-cannot-invent-coverage")
        << 98 << 207 << 89 << 16 << 1.0 << 1.0 << 8 << 0 << 0 << 0 << 0;
    QTest::newRow("lift-down-cancels-coverage")
        << 98 << 207 << 89 << 235 << 1.0 << -1.0 << 8 << 0 << 0 << 0 << 0;
    QTest::newRow("lift-on-partial-coverage")
        << 98 << 207 << 89 << 37 << 1.0 << 1.0 << 8 << 255 << 96 << 33 << 108;
    QTest::newRow("gain-on-partial-coverage")
        << 98 << 207 << 89 << 37 << 4.0 << 0.0 << 8 << 255 << 96 << 33 << 98;
    QTest::newRow("lift-over-one-saturates")
        << 98 << 207 << 89 << 126 << 1.0 << 0.5 << 8 << 255 << 96 << 33 << 255;
    QTest::newRow("gain-one-and-a-half")
        << 98 << 207 << 89 << 126 << 1.5 << 0.0 << 8 << 255 << 96 << 33 << 192;
    QTest::newRow("white") << 235 << 128 << 128 << 235 << 1.0 << 0.0 << 8 << 255 << 255 << 255 << 255;
    // P010: the same frame shifted 8 -> 10 bits must unpack to the same bytes.
    QTest::newRow("p010-half-alpha")
        << 392 << 828 << 356 << 504 << 1.0 << 0.0 << 10 << 255 << 96 << 33 << 128;
    // The sender's shoulder ceiling: alpha 188 packs to luma 178 and comes back one code high.
    QTest::newRow("shoulder-ceiling-one-code-high")
        << 98 << 207 << 89 << 178 << 1.0 << 0.0 << 8 << 255 << 96 << 33 << 189;
}

void TestUnpackReference::parityTable()
{
    QFETCH(int, y);
    QFETCH(int, u);
    QFETCH(int, v);
    QFETCH(int, mask);
    QFETCH(double, gain);
    QFETCH(double, lift);
    QFETCH(int, depth);
    QFETCH(int, b);
    QFETCH(int, g);
    QFETCH(int, r);
    QFETCH(int, a);

    const auto depthValue = depth == 10 ? UnpackBitDepth::Ten : UnpackBitDepth::Eight;
    PackedFixture fixture = onePixel(y, u, v, mask, depthValue);
    UnpackParams params;
    params.gain = gain;
    params.lift = lift;

    std::vector<std::uint8_t> bgra;
    QVERIFY(unpackSbsReference(fixture.frame, params, bgra));
    QCOMPARE(bgra.size(), std::size_t{8});
    const QString actual = describe(bgra);
    QCOMPARE(static_cast<int>(bgra[0]), b);
    QCOMPARE(static_cast<int>(bgra[1]), g);
    QCOMPARE(static_cast<int>(bgra[2]), r);
    QCOMPARE(static_cast<int>(bgra[3]), a);
    Q_UNUSED(actual);
}

void TestUnpackReference::splitColumnIsRoundedAndClamped()
{
    QCOMPARE(unpackSplitColumn(0.5, 8), 4);
    QCOMPARE(unpackSplitColumn(0.4, 8), 3);
    QCOMPARE(unpackSplitColumn(0.6, 8), 5);
    QCOMPARE(unpackSplitColumn(0.5, 3840), 1920);
    // Never zero and never the full width: both halves must exist.
    QCOMPARE(unpackSplitColumn(0.0, 8), 1);
    QCOMPARE(unpackSplitColumn(1.0, 8), 7);
    QCOMPARE(unpackSplitColumn(0.5, 0), 0);
}

void TestUnpackReference::splitPointMovesTheMaskColumn()
{
    // 8 packed columns, 4 displayed. Columns 0..2 are the colour (orange), 3..7 the mask ramp; at
    // split 0.40 the mask starts at column 3 and the colour read is clamped to column 2, which is the
    // trade the escape hatch makes. At 0.60 the colour half extends past the displayed width.
    PackedFixture fixture;
    fixture.frame.packedWidth = 8;
    fixture.frame.packedHeight = 1;
    fixture.frame.displayWidth = 4;
    fixture.frame.displayHeight = 1;
    fixture.luma = {98, 98, 98, 235, 126, 16, 16, 235};
    fixture.chroma.assign(16, 128);
    for (int x = 0; x < 8; ++x) {
        fixture.chroma[static_cast<std::size_t>(x) * 2] = 207;
        fixture.chroma[static_cast<std::size_t>(x) * 2 + 1] = 89;
    }
    fixture.bind();

    {
        UnpackParams params;
        params.split = 0.40;
        std::vector<std::uint8_t> bgra;
        QVERIFY(unpackSbsReference(fixture.frame, params, bgra));
        QCOMPARE(bgra.size(), std::size_t{16});
        // mask columns 3, 4, 5, 6 -> luma 235 (255), 126 (128), 16 (0), 16 (0)
        QCOMPARE(static_cast<int>(bgra[3]), 255);
        QCOMPARE(static_cast<int>(bgra[7]), 128);
        QCOMPARE(static_cast<int>(bgra[11]), 0);
        QCOMPARE(static_cast<int>(bgra[15]), 0);
        // x=3 reads the colour at the clamped column 2: still orange, but its mask column 6 is 16,
        // so the pixel is transparent and the colour is discarded.
        QCOMPARE(static_cast<int>(bgra[15]), 0);
        // x=0 carries the orange colour (255,96,32) at alpha 255.
        QCOMPARE(static_cast<int>(bgra[0]), 255);
        QCOMPARE(static_cast<int>(bgra[1]), 96);
    }
    {
        UnpackParams params;
        params.split = 0.60;
        std::vector<std::uint8_t> bgra;
        QVERIFY(unpackSbsReference(fixture.frame, params, bgra));
        QCOMPARE(bgra.size(), std::size_t{16});
        // mask columns 5, 6, 7, 7 -> 16 (0), 16 (0), 235 (255), 235 (255).
        QCOMPARE(static_cast<int>(bgra[3]), 0);
        QCOMPARE(static_cast<int>(bgra[7]), 0);
        QCOMPARE(static_cast<int>(bgra[11]), 255);
        QCOMPARE(static_cast<int>(bgra[15]), 255);
        // x=3 reads colour column 3 (235), not the clamped column: white, not orange.
        QCOMPARE(static_cast<int>(bgra[12]), 255);
        QCOMPARE(static_cast<int>(bgra[13]), 255);
    }
}

void TestUnpackReference::sbsGeometryIsEnforcedWithNamedReasons()
{
    // The wire is 2W x H: packed width is twice the display width and both heights are equal. Coded
    // padding belongs to the decoder's texture, so a 1088-row surface holding a 1080-row frame is a
    // texture property the reference never sees.
    QVERIFY(sbsGeometryError(2560, 720, 1280, 720) == nullptr);
    QVERIFY(sbsGeometryError(3840, 1080, 1920, 1080) == nullptr);
    QVERIFY(sbsGeometryError(320, 90, 160, 90) == nullptr);

    // A display shorter than its packed half is a different layout, not a crop.
    const char *shortDisplay = sbsGeometryError(8, 8, 4, 4);
    QVERIFY2(shortDisplay != nullptr, "a 2W x 2H frame must be rejected");
    QVERIFY2(std::string(shortDisplay).find("height") != std::string::npos, shortDisplay);

    // A packed width that is not exactly twice the display width is not SBS either.
    const char *badWidth = sbsGeometryError(2000, 720, 1280, 720);
    QVERIFY2(badWidth != nullptr, "a packed width that is not 2W must be rejected");
    QVERIFY2(std::string(badWidth).find("twice") != std::string::npos, badWidth);

    // The reference honours the same rule rather than silently cropping.
    std::vector<std::uint8_t> untouched;
    PackedFixture fixture;
    fixture.frame.packedWidth = 8;
    fixture.frame.packedHeight = 8;
    fixture.frame.displayWidth = 4;
    fixture.frame.displayHeight = 4;
    fixture.luma.assign(64, 98);
    fixture.chroma.assign(32, 128);
    fixture.bind();
    QVERIFY(!unpackSbsReference(fixture.frame, UnpackParams{}, untouched));
    QVERIFY(untouched.empty());
}

void TestUnpackReference::realisticFrameIsTwoWideAndWideAsItsDisplay()
{
    // 320x90 displayed from a 320-wide packed half: the smallest realistic edge case, small enough to
    // fill byte by byte and wide enough that the split column is not adjacent to the frame edge.
    const int packedWidth = 320;
    const int packedHeight = 90;
    const int displayWidth = 160;
    std::vector<std::uint8_t> luma(static_cast<std::size_t>(packedWidth) * packedHeight, 98);
    const int chromaRows = (packedHeight + 1) / 2;
    std::vector<std::uint8_t> chroma(static_cast<std::size_t>(packedWidth) * 2u * chromaRows, 128);
    for (int y = 0; y < chromaRows; ++y) {
        for (int x = 0; x < packedWidth; ++x) {
            chroma[static_cast<std::size_t>(y) * packedWidth * 2u + static_cast<std::size_t>(x) * 2u] = 207;
            chroma[static_cast<std::size_t>(y) * packedWidth * 2u + static_cast<std::size_t>(x) * 2u + 1u] = 89;
        }
    }
    // Mask half at full opacity; the colour half is the orange row.
    for (int y = 0; y < packedHeight; ++y) {
        for (int x = displayWidth; x < packedWidth; ++x) {
            luma[static_cast<std::size_t>(y) * packedWidth + x] = 235;
        }
    }

    PackedSbsFrame frame;
    frame.luma = luma.data();
    frame.lumaStride = packedWidth;
    frame.chroma = chroma.data();
    frame.chromaStride = packedWidth;
    frame.packedWidth = packedWidth;
    frame.packedHeight = packedHeight;
    frame.displayWidth = displayWidth;
    frame.displayHeight = packedHeight;

    std::vector<std::uint8_t> bgra;
    QVERIFY(unpackSbsReference(frame, UnpackParams{}, bgra));
    QCOMPARE(bgra.size(), static_cast<std::size_t>(displayWidth) * packedHeight * 4u);

    // Every pixel is opaque orange; the corners prove the packed width did not leak into the output.
    for (int y = 0; y < packedHeight; ++y) {
        for (int x = 0; x < displayWidth; ++x) {
            const std::size_t index = (static_cast<std::size_t>(y) * displayWidth + x) * 4u;
            QCOMPARE(static_cast<int>(bgra[index + 3]), 255);
            QCOMPARE(static_cast<int>(bgra[index]), 255);
        }
    }
}
void TestUnpackReference::opaqueFrameIsPassedThroughAtFullWidth()
{
    // Opaque is ordinary video: W x H in, W x H out, every column colour, alpha 255. The last column
    // is a distinct white, so a split-based implementation that clamps the colour read to width-2
    // (the old split=1.0 hack) fails on it instead of looking plausible.
    struct Case {
        int width;
        int height;
        UnpackBitDepth depth;
    };
    const Case cases[] = {{1280, 720, UnpackBitDepth::Eight}, {1920, 1080, UnpackBitDepth::Ten}};

    for (const Case &testCase : cases) {
        const int width = testCase.width;
        const int height = testCase.height;
        const std::size_t sampleBytes = testCase.depth == UnpackBitDepth::Ten ? 2u : 1u;
        std::vector<std::uint8_t> luma(static_cast<std::size_t>(width) * height * sampleBytes, 0);
        std::vector<std::uint8_t> chroma(static_cast<std::size_t>(width) * ((height + 1) / 2) * 2u *
                                             sampleBytes,
                                         0);
        // Orange everywhere except the last column, which is white.
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                const bool last = x == width - 1;
                const int code = last ? 235 : 98;
                if (testCase.depth == UnpackBitDepth::Ten) {
                    const auto word = static_cast<std::uint16_t>((last ? 235 : 98) * 4 << 6);
                    const std::size_t offset =
                        (static_cast<std::size_t>(y) * width + x) * 2u;
                    luma[offset] = static_cast<std::uint8_t>(word & 0xFF);
                    luma[offset + 1] = static_cast<std::uint8_t>(word >> 8);
                    (void)code;
                } else {
                    luma[static_cast<std::size_t>(y) * width + x] = static_cast<std::uint8_t>(code);
                }
            }
        }
        for (int y = 0; y < (height + 1) / 2; ++y) {
            for (int x = 0; x < width; ++x) {
                const int u = 207;
                const int v = 89;
                if (testCase.depth == UnpackBitDepth::Ten) {
                    const auto uw = static_cast<std::uint16_t>(u * 4 << 6);
                    const auto vw = static_cast<std::uint16_t>(v * 4 << 6);
                    const std::size_t offset =
                        (static_cast<std::size_t>(y) * width + x) * 4u;
                    chroma[offset] = static_cast<std::uint8_t>(uw & 0xFF);
                    chroma[offset + 1] = static_cast<std::uint8_t>(uw >> 8);
                    chroma[offset + 2] = static_cast<std::uint8_t>(vw & 0xFF);
                    chroma[offset + 3] = static_cast<std::uint8_t>(vw >> 8);
                } else {
                    const std::size_t offset =
                        (static_cast<std::size_t>(y) * width + x) * 2u;
                    chroma[offset] = static_cast<std::uint8_t>(u);
                    chroma[offset + 1] = static_cast<std::uint8_t>(v);
                }
            }
        }

        PackedSbsFrame frame;
        frame.layout = UnpackLayout::Opaque;
        frame.luma = luma.data();
        frame.lumaStride = static_cast<std::size_t>(width) * sampleBytes;
        frame.chroma = chroma.data();
        frame.chromaStride = static_cast<std::size_t>(width) * sampleBytes;
        frame.packedWidth = width;
        frame.packedHeight = height;
        frame.displayWidth = width;
        frame.displayHeight = height;
        frame.bitDepth = testCase.depth;

        std::vector<std::uint8_t> bgra;
        QVERIFY2(unpackSbsReference(frame, UnpackParams{}, bgra), "an opaque W x H frame must unpack");
        // W x H, not 2W x H and not W-1 wide.
        QCOMPARE(bgra.size(), static_cast<std::size_t>(width) * height * 4u);

        for (int y = 0; y < height; ++y) {
            const std::size_t last = (static_cast<std::size_t>(y) * width + (width - 1)) * 4u;
            const std::size_t previous = (static_cast<std::size_t>(y) * width + (width - 2)) * 4u;
            QCOMPARE(static_cast<int>(bgra[last + 3]), 255);  // alpha 255: no mask, no transparency
            // Last column: luma 235 through the orange chroma is (255, 255, 193), not (255, 96, 33)
            // like its neighbour. A clamped split would repeat the neighbour here.
            QCOMPARE(static_cast<int>(bgra[last]), 255);
            QCOMPARE(static_cast<int>(bgra[last + 1]), 255);
            QCOMPARE(static_cast<int>(bgra[last + 2]), 193);
            QVERIFY2(bgra[last + 2] != bgra[previous + 2],
                     "the last column must be its own content, not a repeat of its neighbour");
            QCOMPARE(static_cast<int>(bgra[previous]), 255);  // orange: (255, 96, 33)
            QCOMPARE(static_cast<int>(bgra[previous + 1]), 96);
        }
    }
}

void TestUnpackReference::opaqueGeometryIsWideAsTheFrame()
{
    QVERIFY(sbsGeometryError(UnpackLayout::Opaque, 1280, 720, 1280, 720) == nullptr);
    QVERIFY(sbsGeometryError(UnpackLayout::Opaque, 1920, 1080, 1920, 1080) == nullptr);

    // An opaque frame is not 2W: that is the SBS layout, and accepting it here would crop half.
    const char *packedWider = sbsGeometryError(UnpackLayout::Opaque, 2560, 720, 1280, 720);
    QVERIFY2(packedWider != nullptr, "a 2W packed frame must not be accepted as opaque");
    QVERIFY2(std::string(packedWider).find("differs") != std::string::npos, packedWider);

    const char *shortHeight = sbsGeometryError(UnpackLayout::Opaque, 1280, 720, 1280, 704);
    QVERIFY2(shortHeight != nullptr, "an opaque display shorter than the frame must be refused");
    QVERIFY2(std::string(shortHeight).find("height") != std::string::npos, shortHeight);
}
void TestUnpackReference::oddWidthOpaqueChromaIsRefusedInsteadOfReadPastTheRow()
{
    // 03#14: an odd-width opaque frame (packedWidth == displayWidth == 3) needs chroma rows of
    // ceil(3/2) * 2 = 4 bytes, because the last displayed column's U,V pair starts at byte 2. The old
    // rule accepted any chromaStride >= lumaStride (3) and let chromaCodesAt() read byte 4 of a
    // 3-byte row.
    PackedSbsFrame frame;
    frame.layout = UnpackLayout::Opaque;
    frame.packedWidth = 3;
    frame.packedHeight = 2;
    frame.displayWidth = 3;
    frame.displayHeight = 2;
    std::vector<std::uint8_t> luma(3 * 2, 98);
    std::vector<std::uint8_t> chroma(3 * 2, 128);
    frame.luma = luma.data();
    frame.lumaStride = 3;
    frame.chroma = chroma.data();
    frame.chromaStride = 3;

    std::vector<std::uint8_t> bgra;
    QVERIFY2(!unpackSbsReference(frame, UnpackParams{}, bgra),
             "a 3-byte chroma row cannot carry the final column's U,V pair");
    QVERIFY(bgra.empty());

    // With the width the format actually requires, the same frame unpacks as W x H and stays opaque.
    std::vector<std::uint8_t> wideChroma(4 * 2, 128);
    frame.chroma = wideChroma.data();
    frame.chromaStride = 4;
    QVERIFY(unpackSbsReference(frame, UnpackParams{}, bgra));
    QCOMPARE(bgra.size(), std::size_t{3 * 2 * 4});
    for (std::size_t index = 3; index < bgra.size(); index += 4) {
        QCOMPARE(static_cast<int>(bgra[index]), 255);
    }
}

void TestUnpackReference::p010MatchesEightBitOnShiftedCodes()
{
    const PackedFixture eight = onePixel(98, 207, 89, 126);
    const PackedFixture ten = onePixel(98 * 4, 207 * 4, 89 * 4, 126 * 4, UnpackBitDepth::Ten);

    std::vector<std::uint8_t> eightOut;
    std::vector<std::uint8_t> tenOut;
    QVERIFY(unpackSbsReference(eight.frame, UnpackParams{}, eightOut));
    QVERIFY(unpackSbsReference(ten.frame, UnpackParams{}, tenOut));
    QCOMPARE(tenOut, eightOut);
}

void TestUnpackReference::fullRangeUsesTheFullRangeTaps()
{
    // Full range: the luma code is the display level, so 235 must stay 235 rather than expand.
    PackedFixture fixture = onePixel(235, 128, 128, 255);
    UnpackParams params;
    params.limitedRange = false;
    std::vector<std::uint8_t> bgra;
    QVERIFY(unpackSbsReference(fixture.frame, params, bgra));
    QCOMPARE(static_cast<int>(bgra[0]), 235);
    QCOMPARE(static_cast<int>(bgra[1]), 235);
    QCOMPARE(static_cast<int>(bgra[2]), 235);
    QCOMPARE(static_cast<int>(bgra[3]), 255);
}

void TestUnpackReference::rejectsUnreadableGeometry()
{
    std::vector<std::uint8_t> untouched{1, 2, 3, 4};
    PackedSbsFrame frame;
    QVERIFY(!unpackSbsReference(frame, UnpackParams{}, untouched));
    QCOMPARE(untouched.size(), std::size_t{4});

    // A frame whose planes are missing is unreadable even when the geometry looks fine.
    frame.displayWidth = 1;
    frame.displayHeight = 2;
    frame.packedWidth = 2;
    frame.packedHeight = 2;
    QVERIFY(!unpackSbsReference(frame, UnpackParams{}, untouched));
}

QTEST_GUILESS_MAIN(TestUnpackReference)
#include "test_unpack_reference.moc"

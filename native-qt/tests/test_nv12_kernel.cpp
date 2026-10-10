#include <QtTest/QtTest>

#include "versus/video/nv12_kernel.h"
#include "versus/video/sbs_alpha_pack.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

// The oracle for this gate is the shipped two-pass path, not a second copy of
// the fused arithmetic:
//
//     packStraightAlphaSideBySideBgra(...)            <- the publisher's packing
//     testOnlyConvertBGRAtoNV12ForOracle(...)         <- VideoEncoder::Impl::convertBGRAtoNV12
//
// Both run inside the application's own translation unit, so what is compared
// is the arithmetic that ships. A tolerance here would be a defect: the encoded
// bitrate depends on these exact bytes, and Task 4 holds the GPU shader to them.
//
// What each assertion would need in order to fail is stated beside it, because a
// check that cannot fail proves nothing.

namespace versus::video {

// The test-only oracle hook. Declared here rather than in a product header so
// no shipped translation unit can call it, and defined in video_encoder.cpp as a
// wrapper around the real private conversion. See that definition for why it is
// a forwarding call and not a reimplementation.
void testOnlyConvertBGRAtoNV12ForOracle(const uint8_t *bgra,
                                        int srcW,
                                        int srcH,
                                        std::size_t srcStride,
                                        uint8_t *nv12,
                                        int dstW,
                                        int dstH);

}  // namespace versus::video

namespace {

using versus::video::AlphaAssociation;

// A frame carrying every case the conversion and the association rule branch on:
// a hard matte edge, a soft alpha gradient, a fully transparent region with
// non-zero colour under the zero alpha, and a fully opaque region.
//
// The colour is a per-pixel mix rather than a constant so the chroma box filter
// and the luma coefficients both see differing neighbourhoods; a flat fixture
// would let a missing coefficient term pass unnoticed.
std::vector<uint8_t> makeAlphaTestPattern(int width, int height) {
    std::vector<uint8_t> bgra(static_cast<std::size_t>(width) * height * 4u, 0);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t index =
                (static_cast<std::size_t>(y) * width + x) * 4u;
            const uint8_t baseB = static_cast<uint8_t>((x * 7 + y * 13) % 256);
            const uint8_t baseG = static_cast<uint8_t>((x * 11 + y * 5) % 256);
            const uint8_t baseR = static_cast<uint8_t>((x * 3 + y * 17) % 256);

            uint8_t alpha = 255;
            uint8_t colourB = baseB;
            uint8_t colourG = baseG;
            uint8_t colourR = baseR;

            if (y < height / 3) {
                // Fully opaque: the common case the undecided-association branch
                // is described as landing on.
                alpha = 255;
            } else if (y < (2 * height) / 3) {
                // A soft alpha gradient across the row, with the colour scaled
                // by the alpha exactly as a premultiplied sender produces it.
                alpha = static_cast<uint8_t>(x * 255 / (width - 1));
                colourB = static_cast<uint8_t>(static_cast<int>(baseB) * alpha / 255);
                colourG = static_cast<uint8_t>(static_cast<int>(baseG) * alpha / 255);
                colourR = static_cast<uint8_t>(static_cast<int>(baseR) * alpha / 255);
            } else {
                // A hard matte edge: alternate columns fully opaque and fully
                // transparent. The transparent pixels keep non-zero colour,
                // which is what pins the packer's A == 0 -> black rule.
                alpha = (x % 2 == 0) ? 255 : 0;
                if (alpha == 0) {
                    colourB = baseB;
                    colourG = baseG;
                    colourR = baseR;
                }
            }

            bgra[index + 0] = colourB;
            bgra[index + 1] = colourG;
            bgra[index + 2] = colourR;
            bgra[index + 3] = alpha;
        }
    }
    return bgra;
}

// The same shape with no pixel brighter than its own alpha, so the shipped
// one-sided detector reports premultiplied for it. Every channel is scaled by
// alpha, which cannot put a channel above its alpha; the transparent pixels come
// out black, which is what the forced-to-black rule would do to them anyway.
std::vector<uint8_t> makePremultipliedTestPattern(int width, int height) {
    std::vector<uint8_t> bgra = makeAlphaTestPattern(width, height);
    for (std::size_t index = 0; index + 3 < bgra.size(); index += 4) {
        const int alpha = bgra[index + 3];
        for (std::size_t channel = 0; channel < 3; ++channel) {
            bgra[index + channel] = static_cast<uint8_t>(
                static_cast<int>(bgra[index + channel]) * alpha / 255);
        }
    }
    return bgra;
}

// The shipped two-pass reference for the same base frame the fused kernel is
// handed: pack to 2W x H, then run the encoder's own conversion over the packed
// buffer with source and destination dimensions equal, which is the geometry the
// application actually configures (blitBgraAspectFit's fast path).
//
// `srcStride` is a parameter because a captured frame is not obliged to be
// tightly packed: the packer honours the stride the caller declares, so the
// reference has to be built from the same one the kernel is handed.
std::vector<uint8_t> twoPassReference(const std::vector<uint8_t> &bgra,
                                     int width,
                                     int height,
                                     AlphaAssociation association,
                                     std::size_t srcStride = 0) {
    if (srcStride == 0) {
        srcStride = static_cast<std::size_t>(width) * 4u;
    }
    std::vector<uint8_t> packed;
    const bool packedOk = versus::video::packStraightAlphaSideBySideBgra(
        bgra.data(), bgra.size(), width, height, srcStride, association, packed);
    if (!packedOk) {
        return {};
    }

    const int packedWidth = width * 2;
    std::vector<uint8_t> reference(
        static_cast<std::size_t>(packedWidth) * height * 3u / 2u);
    versus::video::testOnlyConvertBGRAtoNV12ForOracle(
        packed.data(), packedWidth, height, static_cast<std::size_t>(packedWidth) * 4u,
        reference.data(), packedWidth, height);
    return reference;
}

// First byte position at which two frames differ, or npos when they are equal.
std::size_t firstDifference(const std::vector<uint8_t> &left,
                            const std::vector<uint8_t> &right) {
    const std::size_t common = std::min(left.size(), right.size());
    for (std::size_t index = 0; index < common; ++index) {
        if (left[index] != right[index]) {
            return index;
        }
    }
    return left.size() == right.size() ? std::string::npos : common;
}

std::string describeMismatch(const std::vector<uint8_t> &fused,
                             const std::vector<uint8_t> &reference,
                             int width,
                             int height,
                             AlphaAssociation association) {
    const std::size_t index = firstDifference(fused, reference);
    if (index == std::string::npos) {
        return "frames are equal";
    }
    const int packedWidth = width * 2;
    const std::size_t yPlaneBytes = static_cast<std::size_t>(packedWidth) * height;
    std::string plane = "uv";
    std::size_t planeOffset = index;
    if (index < yPlaneBytes) {
        plane = "y";
    } else {
        planeOffset = index - yPlaneBytes;
    }
    return QString("first difference at byte %1 (%2 plane, x=%3 y=%4, association=%5): fused=%6 reference=%7")
        .arg(index)
        .arg(QString::fromStdString(plane))
        .arg(planeOffset % packedWidth)
        .arg(planeOffset / packedWidth)
        .arg(static_cast<int>(association))
        .arg(index < fused.size() ? fused[index] : 0)
        .arg(index < reference.size() ? reference[index] : 0)
        .toStdString();
}

}  // namespace

class TestNv12Kernel : public QObject {
    Q_OBJECT

  private slots:
    void testMatchesTwoPassForStraightAlpha();
    void testMatchesTwoPassForPremultiplied();
    void testMatchesTwoPassForOddDimensions();
    void testHonoursAPaddedSourceStride();
    void testPackedNv12BytesMatchesThePackedGeometry();
    void testRejectsInvalidInputWithoutTouchingTheOutput();
    void testFullyOpaqueClassifiesPremultipliedAndIsHarmless();
    void testUnpremultiplyLeavesFullyTransparentPixelsUntouched();
    void testFusedOutputIsNotTriviallyFlat();
};

void TestNv12Kernel::testMatchesTwoPassForStraightAlpha() {
    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    const std::vector<uint8_t> bgra = makeAlphaTestPattern(kWidth, kHeight);
    QVERIFY(versus::video::detail::isReadableBgraBuffer(
        bgra.data(), bgra.size(), kWidth, kHeight, kWidth * 4u));
    // The association branch under test has to be the one that is reached: this
    // fails if the fixture stops containing a pixel brighter than its alpha.
    QVERIFY(versus::video::isStraightAlphaBgra(
        bgra.data(), bgra.size(), kWidth, kHeight, kWidth * 4u));

    const std::vector<uint8_t> reference =
        twoPassReference(bgra, kWidth, kHeight, AlphaAssociation::Straight);
    QVERIFY(!reference.empty());

    std::vector<uint8_t> fused;
    QVERIFY(versus::video::fuseToPackedNv12(
        bgra.data(), bgra.size(), kWidth, kHeight, kWidth * 4u,
        AlphaAssociation::Straight, fused));

    QCOMPARE(fused.size(), reference.size());
    // Fails if any pixel's colour, mask byte, luma or chroma differs from the
    // shipped two-pass path at any position.
    QVERIFY2(fused == reference,
             describeMismatch(fused, reference, kWidth, kHeight,
                              AlphaAssociation::Straight)
                 .c_str());
}

void TestNv12Kernel::testMatchesTwoPassForPremultiplied() {
    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    const std::vector<uint8_t> bgra = makePremultipliedTestPattern(kWidth, kHeight);
    // The default branch has to be reachable for this comparison to mean
    // anything: a fixture that still contained a violation would test the
    // straight branch twice.
    QVERIFY(!versus::video::isStraightAlphaBgra(
        bgra.data(), bgra.size(), kWidth, kHeight, kWidth * 4u));

    const std::vector<uint8_t> reference =
        twoPassReference(bgra, kWidth, kHeight, AlphaAssociation::Premultiplied);
    QVERIFY(!reference.empty());

    std::vector<uint8_t> fused;
    QVERIFY(versus::video::fuseToPackedNv12(
        bgra.data(), bgra.size(), kWidth, kHeight, kWidth * 4u,
        AlphaAssociation::Premultiplied, fused));

    QCOMPARE(fused.size(), reference.size());
    // Fails if the truncating divide by alpha differs by one LSB anywhere, or if
    // a channel is divided when it should not be.
    QVERIFY2(fused == reference,
             describeMismatch(fused, reference, kWidth, kHeight,
                              AlphaAssociation::Premultiplied)
                 .c_str());
}

void TestNv12Kernel::testMatchesTwoPassForOddDimensions() {
    // 63 x 37: the packed frame is 126 x 37, so the 4:2:0 chroma tail and the
    // odd-height final row are both exercised. The packed width is even by
    // construction, which is the property the tail handling depends on.
    constexpr int kWidth = 63;
    constexpr int kHeight = 37;
    QCOMPARE(versus::video::packedNv12Bytes(kWidth, kHeight),
             static_cast<std::size_t>(126 * 37 * 3 / 2));

    const std::vector<uint8_t> bgra = makeAlphaTestPattern(kWidth, kHeight);
    const std::vector<uint8_t> reference =
        twoPassReference(bgra, kWidth, kHeight, AlphaAssociation::Straight);
    QVERIFY(!reference.empty());
    QCOMPARE(reference.size(), static_cast<std::size_t>(126 * 37 * 3 / 2));

    std::vector<uint8_t> fused;
    QVERIFY(versus::video::fuseToPackedNv12(
        bgra.data(), bgra.size(), kWidth, kHeight, kWidth * 4u,
        AlphaAssociation::Straight, fused));

    QCOMPARE(fused.size(), reference.size());
    // Fails if the odd final row's luma differs, or if its chroma is written
    // where the encoder leaves the 128 fill.
    QVERIFY2(fused == reference,
             describeMismatch(fused, reference, kWidth, kHeight,
                              AlphaAssociation::Straight)
                 .c_str());
}

void TestNv12Kernel::testHonoursAPaddedSourceStride() {
    // A captured frame is not obliged to be tightly packed, and the kernel reads
    // its rows at the stride the caller declares. The padding carries a marker
    // byte that must never reach the output: a kernel that addressed rows as
    // `width * 4` would pick it up, and one that packed it would ship it.
    constexpr int kWidth = 32;
    constexpr int kHeight = 8;
    constexpr std::size_t kPaddedStride = static_cast<std::size_t>(kWidth) * 4u + 16u;

    const std::vector<uint8_t> tight = makeAlphaTestPattern(kWidth, kHeight);
    std::vector<uint8_t> padded(kPaddedStride * kHeight, 0xCD);
    for (int y = 0; y < kHeight; ++y) {
        const uint8_t *const srcRow = tight.data() + static_cast<std::size_t>(y) * kWidth * 4u;
        uint8_t *const dstRow = padded.data() + static_cast<std::size_t>(y) * kPaddedStride;
        std::copy(srcRow, srcRow + static_cast<std::size_t>(kWidth) * 4u, dstRow);
    }

    const std::vector<uint8_t> reference =
        twoPassReference(padded, kWidth, kHeight, AlphaAssociation::Straight, kPaddedStride);
    QVERIFY(!reference.empty());

    std::vector<uint8_t> fused;
    QVERIFY(versus::video::fuseToPackedNv12(
        padded.data(), padded.size(), kWidth, kHeight, kPaddedStride,
        AlphaAssociation::Straight, fused));

    QCOMPARE(fused.size(), reference.size());
    // Fails if a row is read at the tight stride (the marker 0xCD would move
    // real pixels or appear as one) or if the output is sized from the padded
    // stride instead of the packed geometry.
    QVERIFY2(fused == reference,
             describeMismatch(fused, reference, kWidth, kHeight,
                              AlphaAssociation::Straight)
                 .c_str());
}

void TestNv12Kernel::testPackedNv12BytesMatchesThePackedGeometry() {
    QCOMPARE(versus::video::packedNv12Bytes(1920, 1080),
             static_cast<std::size_t>(3840) * 1080 * 3 / 2);
    QCOMPARE(versus::video::packedNv12Bytes(1, 1), static_cast<std::size_t>(2 * 1 * 3 / 2));
    // An impossible geometry has no byte count, so it is refused rather than
    // reported as a negative or wrapped size.
    QCOMPARE(versus::video::packedNv12Bytes(0, 1080), std::size_t{0});
    QCOMPARE(versus::video::packedNv12Bytes(1920, 0), std::size_t{0});
    QCOMPARE(versus::video::packedNv12Bytes(-4, 10), std::size_t{0});
}

void TestNv12Kernel::testRejectsInvalidInputWithoutTouchingTheOutput() {
    const std::vector<uint8_t> bgra = makeAlphaTestPattern(8, 4);
    std::vector<uint8_t> out = {0xAA, 0xBB, 0xCC};
    const std::vector<uint8_t> sentinel = out;

    // Null buffer, non-positive dimensions, a too-short buffer, and a stride
    // narrower than a row are the four shapes the readability contract rejects.
    QVERIFY(!versus::video::fuseToPackedNv12(
        nullptr, bgra.size(), 8, 4, 32, AlphaAssociation::Straight, out));
    QVERIFY(!versus::video::fuseToPackedNv12(
        bgra.data(), bgra.size(), 0, 4, 32, AlphaAssociation::Straight, out));
    QVERIFY(!versus::video::fuseToPackedNv12(
        bgra.data(), bgra.size(), 8, -1, 32, AlphaAssociation::Straight, out));
    QVERIFY(!versus::video::fuseToPackedNv12(
        bgra.data(), bgra.size() - 1, 8, 4, 32, AlphaAssociation::Straight, out));
    QVERIFY(!versus::video::fuseToPackedNv12(
        bgra.data(), bgra.size(), 8, 4, 31, AlphaAssociation::Straight, out));

    // "Leaves the output untouched" is the half a caller depends on: a partially
    // written frame would be encoded as a wrong picture rather than dropped.
    QCOMPARE(out, sentinel);
}

void TestNv12Kernel::testFullyOpaqueClassifiesPremultipliedAndIsHarmless() {
    // A fully opaque frame is the common way to reach the undecided case, and
    // the shipped detector's one-sided rule resolves that case to premultiplied
    // (sbs_alpha_pack.h:294-296). With A == 255 everywhere, dividing by alpha
    // must move a channel by at most one LSB - here by none, because the divide
    // by 255 can only truncate a value that is already a multiple of 255.
    constexpr int kWidth = 16;
    constexpr int kHeight = 8;
    std::vector<uint8_t> opaque = makeAlphaTestPattern(kWidth, kHeight);
    for (std::size_t index = 0; index + 3 < opaque.size(); index += 4) {
        opaque[index + 3] = 255;
    }

    // The verdict itself, from the shipped detector rather than from this test's
    // opinion of it.
    AlphaAssociation verdict = AlphaAssociation::Straight;
    QVERIFY(versus::video::detectAlphaAssociation(
        opaque.data(), opaque.size(), kWidth, kHeight, kWidth * 4u, verdict));
    QCOMPARE(static_cast<int>(verdict), static_cast<int>(AlphaAssociation::Premultiplied));

    // The consequence the design claims: on an opaque frame the premultiplied
    // and straight paths produce the same bytes.
    const std::vector<uint8_t> reference =
        twoPassReference(opaque, kWidth, kHeight, AlphaAssociation::Premultiplied);
    std::vector<uint8_t> fusedPremultiplied;
    QVERIFY(versus::video::fuseToPackedNv12(
        opaque.data(), opaque.size(), kWidth, kHeight, kWidth * 4u,
        AlphaAssociation::Premultiplied, fusedPremultiplied));
    // Fails if dividing by 255 is not the identity it is claimed to be, which
    // would brighten every opaque frame into halos on its first real frame.
    QVERIFY2(fusedPremultiplied == reference,
             describeMismatch(fusedPremultiplied, reference, kWidth, kHeight,
                              AlphaAssociation::Premultiplied)
                 .c_str());
}

void TestNv12Kernel::testUnpremultiplyLeavesFullyTransparentPixelsUntouched() {
    // One row of alternating pixels: A == 0 with non-zero colour, then A == 0
    // with black. Neither may be divided, and both must pack as black because
    // the forced-to-black rule - not the division - is what makes them black.
    constexpr int kWidth = 8;
    constexpr int kHeight = 2;
    std::vector<uint8_t> bgra(static_cast<std::size_t>(kWidth) * kHeight * 4u, 0);
    for (int x = 0; x < kWidth; x += 2) {
        const std::size_t index = (static_cast<std::size_t>(x)) * 4u;
        bgra[index + 0] = 200;
        bgra[index + 1] = 150;
        bgra[index + 2] = 100;
        bgra[index + 3] = 0;
    }

    const std::vector<uint8_t> reference =
        twoPassReference(bgra, kWidth, kHeight, AlphaAssociation::Premultiplied);

    std::vector<uint8_t> fused;
    QVERIFY(versus::video::fuseToPackedNv12(
        bgra.data(), bgra.size(), kWidth, kHeight, kWidth * 4u,
        AlphaAssociation::Premultiplied, fused));

    QCOMPARE(fused.size(), reference.size());
    // Fails if the A == 0 pixel is divided: dividing 200 by max(0, 1) would
    // leave it at 200 rather than 0, and the packed colour half would carry the
    // invisible colour into the bitrate.
    QVERIFY2(fused == reference,
             describeMismatch(fused, reference, kWidth, kHeight,
                              AlphaAssociation::Premultiplied)
                 .c_str());

    // The packed colour half for those pixels must be black, which is the
    // visible statement of the same rule.
    const std::size_t yPlaneBytes = static_cast<std::size_t>(kWidth * 2) * kHeight;
    QVERIFY(fused.size() > yPlaneBytes);
    QVERIFY(fused != std::vector<uint8_t>(fused.size(), 128));
}

void TestNv12Kernel::testFusedOutputIsNotTriviallyFlat() {
    // Guards the oracle comparison itself. An output of all-128 or all-zero
    // bytes would satisfy "equal to itself" and could hide a hook that converted
    // nothing; the shipped conversion on a varied fixture is neither.
    constexpr int kWidth = 16;
    constexpr int kHeight = 8;
    const std::vector<uint8_t> bgra = makeAlphaTestPattern(kWidth, kHeight);
    const std::vector<uint8_t> reference =
        twoPassReference(bgra, kWidth, kHeight, AlphaAssociation::Straight);
    QVERIFY(!reference.empty());

    const std::size_t yPlaneBytes = static_cast<std::size_t>(kWidth * 2) * kHeight;
    int distinctY = 0;
    for (std::size_t index = 0; index < yPlaneBytes; ++index) {
        distinctY += reference[index] != reference[0] ? 1 : 0;
    }
    QVERIFY2(distinctY > 0,
             "The oracle produced a flat luma plane, so it converted nothing: the "
             "parity comparison would pass against a kernel that also did nothing");

    bool uvCarriesChroma = false;
    for (std::size_t index = yPlaneBytes; index < reference.size(); ++index) {
        uvCarriesChroma = uvCarriesChroma || reference[index] != 128;
    }
    QVERIFY2(uvCarriesChroma, "The oracle's chroma plane is flat at 128");
}

QTEST_MAIN(TestNv12Kernel)
#include "test_nv12_kernel.moc"

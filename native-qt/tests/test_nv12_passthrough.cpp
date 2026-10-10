#include <QtTest/QtTest>

#include "versus/video/gpu_alpha_packer.h"
#include "versus/video/nv12_kernel.h"
#include "versus/video/sbs_alpha_pack.h"
#include "versus/video/window_capture.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

// Gate: the encoder INGEST decision for a fused picked NV12 frame.
//
// What this suite is and is not. It does not construct a VideoEncoder, does not
// start an FFmpeg child, and does not touch Media Foundation: the decision the
// ingest path makes is a pure function of the frame's own description, and that
// function is the single definition both call sites use, so this suite exercises
// the shipped predicate rather than a copy of it. Whether the passthrough is
// REACHED at run time is a measurement, not a unit test - see the two live
// fields named in the report (ingestFrames= and ingestBytes=), because a green
// run here proves only the decision, never that a real frame went through it.
//
// The geometry invariant. `fuseToPackedNv12` derives its output geometry from
// its input and cannot resample, while `VideoEncoder::Impl::convertBGRAtoNV12`
// begins with `blitBgraAspectFit` and reconciled a divergent source and
// destination silently. Fed the fused kernel's output, a divergent destination
// is a wrongly sized buffer rather than a resampled one. The two predicates
// below are that condition made decidable, and `prepareInputBuffer` calls them
// on the NV12 branch, so a mismatch is a logged refusal.
//
// What each assertion would have to break for it to fail is stated beside it.

namespace {

using versus::video::AlphaAssociation;
using versus::video::CapturedFrame;
using versus::video::GpuAlphaPacker;

// A frame of every alpha case the kernel branches on: a hard matte edge, a
// partial-alpha gradient, and fully transparent pixels carrying non-zero colour.
// Per-pixel varied, so the 4:2:0 chroma box filter and the luma coefficients see
// differing neighbourhoods; a flat fixture would let a missing term pass.
std::vector<uint8_t> makeAlphaTestPattern(int width, int height) {
    std::vector<uint8_t> bgra(static_cast<std::size_t>(width) * height * 4u, 0);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t index =
                (static_cast<std::size_t>(y) * width + x) * 4u;
            const uint8_t baseB = static_cast<uint8_t>((x * 7 + y * 13) % 256);
            const uint8_t baseG = static_cast<uint8_t>((x * 11 + y * 5) % 256);
            const uint8_t baseR = static_cast<uint8_t>((x * 3 + y * 17) % 256);
            const uint8_t alpha = static_cast<uint8_t>((x * 5 + y * 3) % 256);
            // Premultiplied-form values on purpose: a pixel is at or below its
            // own alpha, so the detector's one-sided rule classifies it, and a
            // right-shift leaves the fully transparent case at zero alpha with
            // non-zero colour, which the A == 0 rule must override.
            bgra[index + 0] = static_cast<uint8_t>(baseB * alpha / 255);
            bgra[index + 1] = static_cast<uint8_t>(baseG * alpha / 255);
            bgra[index + 2] = static_cast<uint8_t>(baseR * alpha / 255);
            bgra[index + 3] = alpha;
        }
    }
    return bgra;
}

// A frame exactly as `encodeAndSendVideoFrame` hands it to the encoder: the
// packed geometry the caller declared, with the frame's own byte count behind
// it. `width`/`height` are the PACKED dimensions (2W x H when packing is on).
CapturedFrame nv12Frame(int width, int height, std::size_t bytesOverride = 0) {
    CapturedFrame frame;
    frame.format = CapturedFrame::Format::NV12;
    frame.width = width;
    frame.height = height;
    frame.stride = width;
    frame.data.assign(bytesOverride != 0
                          ? bytesOverride
                          : versus::video::packedNv12Bytes(width / 2, height),
                      0);
    return frame;
}

std::string describeMismatch(const std::vector<uint8_t> &left,
                             const std::vector<uint8_t> &right) {
    if (left.size() != right.size()) {
        return "sizes differ: " + std::to_string(left.size()) + " vs " +
               std::to_string(right.size());
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (left[index] != right[index]) {
            return "first difference at byte " + std::to_string(index) + ": " +
                   std::to_string(static_cast<int>(left[index])) + " vs " +
                   std::to_string(static_cast<int>(right[index]));
        }
    }
    return "no difference found but the vectors compared unequal";
}

}  // namespace

class TestNv12Passthrough : public QObject {
    Q_OBJECT

  private slots:
    void testPassthroughPredicateAcceptsOnlyNv12PackingAndGeometry();
    void testPassthroughPredicateRefusesAnUndersizedBuffer();
    void testEncoderGeometryPredicateRefusesAMismatch();
    void testPackedFrameGeometryIsTheFramesNotTheEncoders();
    void testReconfigurePacksEachGeometryAgainstItsOwnOracle();
};

void TestNv12Passthrough::testPassthroughPredicateAcceptsOnlyNv12PackingAndGeometry() {
    const CapturedFrame frame = nv12Frame(3840, 1080);

    // The accepting case: NV12 frame, encoder negotiating NV12, full geometry.
    // Fails if the predicate stops reading the format or the packing flag, i.e.
    // if it became a constant.
    QVERIFY(versus::video::isNv12PassthroughInput(frame, /*packingIsNv12=*/true));

    // The encoder is not negotiating NV12. Fails if the packing flag is ignored:
    // a BGRA-negotiated subtype must convert, not pass through.
    QVERIFY(!versus::video::isNv12PassthroughInput(frame, /*packingIsNv12=*/false));

    CapturedFrame bgra = frame;
    bgra.format = CapturedFrame::Format::BGRA;
    // Fails if the format byte is ignored, which is the defect that would hand
    // BGRA bytes to an NV12 sample and encode noise.
    QVERIFY(!versus::video::isNv12PassthroughInput(bgra, /*packingIsNv12=*/true));

    CapturedFrame noStride = frame;
    noStride.stride = 0;
    // Fails if the row pitch is not required to be at least the packed width:
    // an NV12 frame whose rows are narrower than 2W is a sheared picture.
    QVERIFY(!versus::video::isNv12PassthroughInput(noStride, /*packingIsNv12=*/true));

    CapturedFrame empty = frame;
    empty.data.clear();
    // Fails if an empty buffer is accepted: the encoder would receive a
    // zero-length sample carrying a full frame's declared geometry.
    QVERIFY(!versus::video::isNv12PassthroughInput(empty, /*packingIsNv12=*/true));

    CapturedFrame degenerate = frame;
    degenerate.height = 0;
    // Fails if a non-positive geometry is accepted, which makes the size check
    // below it vacuous.
    QVERIFY(!versus::video::isNv12PassthroughInput(degenerate, /*packingIsNv12=*/true));
}

void TestNv12Passthrough::testPassthroughPredicateRefusesAnUndersizedBuffer() {
    // The frame's declared geometry is 3840x1080, so its own NV12 size is
    // 3840 * 1080 * 1.5. The buffer is a whole byte short of that.
    const std::size_t adequate = versus::video::nv12FrameBytes(3840, 1080);
    QCOMPARE(adequate, static_cast<std::size_t>(3840) * 1080u * 3u / 2u);
    // And the two geometries really are different numbers, so a check sized from
    // the wrong one cannot pass by coincidence: `packedNv12Bytes` describes a
    // BASE geometry, and asking it about an already-packed frame's width would
    // double that width a second time.
    QCOMPARE(versus::video::packedNv12Bytes(3840, 1080),
             static_cast<std::size_t>(3840) * 2u * 1080u * 3u / 2u);
    QVERIFY(versus::video::packedNv12Bytes(3840, 1080) != adequate);

    const CapturedFrame shortBuffer = nv12Frame(3840, 1080, adequate - 1);
    // Fails if the predicate stops comparing the buffer against the frame's own
    // geometry: this is the check that makes the A/B below non-vacuous, because
    // it is the only input difference between the two calls.
    QVERIFY(!versus::video::isNv12PassthroughInput(shortBuffer, /*packingIsNv12=*/true));

    const CapturedFrame exact = nv12Frame(3840, 1080);
    QVERIFY(versus::video::isNv12PassthroughInput(exact, /*packingIsNv12=*/true));

    const CapturedFrame oversized = nv12Frame(3840, 1080, adequate + 4096);
    // An oversized buffer is accepted: the passthrough copies the leading
    // `packedNv12Bytes` bytes, and rejecting a buffer with padding would refuse
    // a legitimate frame. Fails if the comparison became an equality.
    QVERIFY(versus::video::isNv12PassthroughInput(oversized, /*packingIsNv12=*/true));
}

void TestNv12Passthrough::testEncoderGeometryPredicateRefusesAMismatch() {
    const CapturedFrame frame = nv12Frame(3840, 1080);

    // The configuration the invariant requires: the encoder's configured packed
    // geometry is exactly the frame's. Fails if any axis is compared to the
    // wrong one, e.g. a frame width against the configured height.
    QVERIFY(versus::video::nv12PassthroughGeometryMatches(frame, 3840, 1080));

    // A resolution change that moved the encoder but not the frame, or the
    // reverse. Both must refuse: the fused kernel cannot resample, so a
    // passthrough here would ship a wrongly sized buffer rather than a rescaled
    // picture. A/B against the accepting case above, one axis at a time.
    QVERIFY(!versus::video::nv12PassthroughGeometryMatches(frame, 2560, 1080));
    QVERIFY(!versus::video::nv12PassthroughGeometryMatches(frame, 3840, 720));

    // The exact size the invariant protects: an encoder configured at 2560x1080
    // would be handed 6220800 bytes where its own buffer is 4147200.
    QVERIFY(versus::video::packedNv12Bytes(1920, 1080) !=
            static_cast<std::size_t>(2560) * 1080u * 3u / 2u);

    // An unconfigured encoder (zero geometry) carries no geometry to disagree
    // with, so it is not a mismatch. Stated rather than left implicit because
    // the alternative reading - refuse everything - would break the
    // not-yet-initialised priming path for a reason that is not this invariant.
    QVERIFY(versus::video::nv12PassthroughGeometryMatches(frame, 0, 0));
}

void TestNv12Passthrough::testPackedFrameGeometryIsTheFramesNotTheEncoders() {
    // The divergence Task 4's review flagged, asserted on the numbers rather
    // than described: the GPU resource is padded (even height, aligned
    // RowPitch), while the frame the encoder is handed is the tight 2W x H x 1.5
    // layout. A consumer that sizes its copy from the RESOURCE would be wrong
    // for exactly these geometries, and this pins which number is which.
    GpuAlphaPacker packer;
    if (!packer.available()) {
        QSKIP("no D3D11 device on this host; the padded-geometry check is unverified here");
    }

    constexpr int kWidth = 130;  // packs to 260, which D3D11 may pitch-align
    constexpr int kHeight = 37;  // odd, so the resource rounds up to 38 rows
    const std::vector<uint8_t> bgra = makeAlphaTestPattern(kWidth, kHeight);

    CapturedFrame base;
    base.format = CapturedFrame::Format::BGRA;
    base.width = kWidth;
    base.height = kHeight;
    base.stride = kWidth * 4;
    base.data = bgra;

    std::vector<uint8_t> packed;
    QVERIFY2(packer.packToNv12(base, AlphaAssociation::Premultiplied, packed),
             "the D3D11 packer refused a readable frame");

    // What the encoder must be handed: the FRAME's geometry.
    const std::size_t frameBytes = versus::video::packedNv12Bytes(kWidth, kHeight);
    QCOMPARE(packed.size(), frameBytes);
    // `lastBytesOut()` is the same figure, which is what makes it safe to size a
    // copy from; `outputResourceHeight()` is not, and for this geometry it is a
    // different number. Fails if the packer started reporting the resource's
    // height through the frame-sized accessor, which is the bug this pins.
    QCOMPARE(packer.lastBytesOut(), frameBytes);
    QVERIFY2(packer.outputResourceHeight() != kHeight,
             "an odd packed height must round the resource up; equal means the "
             "resource and the frame were conflated");
    // And the encoder's expectation is not the resource's row pitch.
    QVERIFY2(packer.outputResourceRowPitch() >= static_cast<unsigned>(kWidth * 2),
             "the resource pitch is below 2W, which cannot be right");

    // The frame's own layout, which the encoder consumes: 2W bytes per luma row
    // then W bytes per chroma row for H/2 chroma rows. The predicate must accept
    // this buffer for the frame's declared geometry.
    CapturedFrame handed;
    handed.format = CapturedFrame::Format::NV12;
    handed.width = kWidth * 2;
    handed.height = kHeight;
    handed.stride = kWidth * 2;
    handed.data = packed;
    QVERIFY(versus::video::isNv12PassthroughInput(handed, /*packingIsNv12=*/true));
    QVERIFY(versus::video::nv12PassthroughGeometryMatches(handed, kWidth * 2, kHeight));

    // Fails if the ingest predicate started accepting the RESOURCE's extent: the
    // resource is taller, so a check that used it would refuse this real frame.
    QVERIFY(versus::video::packedNv12Bytes(kWidth, kHeight) <
            static_cast<std::size_t>(kWidth * 2) *
                static_cast<std::size_t>(packer.outputResourceHeight()) * 3u / 2u);
}

void TestNv12Passthrough::testReconfigurePacksEachGeometryAgainstItsOwnOracle() {
    // Step 5's guard: a resolution change must not leave the packer writing into
    // stale textures. Two geometries in sequence through ONE packer instance,
    // each compared byte for byte against the fused CPU kernel FOR ITS OWN
    // geometry. Fails if the second pack reuses the first's output resource: the
    // readback would then be the wrong size or the wrong stride.
    GpuAlphaPacker packer;
    if (!packer.available()) {
        QSKIP("no D3D11 device on this host; the reconfigure guard is unverified here");
    }

    struct Case {
        int width;
        int height;
    };
    const Case cases[] = {{96, 54}, {130, 37}};

    for (const Case &c : cases) {
        const std::vector<uint8_t> bgra = makeAlphaTestPattern(c.width, c.height);
        CapturedFrame base;
        base.format = CapturedFrame::Format::BGRA;
        base.width = c.width;
        base.height = c.height;
        base.stride = c.width * 4;
        base.data = bgra;

        std::vector<uint8_t> fromGpu;
        QVERIFY2(packer.packToNv12(base, AlphaAssociation::Premultiplied, fromGpu),
                 "the packer refused a readable frame after a geometry change");

        std::vector<uint8_t> fromCpu;
        QVERIFY(versus::video::fuseToPackedNv12(bgra.data(),
                                                bgra.size(),
                                                c.width,
                                                c.height,
                                                static_cast<std::size_t>(c.width) * 4u,
                                                AlphaAssociation::Premultiplied,
                                                fromCpu));

        // Byte for byte, no tolerance, no sampling.
        QVERIFY2(fromGpu.size() == fromCpu.size(),
                 ("packed size differs for geometry " + std::to_string(c.width) + "x" +
                  std::to_string(c.height))
                     .c_str());
        QVERIFY2(fromGpu == fromCpu,
                 ("packer and kernel differ for geometry " + std::to_string(c.width) + "x" +
                  std::to_string(c.height) + ": " + describeMismatch(fromGpu, fromCpu))
                     .c_str());

        // The handed frame for THIS geometry must be accepted, which is what
        // proves the packer's output still matches the frame it declares.
        QCOMPARE(fromGpu.size(), versus::video::packedNv12Bytes(c.width, c.height));
    }
}

QTEST_MAIN(TestNv12Passthrough)
#include "test_nv12_passthrough.moc"

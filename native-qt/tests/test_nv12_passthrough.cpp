#include <QtTest/QtTest>

#include "versus/video/encoder_output_config.h"
#include "versus/video/gpu_alpha_packer.h"
#include "versus/video/nv12_kernel.h"
#include "versus/video/sbs_alpha_pack.h"
#include "versus/video/video_encoder.h"
#include "versus/video/window_capture.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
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

namespace versus::video {

// The test-only bridge to VideoEncoder::Impl::prepareExternalInputFrame, declared
// here rather than in a product header so no shipped translation unit can call it.
// Defined in video_encoder.cpp as a forwarding call into the real branch, the same
// shape as the oracle hook in test_nv12_kernel.cpp. It exists because assertions
// about a predicate cannot pin the CALL: an edit restoring the replaced
// `if (input.format == NV12 && packing == NV12) { out = input.data; }` leaves every
// one of them green while disconnecting the geometry guard on a live path.
bool testOnlyPrepareExternalInputForIngest(const CapturedFrame &input,
                                           int encoderWidth,
                                           int encoderHeight,
                                           std::vector<uint8_t> &out,
                                           std::size_t &ingestBytes);

}  // namespace versus::video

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


// The hand-off gates need a GPU packer, its device, an in-process hardware MFT and
// a surface: the same ingredients the shipped packed path uses. A fixture the
// packer reads and a BGRA texture holding it, built on the packer's own device -
// which is the only device that can pack it, and the one the encoder adopts.
std::vector<uint8_t> makeHandoffFixture(int width, int height, int seed) {
    std::vector<uint8_t> bgra(static_cast<std::size_t>(width) * height * 4u, 0);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * width + x) * 4u;
            const int a = 40 + ((x * 5 + y * 3 + seed * 17) % 216);
            bgra[i + 0] = static_cast<uint8_t>((x * 7 + y * 29 + seed) % 256);
            bgra[i + 1] = static_cast<uint8_t>((x * 13 + y * 3 + seed * 3) % 256);
            bgra[i + 2] = static_cast<uint8_t>((x * 5 + y * 17 + seed * 7) % 256);
            bgra[i + 3] = static_cast<uint8_t>(a);
        }
    }
    return bgra;
}

Microsoft::WRL::ComPtr<ID3D11Texture2D> makeHandoffSourceTexture(GpuAlphaPacker &packer,
                                                               const std::vector<uint8_t> &bgra,
                                                               int width,
                                                               int height) {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA initial{bgra.data(), static_cast<UINT>(width * 4), 0};
    if (packer.device() == nullptr ||
        FAILED(packer.device()->CreateTexture2D(&desc, &initial, texture.GetAddressOf()))) {
        texture.Reset();
    }
    return texture;
}

// The packed-path encoder config: the app's own derivation, so the wire geometry is
// doubled in exactly one place.
versus::video::EncoderConfig handoffEncoderConfig(int baseWidth, int baseHeight) {
    versus::video::EncoderConfig base;
    base.codec = versus::video::VideoCodec::H264;
    base.preferredHardware = versus::video::HardwareEncoder::NVENC;
    base.forceFfmpegNvenc = false;
    base.enableAlpha = false;
    base.alphaPacking = versus::video::AlphaPacking::SideBySideHorizontal;
    base.width = baseWidth;
    base.height = baseHeight;
    base.frameRate = 60;
    base.bitrate = 4000;
    base.minBitrate = 2000;
    base.maxBitrate = 8000;
    base.gopSize = 60;
    base.bFrames = 0;
    base.lowLatency = true;
    return versus::video::primaryVideoEncoderConfig(base);
}

}  // namespace

class TestNv12Passthrough : public QObject {
    Q_OBJECT

  private slots:
    void testPassthroughPredicateAcceptsOnlyNv12PackingAndGeometry();
    void testPassthroughPredicateRefusesAnUndersizedBuffer();
    void testPassthroughPredicateRefusesPaddedRows();
    void testEncoderGeometryPredicateRefusesAMismatch();
    void testPackedFrameGeometryIsTheFramesNotTheEncoders();
    void testScaledPackDeclaresTheGeometryItProduced();
    void testReconfigurePacksEachGeometryAgainstItsOwnOracle();
    void testIngestBranchAcceptsAMatchingFrameAndCopiesExactly();
    void testIngestBranchRefusesAMismatchedFrameBeforeCopying();
    void testPackedHandoffOwnershipRuleIsEnforced();
    void testPackedTextureHandoffMatchesTheHostPathBitExactly();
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
    // `nv12FrameBytes` bytes, and rejecting a buffer with extra bytes would refuse
    // a legitimate frame. Fails if the size comparison became an equality.
    QVERIFY(versus::video::isNv12PassthroughInput(oversized, /*packingIsNv12=*/true));
}

// A padded row pitch is REFUSED, not tolerated. Both consumers treat the buffer as
// a contiguous NV12 image - the FFmpeg branch copies `W * H * 1.5` bytes straight
// out of it and the MF branch forwards the whole vector - so a stride wider than
// the row would shift every row after the first and ship a sheared picture that
// passed every other check in this file.
void TestNv12Passthrough::testPassthroughPredicateRefusesPaddedRows() {
    const CapturedFrame contiguous = nv12Frame(3840, 1080);
    QCOMPARE(contiguous.stride, contiguous.width);
    QVERIFY(versus::video::isNv12PassthroughInput(contiguous, /*packingIsNv12=*/true));

    CapturedFrame padded = contiguous;
    padded.stride = contiguous.width + 256;
    // The buffer is oversized by the same padding, so the SIZE check passes and
    // the stride check is the only thing standing between this and a sheared
    // frame. Fails if the requirement goes back to `stride >= width`, which is the
    // BGRA idiom (`stride >= width * 4`) where the tolerance is real because the
    // conversion walks rows by the stride - and which reads as generous rather
    // than as the defect it is.
    padded.data.assign(versus::video::nv12FrameBytes(padded.width, padded.height) +
                           static_cast<std::size_t>(padded.stride) * padded.height,
                       0);
    QVERIFY(versus::video::isNv12PassthroughInput(padded, /*packingIsNv12=*/true) == false);

    // And the same frame with the padding removed is accepted, so the assertion
    // above is about the stride alone and not about the buffer's size.
    padded.stride = contiguous.width;
    QVERIFY(versus::video::isNv12PassthroughInput(padded, /*packingIsNv12=*/true));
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

// The producer's DECLARATION, which is where the live failure of 2026-10-10 lived:
// `packAlphaFrameForHq` packed at the encoder's base geometry and then declared
// `frame.width * 2 x frame.height` - the CAPTURE's geometry. Whenever the pack had
// to scale (a 1920x1080 capture into a 1280x720 base) the frame described a buffer
// 2.25x larger than it carried, and both ingest paths size the buffer from the
// frame's own fields, so every frame was refused: 2 919 x Media Foundation
// `Unsupported input conversion path frameFormat=1 subtype=NV12` and 7 919 x FFmpeg
// `Unsupported input pixel format 1`, against ZERO of either whenever the capture
// and base geometries were equal. Extracted so the declaration is decidable
// without a VersusApp, the same shape `testOnlyPrepareExternalInputForIngest` uses
// for the branch.
//
// What this cannot pin: WHICH geometry the caller passes. That is one line at the
// call site, and the helper's size check turns a wrong pair into a loud producer
// refusal rather than a frame that lies about its own size.
void TestNv12Passthrough::testScaledPackDeclaresTheGeometryItProduced() {
    constexpr int kCaptureWidth = 1920;
    constexpr int kCaptureHeight = 1080;
    constexpr int kBaseWidth = 1280;
    constexpr int kBaseHeight = 720;

    // The buffer the scaled pass writes: 2560x720 of packed NV12. The declaration
    // is the one the old producer left - the capture's doubled width.
    CapturedFrame scaled =
        nv12Frame(kBaseWidth * 2, kBaseHeight);
    scaled.width = kCaptureWidth * 2;
    scaled.height = kCaptureHeight;
    scaled.stride = kCaptureWidth * 2;
    QVERIFY(scaled.data.size() == versus::video::nv12FrameBytes(kBaseWidth * 2, kBaseHeight));
    QVERIFY(scaled.data.size() < versus::video::nv12FrameBytes(scaled.width, scaled.height));

    // The mechanism, pinned: the predicate sizes the buffer from these fields, so
    // the mis-declared frame is refused. Fails if the predicate stops reading the
    // frame's own geometry - which is the check that makes this test's subject a
    // refusal rather than a comment.
    QVERIFY(!versus::video::isNv12PassthroughInput(scaled, /*packingIsNv12=*/true));

    // The fix: the declaration is the geometry the pass PRODUCED, and it agrees
    // with the buffer. Fails if the declaration is taken from anything but the
    // packed base geometry - the capture's, the encoder's wire geometry, or the
    // frame's own previous fields (each of which is a different number here:
    // 3840x1080, 2560x720 and 3840x1080 respectively).
    QVERIFY(versus::video::declarePackedFrameGeometry(scaled, kBaseWidth, kBaseHeight));
    QCOMPARE(scaled.width, kBaseWidth * 2);
    QCOMPARE(scaled.height, kBaseHeight);
    // NV12's luma row pitch is its width, so the stride must move with it.
    QCOMPARE(scaled.stride, kBaseWidth * 2);
    QVERIFY(versus::video::isNv12PassthroughInput(scaled, /*packingIsNv12=*/true));
    QVERIFY(versus::video::nv12PassthroughGeometryMatches(scaled, kBaseWidth * 2, kBaseHeight));

    // The size check the declaration subsumes, still a check: a buffer that does
    // not owe the declared geometry is refused rather than declared. Fails if the
    // declaration became unconditional, which is how a wrongly sized buffer reaches
    // an encoder whose sample size comes from its own configuration.
    CapturedFrame truncated = scaled;
    truncated.data.pop_back();
    QVERIFY(!versus::video::declarePackedFrameGeometry(truncated, kBaseWidth, kBaseHeight));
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

// The ingest BRANCH, not the predicate. These two assertions are the ones that go
// red if someone restores the code this task replaced -
//
//     if (input.format == NV12 && packing == NV12) { out = input.data; return true; }
//
// - because they call the shipping `prepareExternalInputFrame` through a forwarding
// bridge rather than asking the predicate what it thinks. Every other assertion in
// this file stays green under that edit, which is exactly the gap the reviewer
// identified.
void TestNv12Passthrough::testIngestBranchAcceptsAMatchingFrameAndCopiesExactly() {
    constexpr int kPackedWidth = 3840;
    constexpr int kPackedHeight = 1080;
    CapturedFrame frame = nv12Frame(kPackedWidth, kPackedHeight);
    // Make the bytes distinguishable from the fresh buffer's zeros so a copy of
    // the wrong region cannot pass as the right one.
    for (std::size_t i = 0; i < frame.data.size(); ++i) {
        frame.data[i] = static_cast<uint8_t>((i * 31 + 7) % 251);
    }

    std::vector<uint8_t> prepared;
    std::size_t ingestBytes = 0;
    QVERIFY2(versus::video::testOnlyPrepareExternalInputForIngest(
                 frame, kPackedWidth, kPackedHeight, prepared, ingestBytes),
             "the ingest branch refused a frame whose geometry matches the encoder's");

    // The copied byte count is the FRAME's NV12 size, and the recorded ingest
    // figure is the same number - i.e. the buffer the encoder is handed is exactly
    // the frame. Fails if the branch ever sizes its output from the RESOURCE's
    // geometry (an even-height/pitch-padded extent), which is the trap Task 4's
    // review flagged.
    const std::size_t expected = versus::video::nv12FrameBytes(kPackedWidth, kPackedHeight);
    QCOMPARE(prepared.size(), expected);
    QCOMPARE(ingestBytes, expected);

    // Byte for byte, no tolerance: the passthrough is a copy, not a conversion.
    QVERIFY2(prepared == frame.data, "the passthrough copied different bytes");
}

void TestNv12Passthrough::testIngestBranchRefusesAMismatchedFrameBeforeCopying() {
    // The frame DECLARES 5120 x 2160, which owes 16 588 800 bytes; its buffer is
    // 17 000 000, so the size predicate is satisfied and the frame is one the
    // passthrough would legitimately accept on its own terms. The encoder is
    // configured at 2560 x 1080, whose copy is 4 147 200 bytes.
    //
    // On this branch the copy length comes from the CONFIGURED geometry
    // (`dstW * dstH * 1.5`), which is now LESS than the buffer, so the mutation
    // that removes the guard yields a truncated picture rather than a read past the
    // end. The over-read direction needs a frame smaller than the configuration,
    // which the predicate refuses before the copy could reach it; this fixture
    // exercises the direction the guard is the only defence for, and it is bounded
    // on purpose so a mutated build reports a FAILURE instead of taking the suite
    // down with it.
    constexpr int kFrameWidth = 5120;
    constexpr int kFrameHeight = 2160;
    constexpr int kEncoderWidth = 2560;
    constexpr int kEncoderHeight = 1080;
    QVERIFY(versus::video::nv12FrameBytes(kEncoderWidth, kEncoderHeight) < 17000000u);
    QVERIFY(versus::video::nv12FrameBytes(kFrameWidth, kFrameHeight) < 17000000u);

    const CapturedFrame frame = nv12Frame(kFrameWidth, kFrameHeight, 17000000u);
    // The predicate alone accepts it, so the refusal below can only come from the
    // geometry guard.
    QVERIFY(versus::video::isNv12PassthroughInput(frame, /*packingIsNv12=*/true));
    QVERIFY(!versus::video::nv12PassthroughGeometryMatches(frame, kEncoderWidth, kEncoderHeight));

    std::vector<uint8_t> prepared;
    std::size_t ingestBytes = 0;
    QVERIFY2(!versus::video::testOnlyPrepareExternalInputForIngest(
                 frame, kEncoderWidth, kEncoderHeight, prepared, ingestBytes),
             "the ingest branch accepted a frame whose geometry disagrees with the encoder's, "
             "so it copied a length derived from the configuration and not from the buffer");

    // Untouched on refusal, which is the same contract the GPU packer keeps: a
    // refused frame must not leave a half-written buffer for a fallback to ship.
    QVERIFY(prepared.empty());
    QCOMPARE(ingestBytes, std::size_t(0));

    // A/B on the geometry alone: the same frame is accepted when the encoder is
    // configured to match its DECLARED size, so the refusal above is about the
    // mismatch and not about the fixture. (Its buffer is short of its own
    // declaration, which this passthrough does not check - the predicate bounds the
    // copy from below and the guard keeps the two geometries equal from above.)
    QVERIFY(versus::video::testOnlyPrepareExternalInputForIngest(
        frame, kFrameWidth, kFrameHeight, prepared, ingestBytes));
    QCOMPARE(prepared.size(), versus::video::nv12FrameBytes(kFrameWidth, kFrameHeight));
    QCOMPARE(ingestBytes, versus::video::nv12FrameBytes(kFrameWidth, kFrameHeight));
}

// Gate: the hand-off's OWNERSHIP RULE, which is what makes reusing a pooled surface
// safe. The rule is not "the pool has two surfaces"; it is "nothing is handed over
// until the transform has produced output since the last hand-off", because a
// produced output is the only evidence this MFT gives that it has consumed the
// input. The finding that required this pointed out, correctly, that every measured
// run encoded every frame - so the miss path never fired and run-to-run green proved
// nothing. This case drives the miss through the encoder's own test seam and then
// asserts the whole recovery: hand-off refused, capability reported false for the
// next frame, host path still encodes, confirmation clears on the produced packet,
// hand-off resumes.
//
// Fails if: a hand-off is accepted while one is unconfirmed (the defect the finding
// names), or the rule never clears and the stream is stuck on the host path forever.
void TestNv12Passthrough::testPackedHandoffOwnershipRuleIsEnforced() {
    if (!qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM") && qgetenv("QT_QPA_PLATFORM") == "offscreen") {
        // Nothing to do with rendering: the case needs a real D3D11 device.
    }
    const int baseWidth = 320;
    const int baseHeight = 180;
    const int wireWidth = baseWidth * 2;
    const int wireHeight = baseHeight;
    const versus::video::EncoderConfig config = handoffEncoderConfig(baseWidth, baseHeight);

    GpuAlphaPacker packer;
    if (!packer.available()) {
        QSKIP("no D3D11 device on this host");
    }
    const std::vector<uint8_t> fixture = makeHandoffFixture(baseWidth, baseHeight, 1);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> source =
        makeHandoffSourceTexture(packer, fixture, baseWidth, baseHeight);
    QVERIFY2(source != nullptr, "could not create the source texture on the packer's device");

    versus::video::VideoEncoder encoder;
    encoder.adoptD3D11Device(packer.device());
    if (!encoder.initialize(config)) {
        QSKIP("the in-process encoder did not initialise on this host");
    }
    if (!encoder.isHardwareEncoderActive()) {
        QSKIP("no in-process hardware MFT on this host");
    }
    QVERIFY2(encoder.acceptsPackedNv12Texture(wireWidth, wireHeight),
             "the hand-off was not reported as possible on a hardware in-process encoder");

    // P1: the byte surface, once a byte pack has produced it, must never be selected by
    // a later hand-off - however many byte packs and hand-offs alternate. Remembered
    // here and checked on every hand-off below, which is what makes the slot arithmetic
    // (`^= 1` against a three-way resolver) fail this gate instead of passing silently.
    ID3D11Texture2D *bytePackSurface = nullptr;
    const auto packToSurface = [&]() {
        const bool ok = packer.packToPackedTexture(source.Get(), baseWidth, baseHeight, baseWidth,
                                                   baseHeight, AlphaAssociation::Straight);
        if (ok && bytePackSurface != nullptr) {
            // QVERIFY2 cannot be used inside this lambda: it returns from the lambda.
            if (packer.outputTexture() == bytePackSurface) {
                qWarning("a hand-off selected the byte-pack surface");
            }
        }
        return ok;
    };
    const auto packToBytes = [&]() {
        std::vector<uint8_t> packed;
        const bool ok = packer.packScaledToNv12(source.Get(), baseWidth, baseHeight, baseWidth,
                                                baseHeight, AlphaAssociation::Straight, packed);
        versus::video::CapturedFrame frame;
        frame.format = CapturedFrame::Format::NV12;
        frame.width = wireWidth;
        frame.height = wireHeight;
        frame.stride = wireWidth;
        frame.data = std::move(packed);
        frame.timestamp = 1000000;
        return std::make_pair(ok, frame);
    };

    // 1. A confirmed hand-off: the call produced this frame's packet, so nothing is
    //    outstanding and the next hand-off is allowed.
    QVERIFY(packToSurface());
    ID3D11Texture2D *const handledOver = packer.outputTexture();
    {
        versus::video::EncodedPacket packet;
        QVERIFY(encoder.encodePackedTextureWithSourceTimestamp(
            handledOver, wireWidth, wireHeight, 1000000, packet, 1000000));
    }
    QVERIFY2(!encoder.packedTextureHandoffUnconfirmed(), "a produced packet left the hand-off unconfirmed");
    QVERIFY2(encoder.acceptsPackedNv12Texture(wireWidth, wireHeight),
             "the hand-off did not resume after a confirmed encode");

    // 2. A bounded miss: the call produced nothing, so the surface its sample points
    //    at must not be handed over - nor may the pooled alternate be treated as
    //    automatically safe.
    versus::video::VideoEncoder::testOnlySimulateHandoffMiss(true);
    QVERIFY(packToSurface());
    {
        versus::video::EncodedPacket packet;
        QVERIFY2(!encoder.encodePackedTextureWithSourceTimestamp(
                     packer.outputTexture(), wireWidth, wireHeight, 1010000, packet, 1010000),
                 "an unconfirmed hand-off was reported as encoded");
    }
    QVERIFY2(encoder.packedTextureHandoffUnconfirmed(),
             "a bounded miss left the hand-off confirmed, which is the defect the rule exists for");
    QVERIFY2(!encoder.acceptsPackedNv12Texture(wireWidth, wireHeight),
             "the encoder still claimed it could take a surface while one was unconfirmed: the "
             "caller would overwrite a surface the transform may still be reading");

    // 3. The host-byte path is what the caller takes for that frame, and the packet it
    //    produces is the confirmation that clears the block.
    //
    //    The pack must land OUTSIDE the hand-off pool: one frame after a miss the
    //    transform can still be reading the surface it was handed, and a byte pack
    //    that reused that allocation would rewrite the pixels under the submission
    //    the miss left outstanding. The surface it writes is asserted different from
    //    the one handed over above, on the packer's own accessor.
    {
        const auto byteFrame = packToBytes();
        QVERIFY2(byteFrame.first, "the host-byte pack failed while testing the fallback");
        QVERIFY2(packer.outputTexture() != handledOver,
                 "the host-byte pack wrote the surface that was handed over and may still be in "
                 "the transform's hands");
        bytePackSurface = packer.outputTexture();
        versus::video::CapturedFrame frame = byteFrame.second;
        frame.timestamp = 1020000;
        versus::video::EncodedPacket packet;
        QVERIFY2(encoder.encodeWithSourceTimestamp(frame, packet, 1020000),
                 "the host-byte path did not encode while the hand-off was blocked");
    }
    QVERIFY2(!encoder.packedTextureHandoffUnconfirmed(),
             "a produced packet did not clear the pending hand-off confirmation");
    QVERIFY2(encoder.acceptsPackedNv12Texture(wireWidth, wireHeight),
             "the hand-off did not resume after the host path confirmed consumption");

    // 4. And it really resumes: a surface frame encodes again.
    QVERIFY(packToSurface());
    QVERIFY2(bytePackSurface == nullptr || packer.outputTexture() != bytePackSurface,
             "after a host-byte pack the hand-off selected the BYTE surface: the next byte pack "
             "would rewrite a surface the transform may still be coding");
    {
        versus::video::EncodedPacket packet;
        QVERIFY2(encoder.encodePackedTextureWithSourceTimestamp(
                     packer.outputTexture(), wireWidth, wireHeight, 1030000, packet, 1030000),
                 "the hand-off did not resume after a confirmed frame");
        QVERIFY(!packet.data.empty());
    }
    QVERIFY(encoder.packedTextureHandoffs() >= 3);

    // 5. A packet that answers an EARLIER submission does not confirm this one. The
    //    transform is async and answers in submission order, so "a packet came out"
    //    is not the same as "this surface was consumed" - the seam makes one call
    //    return an earlier frame's packet while this input was accepted, which is
    //    precisely the state the old produced-a-packet test got wrong.
    QVERIFY(packToSurface());
    QVERIFY2(packer.outputTexture() != bytePackSurface,
             "a hand-off after the fallback byte pack selected the byte surface");
    const bool confirmedAfterLast = !encoder.packedTextureHandoffUnconfirmed();
    QVERIFY2(confirmedAfterLast, "the previous frame left the hand-off unconfirmed unexpectedly");
    versus::video::VideoEncoder::testOnlySimulateHandoffPrefetchedPacket(true);
    {
        versus::video::EncodedPacket packet;
        QVERIFY2(encoder.encodePackedTextureWithSourceTimestamp(
                     packer.outputTexture(), wireWidth, wireHeight, 1040000, packet, 1040000),
                 "the call that returned an earlier packet was reported as a failure");
    }
    QVERIFY2(encoder.packedTextureHandoffUnconfirmed(),
             "a packet from an earlier submission confirmed THIS surface: the transform may still "
             "be reading it and the pool would reuse it");
    QVERIFY2(!encoder.acceptsPackedNv12Texture(wireWidth, wireHeight),
             "the encoder claimed it could take another surface after an unconfirmed submission");
    // ... and the host path is what clears it.
    {
        const auto byteFrame = packToBytes();
        QVERIFY(byteFrame.first);
        versus::video::CapturedFrame frame = byteFrame.second;
        frame.timestamp = 1050000;
        versus::video::EncodedPacket packet;
        QVERIFY(encoder.encodeWithSourceTimestamp(frame, packet, 1050000));
    }
    QVERIFY2(!encoder.packedTextureHandoffUnconfirmed(),
             "a later produced packet did not clear the unconfirmed hand-off");

    // 6. The invariant, once more after a SECOND byte pack in the same session: the
    //    alternation between byte packs and hand-offs must not walk the slot counter
    //    onto the byte surface (0 -> byte -> 0/1 -> byte -> ...).
    QVERIFY(packToSurface());
    QVERIFY2(packer.outputTexture() != bytePackSurface,
             "the hand-off selected the byte surface after repeated byte-pack/hand-off alternation");
    {
        versus::video::EncodedPacket packet;
        QVERIFY(encoder.encodePackedTextureWithSourceTimestamp(
            packer.outputTexture(), wireWidth, wireHeight, 1060000, packet, 1060000));
    }
    QVERIFY(packToSurface());
    QVERIFY2(packer.outputTexture() != bytePackSurface,
             "the hand-off selected the byte surface on the second alternation");
}

// Gate: does the transform read the SAME PICTURE through the surface as through
// memory? The only direct answer is the coded output: the same fixture and settings
// encoded through both transports must produce identical H.264, and the surface must
// still equal the CPU kernel after every encode. The earlier evidence stopped at the
// surface BEFORE the hand-off, which shows the pack wrote the right bytes and says
// nothing about what the transform read.
//
// Fails if: the transform reads a surface the packer has already rewritten, or reads
// it before the dispatch finished (a torn frame cannot code to the same bytes), or
// the two transports diverge for any other reason.
void TestNv12Passthrough::testPackedTextureHandoffMatchesTheHostPathBitExactly() {
    const int baseWidth = 320;
    const int baseHeight = 180;
    const int wireWidth = baseWidth * 2;
    const int wireHeight = baseHeight;
    const int frames = 45;
    const versus::video::EncoderConfig config = handoffEncoderConfig(baseWidth, baseHeight);

    GpuAlphaPacker packer;
    if (!packer.available()) {
        QSKIP("no D3D11 device on this host");
    }
    // Four fixtures cycled through the SOURCE TEXTURE - uploaded per frame, because a
    // static source would let a torn read still match the previous frame's bytes.
    std::vector<std::vector<uint8_t>> fixtures;
    for (int i = 0; i < 4; ++i) {
        fixtures.push_back(makeHandoffFixture(baseWidth, baseHeight, i + 1));
    }
    Microsoft::WRL::ComPtr<ID3D11Texture2D> source =
        makeHandoffSourceTexture(packer, fixtures.front(), baseWidth, baseHeight);
    QVERIFY2(source != nullptr, "could not create the source texture on the packer's device");

    std::vector<std::vector<uint8_t>> hostPackets;
    std::map<std::int64_t, std::vector<uint8_t>> referenceByTimestamp;
    {
        versus::video::VideoEncoder hostEncoder;
        if (!hostEncoder.initialize(config)) {
            QSKIP("the in-process encoder did not initialise on this host");
        }
        if (!hostEncoder.isHardwareEncoderActive()) {
            QSKIP("no in-process hardware MFT on this host");
        }
        for (int i = 0; i < frames; ++i) {
            const std::int64_t ts = 2000000 + static_cast<std::int64_t>(i) * 166667;
            // The source texture carries THIS frame's fixture: a static source would
            // let a torn read still match the previous frame, which is the defect the
            // comparison exists to catch.
            {
                const std::vector<uint8_t> &f = fixtures[static_cast<std::size_t>(i) % fixtures.size()];
                std::lock_guard<std::mutex> lock(packer.contextMutex());
                packer.immediateContext()->UpdateSubresource(
                    source.Get(), 0, nullptr, f.data(), static_cast<UINT>(baseWidth * 4), 0);
            }
            std::vector<uint8_t> packed;
            QVERIFY(packer.packScaledToNv12(source.Get(), baseWidth, baseHeight, baseWidth,
                                            baseHeight, AlphaAssociation::Straight, packed));
            versus::video::CapturedFrame frame;
            frame.format = CapturedFrame::Format::NV12;
            frame.width = wireWidth;
            frame.height = wireHeight;
            frame.stride = wireWidth;
            frame.data = std::move(packed);
            frame.timestamp = ts;
            versus::video::EncodedPacket packet;
            QVERIFY(hostEncoder.encodeWithSourceTimestamp(frame, packet, ts));
            hostPackets.push_back(packet.data);
            referenceByTimestamp[packet.pts] = packet.data;
        }
    }

    versus::video::VideoEncoder surfaceEncoder;
    surfaceEncoder.adoptD3D11Device(packer.device());
    if (!surfaceEncoder.initialize(config)) {
        QSKIP("the in-process encoder did not initialise on the packer's device");
    }
    QVERIFY2(surfaceEncoder.acceptsPackedNv12Texture(wireWidth, wireHeight),
             "the hand-off was not available on the surface encoder");

    int compared = 0;
    int missFrame = -1;
    int recoveredPackets = 0;
    int handoffAttempts = 0;
    ID3D11Texture2D *handedOverFromPreviousFrame = nullptr;
    // P1: whatever the fallback byte packs wrote, no hand-off may select it.
    ID3D11Texture2D *bytePackSurface = nullptr;
    for (int i = 0; i < frames; ++i) {
        const std::int64_t ts = 2000000 + static_cast<std::int64_t>(i) * 166667;
        const std::vector<uint8_t> &fixture = fixtures[static_cast<std::size_t>(i) % fixtures.size()];
        {
            std::lock_guard<std::mutex> lock(packer.contextMutex());
            packer.immediateContext()->UpdateSubresource(
                source.Get(), 0, nullptr, fixture.data(), static_cast<UINT>(baseWidth * 4), 0);
        }
        // The app's own decision, per frame: hand over only while the previous
        // submission is confirmed; otherwise take the host-byte path.
        if (!surfaceEncoder.acceptsPackedNv12Texture(wireWidth, wireHeight)) {
            std::vector<uint8_t> packedBytes;
            QVERIFY(packer.packScaledToNv12(source.Get(), baseWidth, baseHeight, baseWidth,
                                            baseHeight, AlphaAssociation::Straight, packedBytes));
            QVERIFY2(packer.outputTexture() != handedOverFromPreviousFrame,
                     "the host-byte fallback wrote the surface the transform may still hold");
            bytePackSurface = packer.outputTexture();
            versus::video::CapturedFrame byteFrame;
            byteFrame.format = CapturedFrame::Format::NV12;
            byteFrame.width = wireWidth;
            byteFrame.height = wireHeight;
            byteFrame.stride = wireWidth;
            byteFrame.data = std::move(packedBytes);
            byteFrame.timestamp = ts;
            versus::video::EncodedPacket recovered;
            QVERIFY2(surfaceEncoder.encodeWithSourceTimestamp(byteFrame, recovered, ts),
                     "the host-byte fallback did not encode the blocked frame");
            if (recoveredPackets < 4) {
                const auto reference = referenceByTimestamp.find(recovered.pts);
                QVERIFY2(reference != referenceByTimestamp.end(),
                         "a fallback packet came back with a timestamp no reference frame carries");
                QVERIFY2(recovered.data == reference->second,
                         "the frame recovered on the host path after the miss differs from the "
                         "host-path reference for that frame");
                ++recoveredPackets;
            }
            ++compared;
            continue;
        }
        QVERIFY(packer.packToPackedTexture(source.Get(), baseWidth, baseHeight, baseWidth, baseHeight,
                                           AlphaAssociation::Straight));
        // One bounded miss, in the middle of the run: the call produces nothing, the
        // ownership rule blocks the next hand-off, and the frame after it must go to
        // the host path - whose pack has to stay off the surface the transform may
        // still be holding.
        ID3D11Texture2D *const handedOver = packer.outputTexture();
        QVERIFY2(bytePackSurface == nullptr || handedOver != bytePackSurface,
                 "a hand-off selected the byte-pack surface after the fallback packed into it");
        handedOverFromPreviousFrame = handedOver;
        if (i == frames / 2) {
            versus::video::VideoEncoder::testOnlySimulateHandoffMiss(true);
            missFrame = i;
            ++handoffAttempts;
            versus::video::EncodedPacket missedPacket;
            QVERIFY2(!surfaceEncoder.encodePackedTextureWithSourceTimestamp(
                         handedOver, wireWidth, wireHeight, ts, missedPacket, ts),
                     "the simulated bounded miss was reported as an encoded frame");
            QVERIFY2(surfaceEncoder.packedTextureHandoffUnconfirmed(),
                     "a bounded miss left the hand-off confirmed");
            QVERIFY2(!surfaceEncoder.acceptsPackedNv12Texture(wireWidth, wireHeight),
                     "the encoder offered another hand-off while one was unconfirmed");
            continue;
        }
        versus::video::EncodedPacket packet;
        ++handoffAttempts;
        QVERIFY2(surfaceEncoder.encodePackedTextureWithSourceTimestamp(
                     handedOver, wireWidth, wireHeight, ts, packet, ts),
                 "a hand-off frame did not encode");
        // Whatever this call returned - this frame's packet, or the missed frame's
        // arriving late - it must match the reference for the frame it actually
        // belongs to. A surface reused under an outstanding submission shows up here
        // as a picture that codes to different bytes.
        if (missFrame >= 0 && recoveredPackets < 4) {
            const auto reference = referenceByTimestamp.find(packet.pts);
            QVERIFY2(reference != referenceByTimestamp.end(),
                     "a packet came back with a timestamp no reference frame carries");
            QVERIFY2(packet.data == reference->second,
                     "a packet produced around the bounded miss differs from the host-path "
                     "reference for that frame: the surface was read while another submission "
                     "still referenced it");
            ++recoveredPackets;
        }

        // AFTER the encode: the surface still holds the frame the transform was handed.
        std::vector<uint8_t> kernel;
        QVERIFY(versus::video::fuseToPackedNv12(fixture.data(), fixture.size(), baseWidth,
                                                baseHeight, static_cast<std::size_t>(baseWidth) * 4u,
                                                AlphaAssociation::Straight, kernel));
        const std::vector<uint8_t> surface = packer.mapResourceForVerification();
        QVERIFY2(!surface.empty(), "the handed-over surface could not be mapped");
        QVERIFY2(surface == kernel,
                 "the surface the transform read is not the CPU kernel's output for that frame");

        QVERIFY2(i < static_cast<int>(hostPackets.size()), "missing reference packet");
        QVERIFY2(packet.data == hostPackets[static_cast<std::size_t>(i)],
                 "the surface transport produced different H.264 than the host-byte transport "
                 "for the same frame: the transform did not read the same picture");
        ++compared;
    }
    QCOMPARE(compared, frames - 1);
    QVERIFY2(missFrame >= 0, "the bounded miss was never injected");
    QVERIFY2(recoveredPackets > 0, "no packet was compared against its reference after the miss");
    QVERIFY(!surfaceEncoder.packedTextureHandoffUnconfirmed());
    QCOMPARE(surfaceEncoder.packedTextureHandoffRefusals(), 0ull);
    QCOMPARE(surfaceEncoder.packedTextureHandoffs(),
             static_cast<unsigned long long>(handoffAttempts));
}

QTEST_MAIN(TestNv12Passthrough)
#include "test_nv12_passthrough.moc"


#pragma once

// The fused side-by-side alpha packing arithmetic, CPU side.
//
// One definition of "BGRA frame in, packed NV12 frame out", used by the CPU
// fallback for a host where D3D11 initialisation fails and, in Task 4, as the
// oracle the D3D11 compute shader is held to. That is why the bytes matter more
// than the speed here: the shader is the thing that unblocks 1080p60, and a
// shader proved against a CPU twin that disagrees with the shipped conversion
// would prove nothing.
//
// The contract is byte-for-byte parity with the two-pass path the application
// ships today:
//
//     packStraightAlphaSideBySideBgra(bgra, W, H, stride, association, packed);
//     testOnlyConvertBGRAtoNV12ForOracle(packed, 2W, H, 2W * 4, nv12, 2W, H);
//
// The first call is the publisher's wire-format packing; the second is
// VideoEncoder::Impl::convertBGRAtoNV12, the encoder's own BGRA-to-NV12
// conversion, reached through a test-only hook so the comparison is against the
// shipped arithmetic rather than a second copy of this file's.
//
// What fusion removes is the 2W x H packed BGRA buffer, 16.6 MB per 1080p
// frame, which the two-pass path writes to memory and reads straight back.
//
// Geometry: the invariant a caller owes, and how a violation is handled.
//
// convertBGRAtoNV12 begins with blitBgraAspectFit (native-qt/src/video/
// video_encoder.cpp:1097), which SCALES its source into its destination and
// pads what is left over. That is what previously hid a divergence between the
// frame and the encoder's configured geometry: commit 5334ff1's predecessors fed
// it a source of one size and a destination of another and got a resampled
// picture rather than an error. This kernel cannot do that. It has no scale and
// no pad, and its output geometry is derived from its input width and height
// rather than passed in.
//
// **The invariant, stated as an obligation rather than a claim: a caller must
// pass a frame whose BASE dimensions equal the encoder's configured packed
// geometry divided by the packing factor - i.e. the frame this kernel produces
// must be exactly the frame that geometry describes.** The parity tests compare
// against the shipped conversion at THAT geometry only. They are an identity-
// geometry gate: they establish nothing about a resample, because there is no
// resample here to establish anything about.
//
// The obligation is not left to a comment. `nv12PassthroughGeometryMatches()`
// below is the check, `VideoEncoder::Impl::prepareInputBuffer` calls it on the
// NV12 passthrough branch, and a mismatch is a logged refusal rather than a
// buffer of the wrong size. The kernel's own refusal for a frame it cannot read
// is unchanged and separate.
//
// The mapping it does perform: base column c becomes packed column c (the
// colour half) and packed column c + W (the mask half).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "versus/video/sbs_alpha_pack.h"
#include "versus/video/window_capture.h"

namespace versus::video {

// The byte size of the packed NV12 frame for a BASE geometry of width x height:
// the packed frame is 2W x H, and NV12 is 1.5 bytes per pixel.
//
// Returns 0 for a geometry that cannot produce a frame, so a caller can refuse
// one the same way fuseToPackedNv12() does rather than sizing a buffer from a
// number that cannot exist.
inline std::size_t packedNv12Bytes(int width, int height) {
    if (width <= 0 || height <= 0) {
        return 0;
    }
    const std::size_t packedWidth = static_cast<std::size_t>(width) * 2u;
    const std::size_t rows = static_cast<std::size_t>(height);
    return packedWidth * rows * 3u / 2u;
}

// The byte size of an NV12 frame of exactly width x height, i.e. W x H x 1.5.
//
// This is the size the INGEST path owes, and it is not `packedNv12Bytes`: by the
// time a frame is handed to an encoder its width is already the packed one, so
// asking packedNv12Bytes() about it would double the width a second time. The
// two functions are the two geometries this file's callers must keep apart.
inline std::size_t nv12FrameBytes(int width, int height) {
    if (width <= 0 || height <= 0) {
        return 0;
    }
    return static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3u / 2u;
}

// Whether `input` can be passed through to an encoder negotiating a packed
// NV12 subtype, rather than converted.
//
// This is the decision `VideoEncoder::Impl::prepareInputBuffer`'s NV12 branch
// makes, extracted so it is decidable without a Media Foundation transform or an
// FFmpeg child process. The branch is the ONLY place a fused packed frame can
// reach an encoder, so a defect here is a defect in the whole feature.
//
// The buffer must be at least the frame's own NV12 size - `nv12FrameBytes` of
// the frame's declared width and height, which is NOT `packedNv12Bytes` of them,
// since `input.width` is already the packed width - because the passthrough
// copies exactly that many leading bytes. An oversized buffer is accepted: a
// capture backend that pads its rows is legitimate and rejecting it would refuse
// working frames, while the copy is still bounded by the frame's size.
//
// `stride` must EQUAL `width`, not merely reach it. Both consumers handle the
// buffer as a contiguous NV12 image - the FFmpeg branch copies `dstW * dstH *
// 1.5` bytes straight out of it and the MF branch forwards the whole vector - so
// a source with real row padding would ship a silently sheared picture that
// passed every other check here. NV12's contiguous layout has no separate row
// pitch for these consumers to honour, and the one producer of a fused packed
// frame (`packAlphaFrameForHq`) sets `stride == width`. Accepting `stride >
// width` looks generous and reads like the BGRA idiom (`stride >= width * 4`),
// where the tolerance IS real because the conversion below walks rows by the
// stride; there is no such walk on the passthrough.
//
// A REFUSAL HERE IS NOT A FALLBACK. There is no second conversion behind this
// predicate on the fused path: a frame it refuses is dropped by the caller, so
// the conditions below are the difference between an encoded frame and none.
inline bool isNv12PassthroughInput(const CapturedFrame &input, bool packingIsNv12) {
    if (!packingIsNv12 || input.format != CapturedFrame::Format::NV12) {
        return false;
    }
    if (input.width <= 0 || input.height <= 0 || input.data.empty()) {
        return false;
    }
    if (input.stride != input.width) {
        return false;
    }
    return input.data.size() >= nv12FrameBytes(input.width, input.height);
}

// Whether the frame's own geometry IS the encoder's configured geometry, which
// is the invariant the fused kernel owes and cannot resample across.
//
// `frame.width`/`frame.height` are the frame's own dimensions, i.e. already 2W x
// H when packing is on. `encoderWidth`/`encoderHeight` are the geometry the
// encoder was CONFIGURED with - `EncoderConfig::width/height` as
// primaryVideoEncoderConfig() left them, so the doubled width on the packed
// path. A zero pair means no geometry is configured (priming, or a transform
// that has not been given a type yet) and is not a disagreement; any real
// geometry must match on both axes.
//
// This is the condition behind the `ingestSizeMismatches=` counter, expressed
// where it can be tested. It is deliberately NOT part of
// `isNv12PassthroughInput`: the two answer different questions, and a caller that
// can see the configured geometry must ask this one as well.
inline bool nv12PassthroughGeometryMatches(const CapturedFrame &frame,
                                           int encoderWidth,
                                           int encoderHeight) {
    if (encoderWidth <= 0 || encoderHeight <= 0) {
        return true;
    }
    return frame.width == encoderWidth && frame.height == encoderHeight;
}

// Declare the packed frame's OWN geometry - the geometry the pack produced, not
// the geometry it consumed - and answer whether the buffer owes exactly that many
// bytes. Both in one function, because the live failure of 2026-10-10 was the two
// disagreeing: `packAlphaFrameForHq` packed at the encoder's base geometry while
// declaring `sourceFrame.width * 2 x sourceFrame.height`, which differ whenever
// the pack SCALES (a 1920x1080 capture into a 1280x720 base described a buffer
// 2.25x larger than it carried).
//
// `isNv12PassthroughInput` sizes the buffer from the frame's own fields, so the
// mis-declared frames were refused on BOTH ingest paths - Media Foundation logged
// `Unsupported input conversion path frameFormat=1 subtype=NV12` 2 919 times and
// FFmpeg fell past the passthrough to its BGRA-only guard and logged
// `Unsupported input pixel format 1` 7 919 times, against zero of either whenever
// the capture and base geometries were equal. The refusal surfaced at the encoder,
// a long way from the arithmetic that caused it.
//
// `packedBaseWidth`/`packedBaseHeight` are the BASE geometry the pass packed - the
// same pair `packedNv12Bytes` describes, one half of the wire geometry. A false
// answer leaves the corrected geometry written so the caller's message can name
// it, and the caller must drop the frame: a wrong pair here is a loud producer
// refusal rather than a frame that lies about its own size.
inline bool declarePackedFrameGeometry(CapturedFrame &frame,
                                       int packedBaseWidth,
                                       int packedBaseHeight) {
    frame.width = packedBaseWidth * 2;
    frame.height = packedBaseHeight;
    // An NV12 frame's row pitch is its width: the luma rows are `width` bytes and
    // the chroma plane follows them, so there is no 4-byte pixel to multiply.
    frame.stride = frame.width;
    return frame.data.size() == nv12FrameBytes(frame.width, frame.height);
}

namespace nv12_kernel_detail {

// Default alpha ceiling for the optional packed-mask shoulder clamp.
// Single-equation `Blend SrcAlpha OneMinusSrcAlpha` in Unity/Warudo particle
// shaders computes A_out = a^2 + (1 - a) * 1.0 over opaque geometry, which has
// a mathematical minimum of 0.75 (191/255) at a = 0.5. Remapping [0, 188] ->
// [0, 255] restores full opacity across the [191, 255] range one particle layer
// erodes (with 3 codes of 8-bit rounding margin) while keeping A == 0 strictly
// zero and scaling lower semi-transparent values monotonically with no hard jump.
//
// Limits, stated with the feature: this restores ONE layer. Two 50 % layers
// compose to A ~= 159 and repeated layers converge near 128, so a stack stays
// dim. And every legitimate alpha >= 188 is forced opaque, so genuinely
// translucent content (glasses, fabric) brightens. That is why it is opt-in and
// off by default.
inline constexpr int kDefaultMaskOpaqueCeiling = 188;

inline int remapMaskAlpha(int alpha, int opaqueCeiling) {
    if (opaqueCeiling <= 0 || opaqueCeiling >= 255 || alpha <= 0) {
        return alpha;
    }
    if (alpha >= opaqueCeiling) {
        return 255;
    }
    // Exact half-up for any ceiling, even or odd: floor((510*a + c) / (2*c)).
    // The GPU shader uses the same expression; the byte-parity gate is what
    // keeps the two from drifting.
    return (alpha * 510 + opaqueCeiling) / (2 * opaqueCeiling);
}

// The packed BGRA colour quad the packer would have written for one source
// pixel. The mask half is not this function's business: all three of its
// channels ARE the source alpha (optionally remapped by `fuseToPackedNv12`'s
// mask ceiling), so `fuseToPackedNv12` writes it directly.
//
// The A == 0 rule is packStraightAlphaSideBySideBgra()'s, via
// detail::straightAlphaColourOf(): a fully transparent pixel is forced to black
// rather than left alone, because measured captures carry non-zero colour under
// a zero alpha and that colour is unobservable once alpha is zero.
//
// The division is unpremultiplyBgraInPlace()'s: truncating, and skipped at
// A == 0 because the divisor would be max(A, 1) == 1.
inline void packedPixel(const uint8_t *pixel,
                        AlphaAssociation association,
                        uint8_t *outBgra) {
    outBgra[3] = 255;
    if (pixel[3] == 0) {
        outBgra[0] = 0;
        outBgra[1] = 0;
        outBgra[2] = 0;
        return;
    }
    if (association == AlphaAssociation::Straight) {
        outBgra[0] = pixel[0];
        outBgra[1] = pixel[1];
        outBgra[2] = pixel[2];
        return;
    }
    for (int channel = 0; channel < 3; ++channel) {
        const unsigned int scaled = static_cast<unsigned int>(pixel[channel]) * 255u;
        const unsigned int divided = scaled / pixel[3];
        outBgra[channel] = static_cast<uint8_t>(divided > 255u ? 255u : divided);
    }
}

// The encoder's own luma for one packed pixel: BT.601 limited range, reproduced
// from video_encoder.cpp:4725 including its coefficient order.
//
// The returned value is always in [16, 235] for 8-bit input, because the
// weighted sum of a byte triple cannot exceed 255 * 220 and so the +128 shift
// cannot carry it out of range. The encoder's std::clamp is therefore
// redundant here, and the parity tests are what prove the omission is exact
// rather than merely close.
inline uint8_t lumaOf(const uint8_t *pixel) {
    return static_cast<uint8_t>(
        ((66 * pixel[2] + 129 * pixel[1] + 25 * pixel[0] + 128) >> 8) + 16);
}

}  // namespace nv12_kernel_detail

// Fuses the side-by-side pack and the BGRA-to-NV12 conversion into one pass
// that never materialises the 2W x H packed BGRA frame.
//
// `bgra` is a BASE-geometry BGRA frame of `width` x `height`; the output is the
// packed frame of `2 * width` x `height`, NV12, byte for byte what the shipped
// two-pass path produces for the same input and association: left half straight
// colour, right half `R = G = B = alpha`, `A = 255` on both halves, then the
// encoder's BT.601 limited-range luma and its 2x2 chroma box filter with `+ 2`
// rounding.
//
// `association` is the sender's convention, decided once by
// detectAlphaAssociation() and cached for the stream. Straight colour is copied;
// premultiplied colour is divided by its alpha, truncating, and `A == 0` is left
// undivided and forced to black. The undecided case resolves to premultiplied,
// matching the shipped detector's one-sided rule (sbs_alpha_pack.h:294-296).
//
// Returns false and leaves `nv12Out` untouched for input that cannot be read:
// a null buffer, a non-positive geometry, a stride too small for a row, or a
// buffer too short for the rows.
//
// This is the CPU fallback. Correctness dominates speed here, because Task 4
// holds the GPU shader to these bytes.
inline bool fuseToPackedNv12(const uint8_t *bgra,
                             std::size_t srcSize,
                             int width,
                             int height,
                             std::size_t srcStride,
                             AlphaAssociation association,
                             std::vector<uint8_t> &nv12Out,
                             int maskOpaqueCeiling = 255) {
    if (!detail::isReadableBgraBuffer(bgra, srcSize, width, height, srcStride)) {
        return false;
    }
    // A packed width that overflows the int arithmetic below cannot describe a
    // frame this kernel can produce, so it is refused rather than wrapped. The
    // widest geometry the app can ask for is bounded far below this by the
    // encoder's own width ceiling.
    if (width > (1 << 23) || height > (1 << 23)) {
        return false;
    }

    const int dstW = width * 2;
    const int dstH = height;
    const std::size_t dstWidthSize = static_cast<std::size_t>(dstW);
    const std::size_t dstRows = static_cast<std::size_t>(dstH);

    // The whole output is filled with 128 first. That is the encoder's own
    // behaviour for a geometry it cannot cover: its chroma loop is
    // `y + 1 < dstH`, so an odd final row's chroma is never written and stays at
    // the fill. Pre-filling covers that case and every unwritten byte with one
    // rule instead of a special case.
    //
    // Do NOT "optimise" this into a per-block constant 128 for the mask half.
    // For an all-mask block the chroma arithmetic does collapse to 128
    // (-38*r - 74*g + 112*b) with r = g = b = alpha sums to 0, and
    // (112*r - 94*g - 18*b) likewise, so the shortcut looks safe and would pass
    // an even-width fixture. It breaks bit-exactness at an ODD base width,
    // because exactly one 2x2 block per row pair straddles the colour/mask
    // boundary and carries one colour pixel and one mask pixel: its true chroma
    // is not 128, and a constant would flatten it. The whole-output fill has no
    // such boundary and is what the shipped encoder leaves there anyway.
    nv12Out.assign(packedNv12Bytes(width, height), 128);
    uint8_t *const yPlane = nv12Out.data();
    uint8_t *const uvPlane = yPlane + dstWidthSize * dstRows;

    // One packed row, at a time, into a buffer the size of the intermediate the
    // two-pass path writes and reads in full. Two of them are needed for the 2x2
    // chroma filter, and both stay in cache.
    std::vector<uint8_t> packedRow0(dstWidthSize * 4u);
    std::vector<uint8_t> packedRow1(dstWidthSize * 4u);

    // Produces packed row `destRow` into `outRow` and its luma into `yRow`.
    //
    // Base column c lands in packed column c as the colour and in packed column
    // c + W as R = G = B = alpha, matching packStraightAlphaSideBySideBgra()
    // byte for byte. Addressing the mask half by its own packed column instead
    // of by c ran off the end of the row, which is the defect the parity test
    // caught first.
    const auto fillPackedRow = [&](uint8_t *const outRow, uint8_t *const yRow, int destRow) {
        const uint8_t *const srcRow = bgra + static_cast<std::size_t>(destRow) * srcStride;
        for (int x = 0; x < width; ++x) {
            const uint8_t *const source = srcRow + static_cast<std::size_t>(x) * 4u;
            uint8_t *const colour = outRow + static_cast<std::size_t>(x) * 4u;
            uint8_t *const mask = outRow + static_cast<std::size_t>(x + width) * 4u;

            nv12_kernel_detail::packedPixel(source, association, colour);
            yRow[x] = nv12_kernel_detail::lumaOf(colour);

            // The mask is neutral in chroma on purpose, which is what lets it
            // survive 4:2:0 subsampling, and its luma is a function of the alpha
            // alone because all three channels carry that alpha.
            const uint8_t alpha = static_cast<uint8_t>(
                nv12_kernel_detail::remapMaskAlpha(static_cast<int>(source[3]), maskOpaqueCeiling));
            mask[0] = alpha;
            mask[1] = alpha;
            mask[2] = alpha;
            mask[3] = 255;
            yRow[x + width] = nv12_kernel_detail::lumaOf(mask);
        }
    };

    // One chroma row per complete 2x2 block of packed rows, exactly as the
    // encoder computes it: the luma loop covers every row, the chroma loop
    // covers the row pairs, and an odd final row keeps its 128.
    for (int y = 0; y + 1 < dstH; y += 2) {
        uint8_t *const yRow0 = yPlane + static_cast<std::size_t>(y) * dstWidthSize;
        uint8_t *const yRow1 = yPlane + static_cast<std::size_t>(y + 1) * dstWidthSize;
        uint8_t *const uvRow = uvPlane + static_cast<std::size_t>(y / 2) * dstWidthSize;

        fillPackedRow(packedRow0.data(), yRow0, y);
        fillPackedRow(packedRow1.data(), yRow1, y + 1);

        for (int x = 0; x + 1 < dstW; x += 2) {
            const std::size_t left = static_cast<std::size_t>(x) * 4u;
            const std::size_t right = static_cast<std::size_t>(x + 1) * 4u;
            const uint8_t *const p00 = packedRow0.data() + left;
            const uint8_t *const p01 = packedRow0.data() + right;
            const uint8_t *const p10 = packedRow1.data() + left;
            const uint8_t *const p11 = packedRow1.data() + right;

            const int b = (static_cast<int>(p00[0]) + static_cast<int>(p01[0]) +
                           static_cast<int>(p10[0]) + static_cast<int>(p11[0]) + 2) / 4;
            const int g = (static_cast<int>(p00[1]) + static_cast<int>(p01[1]) +
                           static_cast<int>(p10[1]) + static_cast<int>(p11[1]) + 2) / 4;
            const int r = (static_cast<int>(p00[2]) + static_cast<int>(p01[2]) +
                           static_cast<int>(p10[2]) + static_cast<int>(p11[2]) + 2) / 4;
            const int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
            const int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
            uvRow[x] = static_cast<uint8_t>(std::clamp(u, 0, 255));
            uvRow[x + 1] = static_cast<uint8_t>(std::clamp(v, 0, 255));
        }
    }

    if ((dstH & 1) != 0) {
        // The final row's luma is written by the row builder; its chroma is not,
        // because the encoder's chroma loop is the same `y + 1 < dstH` and the
        // 128 fill is what it leaves there.
        const int lastRow = dstH - 1;
        fillPackedRow(packedRow0.data(),
                      yPlane + static_cast<std::size_t>(lastRow) * dstWidthSize, lastRow);
    }

    return true;
}

}  // namespace versus::video

#pragma once

// Fused side-by-side alpha packing arithmetic, CPU side.
//
// Byte-exact CPU oracle for the D3D11 compute shader and the fallback when
// D3D11 initialisation fails. Parity target: the shipped two-pass path,
// packStraightAlphaSideBySideBgra() then the encoder's convertBGRAtoNV12().
// Fusion only removes the 2W x H packed BGRA intermediate (16.6 MB per 1080p
// frame).
//
// Geometry invariant: the caller must pass a frame whose base dimensions equal
// the encoder's configured packed geometry divided by the packing factor. This
// kernel never scales or pads; a mismatch is a logged refusal, checked by
// nv12PassthroughGeometryMatches() on the passthrough branch.
//
// Mapping: base column c becomes packed column c (colour) and c + W (mask).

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

// Whether `input` can be passed through to an encoder negotiating packed NV12.
//
// `input.width` is already the packed width, so size the buffer with
// nv12FrameBytes(), not packedNv12Bytes(). Oversized buffers are accepted; the
// copy is bounded by the frame size. `stride` must EQUAL `width`: both consumers
// treat the buffer as contiguous NV12, and real row padding would ship a sheared
// picture. A refusal is not a fallback: the fused path drops the frame.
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

// Write the packed frame's OWN geometry and verify the buffer owes exactly that
// many bytes. packedBaseWidth/Height are the base geometry the pass packed. A
// false result leaves the corrected geometry written for the caller's message;
// the caller must drop the frame.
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

// Default alpha ceiling for the optional mask shoulder clamp. Single-layer
// SrcAlpha blending bottoms out at 0.75 (191/255); remapping [0, 188] -> [0, 255]
// restores opaque coverage for one eroded layer while keeping A == 0 strictly
// zero. Restores one layer only, and forces legitimate alpha >= 188 opaque, so
// the feature is opt-in and off by default.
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

// Fuse the Side-by-Side pack and BGRA -> NV12 conversion without materialising
// the packed BGRA frame. `bgra` is BASE geometry width x height; output is
// 2W x H NV12, byte-identical to the two-pass path (BT.601 limited range, 2x2
// chroma box, +2 rounding). Straight colour is copied; premultiplied is divided
// by alpha, truncating, with A == 0 forced black; undecided resolves to
// premultiplied. Returns false and leaves `nv12Out` untouched for unreadable input.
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

    // Fill with 128 first: the encoder's chroma loop is `y + 1 < dstH`, so an
    // odd final row keeps the fill. Do not constant-fold the mask half: at an odd
    // base width one 2x2 block per row pair straddles colour/mask and is not 128.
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

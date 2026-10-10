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
// Geometry, and why there is no aspect-fit map here.
//
// convertBGRAtoNV12 begins with blitBgraAspectFit (native-qt/src/video/
// video_encoder.cpp:1097), which scales its source into its destination and pads
// what is left over. On this path that step is always the identity: the source
// it is handed IS the packed frame, and the destination is the encoder's
// config, which primaryVideoEncoderConfig() doubles to exactly the packed
// geometry. Source and destination are both 2W x H, so the function takes its
// fast path (video_encoder.cpp:1120, a row copy) and neither scales nor pads.
//
// The kernel therefore generates the packed frame the conversion would have
// read: base column c becomes packed column c (the colour half) and packed
// column c + W (the mask half). A caller cannot ask for a different mapping,
// because the output geometry is derived from the input width and height rather
// than passed in - which is also why there is no general resampling branch to
// carry. The parity tests are what keep that claim honest.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "versus/video/sbs_alpha_pack.h"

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

namespace nv12_kernel_detail {

// The packed BGRA quad the packer would have written for one source pixel:
// colour half when `maskHalf` is false, and R = G = B = alpha, A = 255 when it
// is true.
//
// The A == 0 rule is packStraightAlphaSideBySideBgra()'s, via
// detail::straightAlphaColourOf(): a fully transparent pixel is forced to black
// rather than left alone, because measured captures carry non-zero colour under
// a zero alpha and that colour is unobservable once alpha is zero.
//
// The division is unpremultiplyBgraInPlace()'s: truncating, and skipped at
// A == 0 because the divisor would be max(A, 1) == 1.
inline void packedPixel(const uint8_t *pixel,
                        bool maskHalf,
                        AlphaAssociation association,
                        uint8_t *outBgra) {
    if (maskHalf) {
        outBgra[0] = pixel[3];
        outBgra[1] = pixel[3];
        outBgra[2] = pixel[3];
        outBgra[3] = 255;
        return;
    }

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
                             std::vector<uint8_t> &nv12Out) {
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

            nv12_kernel_detail::packedPixel(source, false, association, colour);
            yRow[x] = nv12_kernel_detail::lumaOf(colour);

            // The mask is neutral in chroma on purpose, which is what lets it
            // survive 4:2:0 subsampling, and its luma is a function of the alpha
            // alone because all three channels carry that alpha.
            const uint8_t alpha = source[3];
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

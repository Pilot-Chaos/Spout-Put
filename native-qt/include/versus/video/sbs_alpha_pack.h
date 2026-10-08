#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace versus::video {

// How a published frame carries its transparency.
enum class AlphaPacking {
    // Colour only: the frame keeps its base width and needs an alpha-capable
    // codec to carry transparency.
    None,
    // Side-by-side: transparency is packed as ordinary pixels into a doubled
    // width, so any codec that decodes colour correctly preserves it.
    SideBySideHorizontal,
};

// The encoded width of a frame whose base (colour) width is `baseWidth`.
//
// A non-positive `baseWidth` is returned unchanged: there is no frame to
// widen, and doubling an invalid width would only move the error somewhere
// less obvious for the caller to catch.
//
// The result of SideBySideHorizontal is always even, for odd base widths too,
// which is what a 4:2:0 chroma layout such as NV12 requires.
inline int packedWidth(int baseWidth, AlphaPacking packing) {
    if (baseWidth <= 0) {
        return baseWidth;
    }
    return packing == AlphaPacking::SideBySideHorizontal ? baseWidth * 2 : baseWidth;
}

namespace detail {

// Reports whether `src` can be read as `width` x `height` BGRA pixels with the
// claimed `srcStride`.
//
// The packer and the straight-alpha detector sit at opposite ends of the same
// packed/unpacked pipeline and must agree on what counts as a readable frame:
// if they drifted, a sender could be classified against a different contract
// than the packer accepts. The contract therefore lives here once and both
// callers ask this function.
inline bool isReadableBgraBuffer(const uint8_t *src,
                                 std::size_t srcSize,
                                 int width,
                                 int height,
                                 std::size_t srcStride) {
    if (src == nullptr || width <= 0 || height <= 0) {
        return false;
    }
    const std::size_t pixelBytes = static_cast<std::size_t>(width) * 4u;
    if (srcStride < pixelBytes) {
        return false;
    }
    const std::size_t rows = static_cast<std::size_t>(height);
    // Reject a buffer that cannot hold stride * height without risking
    // overflow on the multiply.
    if (rows > srcSize / srcStride) {
        return false;
    }
    return true;
}

}  // namespace detail

// Packs a premultiplied BGRA frame into the side-by-side alpha layout that
// receiver/sbs-alpha-unpack.shader expects:
//
//     encoded frame = 2W x H
//     +---------------------------+---------------------------+
//     | LEFT half:  colour        | RIGHT half: alpha mask    |
//     | copied unchanged          | R = G = B = source alpha  |
//     | (still PREMULTIPLIED)     | A = 255                   |
//     +---------------------------+---------------------------+
//
// The colour half is deliberately left premultiplied: Spout senders emit
// premultiplied BGRA, un-premultiplying here would destroy edge colour at low
// alpha, and the receiver shader performs the un-premultiply instead.
//
// The encoded frame is opaque, so A is 255 on both halves. No alpha-capable
// codec is required, which is the whole point of packing: transparency then
// survives H.264, HEVC, AV1, or VP9 equally.
//
// Returns false without modifying `out` when the input is unusable.
inline bool packSideBySideAlphaBgra(const uint8_t *src,
                                    std::size_t srcSize,
                                    int width,
                                    int height,
                                    std::size_t srcStride,
                                    std::vector<uint8_t> &out) {
    if (!detail::isReadableBgraBuffer(src, srcSize, width, height, srcStride)) {
        return false;
    }

    const std::size_t pixelBytes = static_cast<std::size_t>(width) * 4u;
    const std::size_t rows = static_cast<std::size_t>(height);
    const std::size_t columns = static_cast<std::size_t>(width);
    const std::size_t packedStride = pixelBytes * 2u;
    out.resize(packedStride * rows);

    for (std::size_t y = 0; y < rows; ++y) {
        const uint8_t *srcRow = src + y * srcStride;
        uint8_t *dstRow = out.data() + y * packedStride;
        for (std::size_t x = 0; x < columns; ++x) {
            const uint8_t *pixel = srcRow + x * 4u;

            // Left half: the premultiplied colour, byte for byte.
            uint8_t *colour = dstRow + x * 4u;
            colour[0] = pixel[0];
            colour[1] = pixel[1];
            colour[2] = pixel[2];
            colour[3] = 255;

            // Right half: the alpha mask, neutral in chroma so it survives
            // 4:2:0 subsampling.
            uint8_t *mask = dstRow + (x + columns) * 4u;
            const uint8_t alpha = pixel[3];
            mask[0] = alpha;
            mask[1] = alpha;
            mask[2] = alpha;
            mask[3] = 255;
        }
    }
    return true;
}

// Reports whether a BGRA frame can only be straight (unassociated) alpha.
//
// Premultiplication is a property of the individual Spout sender, not a Spout
// convention: a live Warudo sender was measured as straight alpha, so the
// publisher decides per sender and normalizes to the straight-alpha wire
// format.
//
// This test is ONE-SIDED. Premultiplied alpha cannot put a colour channel above
// its own alpha, so a single pixel with max(R,G,B) > A proves straight alpha and
// this returns true. The converse does not hold: returning false means only
// that no violation was found. Dark straight content satisfies
// max(R,G,B) <= A too - including the fully transparent black background the
// measured Warudo sender emitted - so false is NOT evidence of premultiplication
// and the caller must not treat it as such.
//
// Every pixel is examined; sampling would risk missing the one violating pixel
// that carries the whole decision.
//
// Returns false for a frame that cannot be read (null buffer, non-positive
// dimensions, stride too small for a row, buffer too small for the rows), since
// such a frame proves nothing either way.
inline bool isStraightAlphaBgra(const uint8_t *src,
                                std::size_t srcSize,
                                int width,
                                int height,
                                std::size_t srcStride) {
    if (!detail::isReadableBgraBuffer(src, srcSize, width, height, srcStride)) {
        return false;
    }

    const std::size_t columns = static_cast<std::size_t>(width);
    const std::size_t rows = static_cast<std::size_t>(height);
    for (std::size_t y = 0; y < rows; ++y) {
        const uint8_t *row = src + y * srcStride;
        for (std::size_t x = 0; x < columns; ++x) {
            const uint8_t *pixel = row + x * 4u;
            const int alpha = static_cast<int>(pixel[3]);
            const int brightest =
                std::max({static_cast<int>(pixel[0]),
                          static_cast<int>(pixel[1]),
                          static_cast<int>(pixel[2])});
            if (brightest > alpha) {
                return true;
            }
        }
    }
    return false;
}

// Converts a premultiplied BGRA buffer to straight (unassociated) alpha, in
// place, for the straight-alpha wire format.
//
// Each colour channel is divided by the pixel's alpha and clamped to 255. The
// division TRUNCATES, because it is integer arithmetic: 50 * 255 / 200 = 63,
// not 64. Clamping matters because a channel that is already above its alpha
// would otherwise divide past 255.
//
// A pixel with A == 0 is left byte for byte unchanged. Its divisor would be
// max(A, 1) == 1, so no division happens and no colour is invented; the common
// fully transparent pixel is already black and so stays black.
inline void unpremultiplyBgraInPlace(uint8_t *pixels, std::size_t pixelCount) {
    if (pixels == nullptr) {
        return;
    }
    for (std::size_t i = 0; i < pixelCount; ++i) {
        uint8_t *pixel = pixels + i * 4u;
        const unsigned int alpha = pixel[3];
        if (alpha == 0) {
            continue;
        }
        for (std::size_t channel = 0; channel < 3u; ++channel) {
            const unsigned int scaled = static_cast<unsigned int>(pixel[channel]) * 255u;
            const unsigned int divided = scaled / alpha;
            pixel[channel] = static_cast<uint8_t>(divided > 255u ? 255u : divided);
        }
    }
}

}  // namespace versus::video

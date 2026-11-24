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

// Which alpha association a sender's colour is in - the publisher-side decision
// behind the packed wire format, made by detectAlphaAssociation() and cached for
// the lifetime of one packed stream.
//
// The wire format is straight (unassociated) alpha whoever the sender is, so
// this is what the publisher normalises FROM, not a property it forwards.
enum class AlphaAssociation {
    // Already unassociated: the packed frame takes the colour bytes as they are.
    Straight,
    // Associated (premultiplied): the packed frame takes colour * 255 / alpha,
    // clamped.
    Premultiplied,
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

// Packs a BGRA frame into the side-by-side alpha layout that
// receiver/sbs-alpha-unpack.shader expects:
//
//     encoded frame = 2W x H
//     +---------------------------+---------------------------+
//     | LEFT half:  colour        | RIGHT half: alpha mask    |
//     | copied byte for byte      | R = G = B = source alpha  |
//     |                           | A = 255                   |
//     +---------------------------+---------------------------+
//
// The mask half carries the source alpha. The fused publisher path can
// optionally remap that alpha to a shoulder ceiling (see
// nv12_kernel.h remapMaskAlpha) to counter Unity/Warudo single-layer alpha
// erosion; this primitive itself never remaps, so A here is exactly the source
// alpha unless the caller remapped it first.
//
// This primitive is association-agnostic: it copies the colour bytes it is
// handed. The wire format requires those bytes to be STRAIGHT (unassociated)
// alpha, so normalising them is the publisher's job and belongs before this
// call - packStraightAlphaSideBySideBgra() below is the entry point that does
// both. The layout is kept free of a convention so it can be tested and reused
// on its own; it is not a statement about what the colour half contains.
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

            // Left half: the colour exactly as handed in, byte for byte. This
            // primitive is association-agnostic; the wire format's straight
            // alpha is normalised by packStraightAlphaSideBySideBgra().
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
// fully transparent pixel is already black and so stays black. The publisher
// path does not depend on that: packStraightAlphaSideBySideBgra() forces every
// A == 0 pixel to black, because measured captures do carry non-zero colour
// under a zero alpha.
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

namespace detail {

// The straight (unassociated) colour of one BGRA source pixel, written as three
// bytes in B, G, R order.
//
// A fully transparent pixel is forced to black instead of being left alone.
// Measured captures carry non-zero colour under A == 0 (3,066,462 such pixels
// in one capture and 60,227 in another), that colour is unobservable once alpha
// is zero, and black under zero alpha is the wire convention the receiver shader
// expects - so carrying it would only spend bitrate on pixels nobody can see.
//
// The division is unpremultiplyBgraInPlace()'s on purpose: the truncating,
// clamping arithmetic is tested there and must not be re-derived here.
inline void straightAlphaColourOf(const uint8_t *pixel,
                                  AlphaAssociation sourceAssociation,
                                  uint8_t *outBgr) {
    uint8_t associated[4] = {pixel[0], pixel[1], pixel[2], pixel[3]};
    if (associated[3] == 0) {
        outBgr[0] = 0;
        outBgr[1] = 0;
        outBgr[2] = 0;
        return;
    }
    if (sourceAssociation == AlphaAssociation::Premultiplied) {
        unpremultiplyBgraInPlace(associated, 1);
    }
    outBgr[0] = associated[0];
    outBgr[1] = associated[1];
    outBgr[2] = associated[2];
}

}  // namespace detail

// Reports, through `out`, which alpha association `src` is in - or, when it
// proves nothing, which one it must be TREATED as.
//
// A single pixel with max(R,G,B) > A proves straight (unassociated) alpha,
// because premultiplied colour cannot put a channel above its own alpha. The
// detector is one-sided beyond that: finding no violation is only CONSISTENT
// with premultiplied alpha, so premultiplied is this function's default - and
// the residual risk is real. A straight-alpha sender whose partial pixels never
// happen to exceed their alpha would be un-premultiplied, dividing and
// brightening its soft edges into halos. The default is still the safe one for
// the senders measured here: un-premultiplying with the clamped divisor
// max(A, 1) is a no-op wherever A == 255, which is what binary content (game
// overlays, chroma keys, cut-out art) is made of, and A == 0 pixels are forced
// to black either way.
//
// The caller must cache the verdict for the packed stream's lifetime rather than
// deciding per frame, so one ambiguous frame cannot flip the convention
// mid-recording.
//
// Returns false WITHOUT writing `out` for a frame that cannot be read. That
// distinction is the point of the return value: a caller that cached the
// default for an unreadable first frame would divide a straight sender's
// colours for the rest of the recording.
inline bool detectAlphaAssociation(const uint8_t *src,
                                   std::size_t srcSize,
                                   int width,
                                   int height,
                                   std::size_t srcStride,
                                   AlphaAssociation &out) {
    if (!detail::isReadableBgraBuffer(src, srcSize, width, height, srcStride)) {
        return false;
    }
    out = isStraightAlphaBgra(src, srcSize, width, height, srcStride)
        ? AlphaAssociation::Straight
        : AlphaAssociation::Premultiplied;
    return true;
}

// Packs a BGRA frame into the side-by-side alpha wire format with the colour
// half normalised to straight (unassociated) alpha:
//
//     encoded frame = 2W x H
//     +---------------------------+---------------------------+
//     | LEFT half:  colour        | RIGHT half: alpha mask    |
//     | straight alpha            | R = G = B = source alpha  |
//     | A == 0 pixels are black   | A = 255                   |
//     +---------------------------+---------------------------+
//
// `sourceAssociation` is the sender's convention, decided by
// detectAlphaAssociation() and cached for the stream. Straight colour is copied
// unchanged; premultiplied colour is divided by the alpha and clamped. Under
// both conventions a fully transparent pixel becomes black.
//
// This is the publisher's entry point, and the only place the association is
// applied. packSideBySideAlphaBgra() stays the association-agnostic primitive
// underneath it.
//
// Returns false without modifying `out` when the input is unusable, so a caller
// can drop the frame instead of handing an encoder a malformed buffer.
inline bool packStraightAlphaSideBySideBgra(const uint8_t *src,
                                            std::size_t srcSize,
                                            int width,
                                            int height,
                                            std::size_t srcStride,
                                            AlphaAssociation sourceAssociation,
                                            std::vector<uint8_t> &out) {
    if (!packSideBySideAlphaBgra(src, srcSize, width, height, srcStride, out)) {
        return false;
    }

    // The packing just wrote the source alpha into the mask half, so the colour
    // half can be normalised from the packed buffer alone: no second pass over
    // the source and no scratch buffer. Mask byte 0 is the alpha exactly as the
    // source carried it, and the packer writes R = G = B, so any of the three
    // would do.
    const std::size_t columns = static_cast<std::size_t>(width);
    const std::size_t rows = static_cast<std::size_t>(height);
    const std::size_t packedStride = columns * 8u;
    for (std::size_t y = 0; y < rows; ++y) {
        uint8_t *row = out.data() + y * packedStride;
        for (std::size_t x = 0; x < columns; ++x) {
            uint8_t *colour = row + x * 4u;
            const uint8_t *mask = row + (x + columns) * 4u;
            const uint8_t associated[4] = {colour[0], colour[1], colour[2], mask[0]};
            detail::straightAlphaColourOf(associated, sourceAssociation, colour);
        }
    }
    return true;
}

}  // namespace versus::video

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace versus::video {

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

}  // namespace versus::video

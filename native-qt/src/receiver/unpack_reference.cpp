#include "versus/receiver/unpack_reference.h"

#include <algorithm>
#include <cmath>

namespace versus::receiver {

namespace {

double clamp01(double value)
{
    return std::clamp(value, 0.0, 1.0);
}

// Round half away from zero into a byte, which is what the shader's UNORM store produces for the
// values this pass emits.
std::uint8_t toByte(double value)
{
    const double clamped = std::clamp(value, 0.0, 255.0);
    return static_cast<std::uint8_t>(std::floor(clamped + 0.5));
}

bool readGeometry(const PackedSbsFrame &frame)
{
    const std::size_t sampleBytes = frame.bitDepth == UnpackBitDepth::Ten ? 2u : 1u;
    const std::size_t minLumaStride = static_cast<std::size_t>(frame.packedWidth) * sampleBytes;
    const std::size_t minChromaStride =
        static_cast<std::size_t>((frame.packedWidth + 1) / 2) * 2u * sampleBytes;
    return frame.luma != nullptr && frame.chroma != nullptr &&
           sbsGeometryError(frame.layout, frame.packedWidth, frame.packedHeight, frame.displayWidth,
                            frame.displayHeight) == nullptr &&
           frame.lumaStride >= minLumaStride && frame.chromaStride >= minChromaStride;
}

// One luma sample at (column, row) as its raw code.
int lumaCodeAt(const PackedSbsFrame &frame, int column, int row)
{
    const std::uint8_t *rowStart = frame.luma + static_cast<std::size_t>(row) * frame.lumaStride;
    if (frame.bitDepth == UnpackBitDepth::Ten) {
        const auto *samples = reinterpret_cast<const std::uint16_t *>(rowStart);
        // P010 is left-aligned: the 10-bit code is the high 10 bits of the 16-bit word.
        return static_cast<int>(samples[column] >> 6);
    }
    return rowStart[column];
}

// One chroma sample pair at (column, row) as raw codes.
void chromaCodesAt(const PackedSbsFrame &frame, int column, int row, int &u, int &v)
{
    const std::uint8_t *rowStart = frame.chroma + static_cast<std::size_t>(row) * frame.chromaStride;
    if (frame.bitDepth == UnpackBitDepth::Ten) {
        const auto *samples = reinterpret_cast<const std::uint16_t *>(rowStart);
        u = static_cast<int>(samples[static_cast<std::size_t>(column) * 2u] >> 6);
        v = static_cast<int>(samples[static_cast<std::size_t>(column) * 2u + 1u] >> 6);
        return;
    }
    u = rowStart[static_cast<std::size_t>(column) * 2u];
    v = rowStart[static_cast<std::size_t>(column) * 2u + 1u];
}

}  // namespace

const char *sbsGeometryError(UnpackLayout layout, int packedWidth, int packedHeight,
                             int displayWidth, int displayHeight)
{
    if (packedWidth <= 0 || packedHeight <= 0 || displayWidth <= 0 || displayHeight <= 0) {
        return "packed geometry is not positive";
    }
    // Opaque video is the picture: the frame is W x H and there is no second half to find.
    if (layout == UnpackLayout::Opaque) {
        if (packedWidth != displayWidth) {
            return "packed width differs from the display width";
        }
    } else if (static_cast<std::int64_t>(packedWidth) !=
               2 * static_cast<std::int64_t>(displayWidth)) {
        // Compare in 64 bits: the wire allows any int, and 2 * displayWidth overflows an int at the
        // top of the range.
        return "packed width is not twice the display width";
    }
    if (packedHeight != displayHeight) {
        return "packed height differs from the display height";
    }
    return nullptr;
}

const char *sbsGeometryError(int packedWidth, int packedHeight, int displayWidth, int displayHeight)
{
    return sbsGeometryError(UnpackLayout::SideBySide, packedWidth, packedHeight, displayWidth,
                            displayHeight);
}

int unpackSplitColumn(double split, int packedWidth)
{
    if (packedWidth <= 0) {
        return 0;
    }
    // A one-column frame has no second half to split at. std::clamp(v, 1, 0) violates its own
    // precondition (lo <= hi), which is undefined behaviour even though MSVC happens to return 0;
    // one column is the only answer that keeps the colour and mask column arithmetic in range.
    // Such a frame is refused by sbsGeometryError anyway - 2W x H needs an even packed width.
    if (packedWidth <= 1) {
        return packedWidth;
    }
    const int column = static_cast<int>(std::lround(split * static_cast<double>(packedWidth)));
    return std::clamp(column, 1, packedWidth - 1);
}

double unpackLumaCode(int code, UnpackBitDepth bitDepth, bool limitedRange)
{
    if (bitDepth == UnpackBitDepth::Eight) {
        return static_cast<double>(code);
    }
    // 10-bit limited codes (64..940) onto the 8-bit ones (16..235) the taps are defined for; a frame
    // the encoder shifted from 8 bits inverts exactly. Full range is a plain 10 -> 8 rescale.
    return limitedRange ? (static_cast<double>(code) - 64.0) * (219.0 / 876.0) + 16.0
                        : static_cast<double>(code) * (255.0 / 1023.0);
}

double unpackChromaCode(int code, UnpackBitDepth bitDepth)
{
    if (bitDepth == UnpackBitDepth::Eight) {
        return static_cast<double>(code);
    }
    // The 10-bit neutral is 512 and one 8-bit step is four codes.
    return (static_cast<double>(code) - 512.0) * 0.25 + 128.0;
}

double unpackMaskAlpha(int code, UnpackBitDepth bitDepth, bool limitedRange)
{
    const double expanded = unpackLumaCode(code, bitDepth, limitedRange);
    return limitedRange ? clamp01((expanded - 16.0) / 219.0) : clamp01(expanded / 255.0);
}

bool unpackSbsReference(const PackedSbsFrame &frame, const UnpackParams &params,
                        std::vector<std::uint8_t> &bgraOut)
{
    if (!readGeometry(frame)) {
        return false;
    }

    const int splitColumn = unpackSplitColumn(params.split, frame.packedWidth);
    std::vector<std::uint8_t> out(static_cast<std::size_t>(frame.displayWidth) *
                                      static_cast<std::size_t>(frame.displayHeight) * 4u,
                                  0u);

    for (int y = 0; y < frame.displayHeight; ++y) {
        // Rows past the displayed height are decoder padding and are never read.
        for (int x = 0; x < frame.displayWidth; ++x) {
            // Opaque: every column is colour and the frame is fully present, so there is no mask
            // read and no coverage maths. SBS: colour at x, mask at x + splitColumn.
            const bool opaque = frame.layout == UnpackLayout::Opaque;
            const int colourColumn = opaque ? x : std::min(x, splitColumn - 1);

            int u = 0;
            int v = 0;
            chromaCodesAt(frame, colourColumn / 2, y / 2, u, v);
            const double uScaled = unpackChromaCode(u, frame.bitDepth) - 128.0;
            const double vScaled = unpackChromaCode(v, frame.bitDepth) - 128.0;

            double alpha = 1.0;
            if (!opaque) {
                const int maskColumn = std::min(x + splitColumn, frame.packedWidth - 1);
                const double maskCode = unpackLumaCode(lumaCodeAt(frame, maskColumn, y),
                                                       frame.bitDepth, params.limitedRange);
                const double alpha0 = params.limitedRange ? clamp01((maskCode - 16.0) / 219.0)
                                                          : clamp01(maskCode / 255.0);
                const double coverage = clamp01(alpha0 / 0.25);
                const double smooth = coverage * coverage * (3.0 - 2.0 * coverage);
                alpha = clamp01(alpha0 * params.gain + params.lift * smooth);
            }

            const std::size_t index =
                (static_cast<std::size_t>(y) * static_cast<std::size_t>(frame.displayWidth) +
                 static_cast<std::size_t>(x)) *
                4u;
            if (alpha <= 0.0) {
                // Straight alpha: a fully transparent pixel is black, never the colour underneath.
                out[index + 0] = 0;
                out[index + 1] = 0;
                out[index + 2] = 0;
                out[index + 3] = 0;
                continue;
            }

            const double luma = unpackLumaCode(lumaCodeAt(frame, colourColumn, y), frame.bitDepth, params.limitedRange);
            double red = 0.0;
            double green = 0.0;
            double blue = 0.0;
            if (params.limitedRange) {
                const double l = (luma - 16.0) * 1.164383;
                red = l + 1.596027 * vScaled;
                green = l - 0.812968 * vScaled - 0.391762 * uScaled;
                blue = l + 2.017232 * uScaled;
            } else {
                red = luma + 1.402 * vScaled;
                green = luma - 0.344136 * uScaled - 0.714136 * vScaled;
                blue = luma + 1.772 * uScaled;
            }

            out[index + 0] = toByte(blue);
            out[index + 1] = toByte(green);
            out[index + 2] = toByte(red);
            out[index + 3] = toByte(alpha * 255.0);
        }
    }

    bgraOut = std::move(out);
    return true;
}

}  // namespace versus::receiver

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// SBS alpha unpack, reference half.
//
// The sender packs a base WxH frame into a 2W x H NV12 frame: the colour half at columns 0..W-1
// (straight alpha, A == 0 forced black) and the mask half at W..2W-1 (R = G = B = alpha, neutral
// chroma). Both halves are BT.601 limited-range luma, so the mask carries 220 codes for 256 alphas
// and the unpack is a defined, lossy mapping rather than a recovery.
//
// This file is the readable statement of that mapping; the compute shader in sbs_unpacker.cpp is the
// shipping implementation and must agree with it code for code. Reference and shader share nothing:
// an oracle that calls the code it judges proves nothing.
namespace versus::receiver {

enum class UnpackBitDepth {
    Eight = 8,
    Ten = 10,
};

// How the decoded frame carries transparency.
//
// SideBySide is the packed-sbs-v1 wire: 2W x H, colour half then mask half. Opaque is ordinary video:
// W x H, every column is colour and there is no mask, so the output is the frame itself with alpha
// 255. The two layouts are not the same geometry with a different split point - a split of 1.0 on a
// W x H frame is not a valid split, and treating it as one loses the last column.
enum class UnpackLayout {
    SideBySide,
    Opaque,
};

// One packed frame's planes, as a decoder hands them over: luma at the packed width, chroma at half
// width, and possibly more rows than the displayed frame (D3D11VA pads the height: a 360-line source
// decodes into 368 or 384 rows, measured on this host).
struct PackedSbsFrame {
    const std::uint8_t *luma = nullptr;
    std::size_t lumaStride = 0;    // bytes per packed luma row
    const std::uint8_t *chroma = nullptr;
    std::size_t chromaStride = 0;  // bytes per chroma row; U at even bytes, V at odd bytes
    UnpackLayout layout = UnpackLayout::SideBySide;
    int packedWidth = 0;
    int packedHeight = 0;   // frame rows; equals displayHeight (coded padding is a texture property)
    int displayWidth = 0;   // output columns
    int displayHeight = 0;  // output rows; rows >= this are never read
    UnpackBitDepth bitDepth = UnpackBitDepth::Eight;
};

struct UnpackParams {
    // Fraction of the packed width where the colour half ends. 0.5 for a conforming 2W x H frame;
    // the range exists so a stream that does not fill its frame can still be unpacked.
    double split = 0.5;
    // The wire is BT.601 limited range. A decoder that already expanded the range is the only reason
    // to turn this off.
    bool limitedRange = true;
    // Linear scale on the expanded mask, 0..4.
    double gain = 1.0;
    // Added weighted by the mask's own coverage (smoothstep(0, 0.25, a0)), -1..1. Never invents
    // coverage where the mask is zero.
    double lift = 0.0;
};

// Why a packed/display pair is not a 2W x H SBS frame, or nullptr when it is one.
//
// The wire format is fixed: the packed width is twice the displayed width and both heights are
// equal. A display shorter than its packed half is not a crop of this layout, it is a different
// layout, and silently cropping it would ship the wrong picture; coded texture padding is a
// property of the decoder's surface (1080 may arrive in a 1088-row texture), never of the geometry.
const char *sbsGeometryError(UnpackLayout layout, int packedWidth, int packedHeight,
                             int displayWidth, int displayHeight);
// The packed-sbs-v1 rule, kept as the short form every SBS caller already uses.
const char *sbsGeometryError(int packedWidth, int packedHeight, int displayWidth, int displayHeight);

// The split column: lround(split * packedWidth), clamped to [1, packedWidth - 1] so both halves
// exist. For a conforming frame this is exactly packedWidth / 2.
int unpackSplitColumn(double split, int packedWidth);

// 8-bit-equivalent luma of one raw code. Limited range maps the 10-bit codes (64..940) onto 16..235,
// which is the space the taps are defined for; full range is a plain 10 -> 8 rescale. A frame the
// encoder shifted from 8 bits inverts exactly under either.
double unpackLumaCode(int code, UnpackBitDepth bitDepth, bool limitedRange);
// 8-bit-equivalent chroma of one raw code: the 10-bit neutral is 512 and one 8-bit step is 4 codes.
double unpackChromaCode(int code, UnpackBitDepth bitDepth);

// The alpha the mask code maps to, before gain and lift: 0..1.
double unpackMaskAlpha(int code, UnpackBitDepth bitDepth, bool limitedRange);

// Straight BGRA at displayWidth x displayHeight, one row-major copy into `bgraOut`. A pixel whose
// alpha reaches zero is written as (0,0,0,0): the wire is straight alpha, so no colour may survive
// under a fully transparent pixel. Returns false without touching `bgraOut` when the frame geometry
// cannot be read.
bool unpackSbsReference(const PackedSbsFrame &frame, const UnpackParams &params,
                        std::vector<std::uint8_t> &bgraOut);

}  // namespace versus::receiver

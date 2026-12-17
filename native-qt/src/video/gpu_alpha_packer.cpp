#include "versus/video/gpu_alpha_packer.h"

#include "versus/video/aspect_fit.h"

#include <spdlog/spdlog.h>

#include <d3d10.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

namespace versus::video {

namespace {

// How many 1 ms polls the construction-time probe gives the timestamp interval
// to report before it declares the device unable to timestamp. Bounded and paid
// once: on a device whose queries work the probe returns on the first or second
// attempt (measured), and only a device that genuinely cannot report pays the
// full budget.
constexpr int kTimingProbeAttempts = 16;

// Compute shader: term-for-term Nv12Kernel arithmetic (byte equality is the
// contract; bitrate depends on these bytes). One flat 2W x H luma plane and one
// W x H/2 interleaved chroma plane; base column c writes colour at c and mask at
// c + baseWidth; colour rules and truncating un-premultiply match
// nv12_kernel_detail::packedPixel (A == 0 forced black); chroma is the kernel's
// 2x2 box with +2 rounding and integer truncation; unwritten positions take 128,
// matching the prefill.
//
// Source is read as raw bytes, not a texture view: a float4 view reorders
// channels (measured red in .x while memory was blue), silently swapping BT.601
// coefficients. A byte read has no channel order to get wrong.
const char *const kPackingShaderSource = R"HLSL(
cbuffer PackConstants : register(b0) {
    int baseWidth;
    int baseHeight;
    int srcStride;
    int association;
    int packedWidth;
    int yRows;
    int uvRows;
    int uvRowBase;
    int uvBytes;
    // The fitted (letterboxed) rect inside the OUTPUT base geometry, which is
    // blitBgraAspectFit's computeAspectFitRect result. baseWidth/baseHeight are
    // the output base geometry; the source frame may be a different size, which
    // is what the axis maps and this rect reconcile.
    int fitX;
    int fitY;
    int fitW;
    int fitH;
    int cFitX;
    int cFitY;
    int cFitW;
    int cFitH;
    int maskOpaqueCeiling;
    int isIdentity;
    int pad2;
};

#ifdef SOURCE_TEXTURE
// The same source, sampled where it lives. A UNORM resource cannot be viewed as
// a UINT one, so the texel arrives as floats and the read has to be put back
// into the byte path's order explicitly - see sourceTexel.
Texture2D<float4> residentSource : register(t0);
#else
ByteAddressBuffer packedSource : register(t0);
#endif
// Per-output-column and per-output-row bilinear taps and 8-bit weights:
// int4(x0, x1, weight, 0). Computed on the HOST by the same integer arithmetic
// blitBgraAspectFit uses (lround(frac * 256), clamped), because the weight
// quantisation is what byte equality with the CPU path depends on - reproducing
// it in floating point here would be a different function.
//
// The identity case is exact by construction, which is what lets the non-scaled
// path keep using this read: with x0 == x1 == column and weight 0,
// (p00 * 256 * 256 + 32768) >> 16 == p00. The existing byte-for-byte parity
// gates are the proof that it is, so they now guard the scaled shader too.
StructuredBuffer<int4> xAxis : register(t1);
StructuredBuffer<int4> yAxis : register(t2);
// The output is ONE DXGI_FORMAT_NV12 resource, written through two
// PLANE-SPECIFIC views. The plane is selected by the view's FORMAT, because
// D3D11 has no plane index: PlaneSlice appears nowhere in d3d11.h (it is
// D3D12-only) and D3D11_UNORDERED_ACCESS_VIEW_DESC carries only Format and
// ViewDimension. An NV12-format view is rejected with E_INVALIDARG, so R8 and
// R8G8 are not a workaround - they are the documented way to address the planes.
//
// R8_UINT/R8G8_UINT rather than UNORM because the views must match the shader's
// UAV resource return types: a UINT-returning UAV against a UNORM view is a
// mismatch D3D11 reports only through the debug layer, and the driver silently
// drops every write while the dispatch still succeeds.
RWTexture2D<uint> lumaPlane : register(u0);
// One texel is one interleaved chroma PAIR, so a thread writes U and V together:
// R holds U and G holds V - the chroma mapping is U -> R8, V -> G8, verified by
// writing (100,200), (102,200), (100,202) and reading those exact bytes back -
// and that is what makes uvRow[x] = u and uvRow[x + 1] = v in the frame's bytes
// without addressing individual chroma bytes.
RWTexture2D<uint2> chromaPlane : register(u1);

// The BGRA byte quad of one source pixel. ByteAddressBuffer loads are 4-byte
// aligned, so the pixel's own 4-byte word is loaded once and unpacked - which is
// also what makes the row stride free to be any multiple of four.
//
// The source is read as raw BYTES rather than through a texture view on purpose.
// Loading a BGRA surface as a float4 puts the channels in the VIEW's order, not
// the buffer's, and on the hardware this was measured on the red byte came back
// in .x while the byte in memory was blue - which silently swaps two of the
// BT.601 coefficients and produces luma that is wrong by a small amount and
// looks plausible. A byte read has no channel order to get wrong.
uint4 sourceTexel(int column, int row) {
#ifdef SOURCE_TEXTURE
    // The one place the two source paths differ. A BGRA texture viewed as
    // Texture2D<float4> reports the channels in the VIEW's order - .x is red -
    // while the byte in memory is blue, and the warning above is exactly about
    // that swap. So the read is reordered back into memory order, B then G then
    // R then A, before anything downstream sees it: same bytes, same order, same
    // coefficients.
    //
    // UNORM conversion is exact in both directions for an 8-bit channel: the
    // stored word is c and the sampled float is round(c / 255), so
    // (uint)(v * 255.0f + 0.5f) is c again for every c in [0, 255]. The
    // byte-for-byte gate against the CPU oracle is what proves it here rather
    // than the argument.
    const float4 texel = residentSource.Load(int3(column, row, 0));
    return uint4((uint)(texel.z * 255.0f + 0.5f),
                 (uint)(texel.y * 255.0f + 0.5f),
                 (uint)(texel.x * 255.0f + 0.5f),
                 (uint)(texel.w * 255.0f + 0.5f));
#else
    const uint word = packedSource.Load((uint)(row * srcStride + column * 4));
    return uint4(word & 0xFFu, (word >> 8) & 0xFFu, (word >> 16) & 0xFFu, (word >> 24) & 0xFFu);
#endif
}

// The source pixel AT AN OUTPUT BASE COORDINATE: blitBgraAspectFit's arithmetic,
// with its aspect fit and its 8-bit fixed-point bilinear, and ONE deliberate
// difference - outside the fitted rect this returns B = G = R = A = 0 rather
// than the CPU path's opaque pad. The mask half of the packed frame derives from
// this pixel, so the CPU's opaque pad would composite as an opaque bar around
// the picture instead of being absent.
//
// The arithmetic is the CPU's term for term, in integer:
//   top    = p00 * (256 - wx) + p01 * wx
//   bottom = p10 * (256 - wx) + p11 * wx
//   out    = (top * (256 - wy) + bottom * wy + 32768) >> 16
// A tolerance here would be the defect: the encoded bitrate depends on these
// bytes, and the CPU reference is the shipped one.
uint4 sourcePixel(int column, int row) {
    if (isIdentity != 0) {
        return sourceTexel(column, row);
    }
    if (column < fitX || column >= fitX + fitW || row < fitY || row >= fitY + fitH) {
#ifdef OPAQUE_UNPACKED
        return uint4(0u, 0u, 0u, 255u);
#else
        return uint4(0u, 0u, 0u, 0u);
#endif
    }
    const int dx = column - fitX;
    const int dy = row - fitY;
    const int4 ax = xAxis[dx];
    const int4 ay = yAxis[dy];
    const int iwx = 256 - ax.z;
    const int iwy = 256 - ay.z;
    const uint4 p00 = sourceTexel(ax.x, ay.x);
    const uint4 p01 = sourceTexel(ax.y, ay.x);
    const uint4 p10 = sourceTexel(ax.x, ay.y);
    const uint4 p11 = sourceTexel(ax.y, ay.y);
    uint4 result;
    [unroll] for (int c = 0; c < 4; ++c) {
        const int top = (int)p00[c] * iwx + (int)p01[c] * ax.z;
        const int bottom = (int)p10[c] * iwx + (int)p11[c] * ax.z;
        result[c] = (uint)((top * iwy + bottom * ay.z + 32768) >> 16);
    }
    return result;
}

// nv12_kernel_detail::packedPixel's colour rule for one packed sample: a fully
// transparent pixel is black, and premultiplied colour is divided by max(A, 1)
// with the truncation and the clamp the kernel uses. Returns B, G, R.
int3 packedColourFromPixel(uint4 pixel) {
#ifdef OPAQUE_UNPACKED
    return int3((int)pixel.x, (int)pixel.y, (int)pixel.z);
#else
    const int alpha = (int)pixel.w;
    if (alpha == 0) {
        return int3(0, 0, 0);
    }
    if (association == 0) {
        return int3((int)pixel.x, (int)pixel.y, (int)pixel.z);
    }
    return min(int3((int)pixel.x * 255 / alpha, (int)pixel.y * 255 / alpha,
                    (int)pixel.z * 255 / alpha),
               int3(255, 255, 255));
#endif
}

int3 packedColourOf(int column, int row) {
    return packedColourFromPixel(sourcePixel(column, row));
}

uint lumaByte(int3 colour) {
    // nv12_kernel_detail::lumaOf, including its coefficient order.
    const int luma = ((66 * colour.z + 129 * colour.y + 25 * colour.x + 128) >> 8) + 16;
    return (uint)clamp(luma, 0, 255);
}

#ifndef OPAQUE_UNPACKED
int remapMaskAlpha(int alpha) {
    if (maskOpaqueCeiling <= 0 || maskOpaqueCeiling >= 255 || alpha <= 0) {
        return alpha;
    }
    if (alpha >= maskOpaqueCeiling) {
        return 255;
    }
    // Exact half-up for any ceiling, even or odd: floor((2*255*a + c) / (2*c)).
    // The simpler (255*a + c/2)/c truncates c/2 for an odd ceiling; no shipped
    // ceiling is odd, but the CPU and GPU must stay on one formula either way.
    return (alpha * 510 + maskOpaqueCeiling) / (2 * maskOpaqueCeiling);
}

uint maskLumaByte(int alpha) {
    const int luma = ((220 * alpha + 128) >> 8) + 16;
    return (uint)clamp(luma, 0, 255);
}
#endif

[numthreads(16, 8, 1)]
void PackNv12(uint3 id : SV_DispatchThreadID) {
    const int x = (int)id.x;
    const int y = (int)id.y;
#ifdef OPAQUE_UNPACKED
    if (x >= baseWidth) {
        return;
    }
#else
    if (x >= packedWidth) {
        return;
    }
#endif

    if (y < yRows) {
#ifdef OPAQUE_UNPACKED
        lumaPlane[int2(x, y)] = lumaByte(packedColourOf(x, y));
        return;
#else
        // Luma. The colour half reads base column x; the mask half reads base
        // column x - baseWidth.
        if (x < baseWidth) {
            lumaPlane[int2(x, y)] = lumaByte(packedColourOf(x, y));
        } else {
            // The mask half is R = G = B = alpha, so its luma is a function of
            // the alpha alone.
            const int alpha = remapMaskAlpha((int)sourcePixel(x - baseWidth, y).w);
            lumaPlane[int2(x, y)] = maskLumaByte(alpha);
        }
        return;
#endif
    }

    // Chroma. One thread per interleaved PAIR, not per byte: the plane view is
    // R8G8, so a thread writes U and V together.
    //
    // The block this pair filters is at PACKED COLUMNS 2x and 2x + 1 - that is
    // where uvRow[x] = u and uvRow[x + 1] = v come from - and NOT at x and x + 1.
    // Deriving the block from the column INDEX reads a block one packed column
    // left, which yields plausible chroma that is wrong by a few LSB on every
    // pair, and that defect can survive a parity gate on a different output
    // layout. See the task report.
    const int chromaRow = y - uvRowBase;
    if (chromaRow < 0 || chromaRow >= uvRows) {
        return;
    }

    // A pair is computed for every complete 2x2 block of luma rows - the kernel's
    // loop is `y + 1 < dstH`, so chroma row c covers luma rows 2c and 2c + 1.
    // What keeps its 128 fill is the odd final LUMA row, which has no following
    // row to pair with, and the pad rows the resource has and the frame does not;
    // both are already 128 from the clear.
    const int lumaRow0 = chromaRow * 2;
    if (lumaRow0 + 1 < baseHeight) {
#ifdef OPAQUE_UNPACKED
        const int packedColumn0 = 2 * x;
        if (packedColumn0 >= baseWidth) {
            return;
        }
        const int packedColumn1 = min(2 * x + 1, baseWidth - 1);
        const int bottomLumaRow = min(lumaRow0 + 1, baseHeight - 1);
        int3 triple[4];
        triple[0] = packedColourOf(packedColumn0, lumaRow0);
        triple[1] = packedColourOf(packedColumn1, lumaRow0);
        triple[2] = packedColourOf(packedColumn0, bottomLumaRow);
        triple[3] = packedColourOf(packedColumn1, bottomLumaRow);
#else
        // The kernel clamps the block's bottom row to the frame edge
        // (`std::min(y + 1, dstH - 1)`) and its right column to the packed
        // width, so the block at the colour/mask boundary reuses the last column
        // of one half rather than being skipped. Which half a sample is in is
        // decided PER SAMPLE: with an odd base width the boundary pair genuinely
        // spans both halves - its left column is the last colour pixel and its
        // right column is the first mask pixel, which is what the kernel's own
        // packedRow does.
        const int packedColumn0 = 2 * x;
        if (packedColumn0 >= packedWidth) {
            return;
        }
        if (packedColumn0 >= baseWidth) {
            // In the mask half R == G == B == alpha, so the BT.601 chroma terms
            // sum to zero and (u, v) is identically (128, 128).
            chromaPlane[int2(x, chromaRow)] = uint2(128u, 128u);
            return;
        }
        const int packedColumn1 = min(2 * x + 1, packedWidth - 1);
        const int bottomLumaRow = min(lumaRow0 + 1, baseHeight - 1);
        int3 triple[4];
        for (int i = 0; i < 4; ++i) {
            const int column = (i & 1) == 0 ? packedColumn0 : packedColumn1;
            const int row = (i >> 1) == 0 ? lumaRow0 : bottomLumaRow;
            if (column < baseWidth) {
                triple[i] = packedColourOf(column, row);
            } else {
                // The mask half's colour is R = G = B = alpha on all four.
                const int sampleAlpha = remapMaskAlpha((int)sourcePixel(column - baseWidth, row).w);
                triple[i] = int3(sampleAlpha, sampleAlpha, sampleAlpha);
            }
        }
#endif
        const int b = (triple[0].x + triple[1].x + triple[2].x + triple[3].x + 2) / 4;
        const int g = (triple[0].y + triple[1].y + triple[2].y + triple[3].y + 2) / 4;
        const int r = (triple[0].z + triple[1].z + triple[2].z + triple[3].z + 2) / 4;
        const int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
        const int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
        chromaPlane[int2(x, chromaRow)] = uint2((uint)clamp(u, 0, 255), (uint)clamp(v, 0, 255));
    }
}

// Fast even-dimension quad dispatch: one thread processes one 2x2 source block,
// reading each source texel once and writing every luma and chroma element
// without requiring a pre-dispatch UAV clear.
[numthreads(16, 8, 1)]
void PackNv12Quad(uint3 id : SV_DispatchThreadID) {
    const int halfW = baseWidth >> 1;
    const int halfH = baseHeight >> 1;
    const int bx = (int)id.x;
    const int by = (int)id.y;
    if (bx >= halfW || by >= halfH) {
        return;
    }
    const int x0 = bx << 1;
    const int x1 = x0 + 1;
    const int y0 = by << 1;
    const int y1 = y0 + 1;

    const uint4 s00 = sourcePixel(x0, y0);
    const uint4 s10 = sourcePixel(x1, y0);
    const uint4 s01 = sourcePixel(x0, y1);
    const uint4 s11 = sourcePixel(x1, y1);

    const int3 c00 = packedColourFromPixel(s00);
    const int3 c10 = packedColourFromPixel(s10);
    const int3 c01 = packedColourFromPixel(s01);
    const int3 c11 = packedColourFromPixel(s11);

    lumaPlane[int2(x0, y0)] = lumaByte(c00);
    lumaPlane[int2(x1, y0)] = lumaByte(c10);
    lumaPlane[int2(x0, y1)] = lumaByte(c01);
    lumaPlane[int2(x1, y1)] = lumaByte(c11);

    const int b = (c00.x + c10.x + c01.x + c11.x + 2) / 4;
    const int g = (c00.y + c10.y + c01.y + c11.y + 2) / 4;
    const int r = (c00.z + c10.z + c01.z + c11.z + 2) / 4;
    const int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
    const int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
    chromaPlane[int2(bx, by)] = uint2((uint)clamp(u, 0, 255), (uint)clamp(v, 0, 255));

#ifndef OPAQUE_UNPACKED
    lumaPlane[int2(baseWidth + x0, y0)] = maskLumaByte(remapMaskAlpha((int)s00.w));
    lumaPlane[int2(baseWidth + x1, y0)] = maskLumaByte(remapMaskAlpha((int)s10.w));
    lumaPlane[int2(baseWidth + x0, y1)] = maskLumaByte(remapMaskAlpha((int)s01.w));
    lumaPlane[int2(baseWidth + x1, y1)] = maskLumaByte(remapMaskAlpha((int)s11.w));
    chromaPlane[int2(halfW + bx, by)] = uint2(128u, 128u);
#endif
}
)HLSL";

// Aspect-fit integer bilinear scaler for NV12 texture sources (e.g. hardware
// Media Foundation camera capture). Reads luma (R8_UINT) and chroma
// (R8G8_UINT) plane SRVs directly and writes the pooled NV12 output surface,
// padding letterbox margins with BT.601 limited-range black (Y=16, UV=128).
const char *const kNv12ScaleShaderSource = R"HLSL(
cbuffer PackConstants : register(b0) {
    int baseWidth;
    int baseHeight;
    int srcStride;
    int association;
    int packedWidth;
    int yRows;
    int uvRows;
    int uvRowBase;
    int uvBytes;
    int fitX;
    int fitY;
    int fitW;
    int fitH;
    int cFitX;
    int cFitY;
    int cFitW;
    int cFitH;
    int maskOpaqueCeiling; // layout-only for this shader: the NV12 scaler has no mask half
    int isIdentity;
    int pad2;
};

Texture2D<uint> srcLuma : register(t0);
StructuredBuffer<int4> xAxis : register(t1);
StructuredBuffer<int4> yAxis : register(t2);
Texture2D<uint2> srcChroma : register(t3);
StructuredBuffer<int4> cxAxis : register(t4);
StructuredBuffer<int4> cyAxis : register(t5);
RWTexture2D<uint> lumaPlane : register(u0);
RWTexture2D<uint2> chromaPlane : register(u1);

uint sampleLumaByte(int sx, int sy) {
    return srcLuma.Load(int3(sx, sy, 0));
}

uint2 sampleChromaBytes(int sx, int sy) {
    return srcChroma.Load(int3(sx, sy, 0));
}

[numthreads(32, 4, 1)]
void ScaleNv12(uint3 id : SV_DispatchThreadID) {
    const int x = (int)id.x;
    const int y = (int)id.y;
    if (x >= baseWidth) {
        return;
    }

    if (y < yRows) {
        if (isIdentity != 0) {
            lumaPlane[int2(x, y)] = sampleLumaByte(x, y);
            return;
        }
        if (x < fitX || x >= fitX + fitW || y < fitY || y >= fitY + fitH) {
            lumaPlane[int2(x, y)] = 16u;
            return;
        }
        const int4 ax = xAxis[x - fitX];
        const int4 ay = yAxis[y - fitY];
        const int iwx = 256 - ax.z;
        const int iwy = 256 - ay.z;
        const int top = (int)sampleLumaByte(ax.x, ay.x) * iwx + (int)sampleLumaByte(ax.y, ay.x) * ax.z;
        const int bottom = (int)sampleLumaByte(ax.x, ay.y) * iwx + (int)sampleLumaByte(ax.y, ay.y) * ax.z;
        lumaPlane[int2(x, y)] = (uint)((top * iwy + bottom * ay.z + 32768) >> 16);
        return;
    }

    const int chromaRow = y - uvRowBase;
    if (chromaRow < 0 || chromaRow >= uvRows || 2 * x >= baseWidth) {
        return;
    }
    if (isIdentity != 0) {
        chromaPlane[int2(x, chromaRow)] = sampleChromaBytes(x, chromaRow);
        return;
    }
    if (x < cFitX || x >= cFitX + cFitW || chromaRow < cFitY || chromaRow >= cFitY + cFitH) {
        chromaPlane[int2(x, chromaRow)] = uint2(128u, 128u);
        return;
    }
    const int4 ax = cxAxis[x - cFitX];
    const int4 ay = cyAxis[chromaRow - cFitY];
    const int iwx = 256 - ax.z;
    const int iwy = 256 - ay.z;
    const uint2 p00 = sampleChromaBytes(ax.x, ay.x);
    const uint2 p01 = sampleChromaBytes(ax.y, ay.x);
    const uint2 p10 = sampleChromaBytes(ax.x, ay.y);
    const uint2 p11 = sampleChromaBytes(ax.y, ay.y);
    const int uTop = (int)p00.x * iwx + (int)p01.x * ax.z;
    const int uBot = (int)p10.x * iwx + (int)p11.x * ax.z;
    const int vTop = (int)p00.y * iwx + (int)p01.y * ax.z;
    const int vBot = (int)p10.y * iwx + (int)p11.y * ax.z;
    chromaPlane[int2(x, chromaRow)] = uint2(
        (uint)((uTop * iwy + uBot * ay.z + 32768) >> 16),
        (uint)((vTop * iwy + vBot * ay.z + 32768) >> 16));
}
)HLSL";

// The shader's constant buffer. Every member is 4 bytes and the block is a
// multiple of 16, which D3D11 requires of a constant buffer; the stride is an
// int rather than a size_t because HLSL has no 64-bit integer.
struct PackConstants {
    int baseWidth;
    int baseHeight;
    int srcStride;
    int association;
    int packedWidth;
    int yRows;
    int uvRows;
    int uvRowBase;
    int uvBytes;
    int fitX;
    int fitY;
    int fitW;
    int fitH;
    int cFitX;
    int cFitY;
    int cFitW;
    int cFitH;
    // Read only by PackNv12's mask half. ScaleNv12 and the opaque shader share
    // the layout (one constant-buffer shape for every dispatch) but ignore it.
    int maskOpaqueCeiling;
    int isIdentity;
    int pad2;
};

static_assert(sizeof(PackConstants) == 80, "constant buffer must match cached snapshot size");
static_assert(sizeof(PackConstants) % 16 == 0, "constant buffer must be 16-byte aligned");

int64_t steadyNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool failed(HRESULT hr, const char *what) {
    if (SUCCEEDED(hr)) {
        return false;
    }
    spdlog::warn("[GpuAlphaPacker] {} failed hr=0x{:08x}", what, static_cast<unsigned>(hr));
    return true;
}

// True when the resource's bytes are R,G,B,A rather than B,G,R,A. The resident
// view samples logical colour from either order, so this is asked only where the
// packer crosses to host bytes for a BGRA-typed consumer.
bool sourceTextureIsRgba(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_R8G8B8A8_UNORM;
}

// One mapped row of RGBA into one row of BGRA. Alpha stays where it is; only the
// two colour bytes swap, which is the whole difference between the orders at this
// depth.
void copyRgbaRowAsBgra(const uint8_t *source, uint8_t *destination, std::size_t rowBytes) {
    for (std::size_t index = 0; index + 3 < rowBytes; index += 4) {
        destination[index + 0] = source[index + 2];
        destination[index + 1] = source[index + 1];
        destination[index + 2] = source[index + 0];
        destination[index + 3] = source[index + 3];
    }
}

enum class PackStep : uint8_t {
    Idle = 0,
    WaitContextMutex,
    EnsureOutput,
    Upload,
    ResidentView,
    TimingQuery,
    Dispatch,
    Flush,
    ReadbackMap,
};

const char *packStepName(PackStep step) {
    switch (step) {
        case PackStep::Idle:
            return "idle";
        case PackStep::WaitContextMutex:
            return "wait_context_mutex";
        case PackStep::EnsureOutput:
            return "ensure_output";
        case PackStep::Upload:
            return "upload";
        case PackStep::ResidentView:
            return "resident_view";
        case PackStep::TimingQuery:
            return "timing_query";
        case PackStep::Dispatch:
            return "dispatch";
        case PackStep::Flush:
            return "flush";
        case PackStep::ReadbackMap:
            return "readback_map";
    }
    return "unknown";
}

}  // namespace

const char *GpuAlphaPacker::activePackStepName() const {
    return packStepName(static_cast<PackStep>(activePackStep_.load(std::memory_order_acquire)));
}

// The tick conversion resolvePreviousGpuPhase uses, deliberately outside the anonymous
// namespace so the timing gate can exercise it. It is here because the MEASURED
// branch is otherwise unreachable on any host whose driver refuses timestamp
// queries - which is every host this was developed on - leaving only the "not
// measured" assertion, under which a conversion that silently returned garbage
// would pass. Returns false when the interval is not usable, which is the same
// condition the caller treats as "not measured".
bool ticksToMicroseconds(UINT64 begin, UINT64 end, UINT64 frequency, bool disjoint,
                         int64_t &microseconds) {
    microseconds = 0;
    if (disjoint || frequency == 0 || end < begin) {
        return false;
    }
    const double ticks = static_cast<double>(end - begin);
    microseconds = static_cast<int64_t>(ticks * 1000000.0 / static_cast<double>(frequency));
    return true;
}

GpuAlphaPacker::GpuAlphaPacker() {
    if (!createDevice() || !createPipeline()) {
        // A packer that cannot run must be indistinguishable from one that was
        // never constructed: `available()` false and every method returning
        // false, so the caller's CPU fallback is the only path taken.
        ready_ = false;
        return;
    }
    ready_ = true;
}

GpuAlphaPacker::~GpuAlphaPacker() = default;

bool GpuAlphaPacker::createDevice() {
    // The shape the encoder creates its own device with. Without
    // D3D11_CREATE_DEVICE_BGRA_SUPPORT a BGRA surface cannot be created at all,
    // which is what the texture overload may be handed.
    D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    D3D_FEATURE_LEVEL created = D3D_FEATURE_LEVEL_11_0;

    // D3D11_CREATE_DEVICE_VIDEO_SUPPORT is what lets a Media Foundation video
    // transform and its DXGI device manager use this device: the camera reader
    // attaches one (`MF_SOURCE_READER_D3D_MANAGER`) and the in-process encoder
    // adopts the device. It is additive for every compute path here, so ask for
    // it. A host whose adapter refuses the flag still gets the shader routes by
    // retrying without it; what is lost there is the GPU camera/MFT sharing, not
    // the packer itself.
    auto createDeviceWithFlags = [&](UINT flags) {
        return D3D11CreateDevice(nullptr,
                                 D3D_DRIVER_TYPE_HARDWARE,
                                 nullptr,
                                 flags,
                                 featureLevels,
                                 ARRAYSIZE(featureLevels),
                                 D3D11_SDK_VERSION,
                                 device_.ReleaseAndGetAddressOf(),
                                 &created,
                                 context_.ReleaseAndGetAddressOf());
    };
    HRESULT hr = createDeviceWithFlags(D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                                       D3D11_CREATE_DEVICE_VIDEO_SUPPORT);
    if (FAILED(hr)) {
        spdlog::warn("[GpuAlphaPacker] D3D11CreateDevice with VIDEO_SUPPORT failed hr=0x{:08x}; "
                     "retrying without it (camera/MFT device sharing will be unavailable)",
                     static_cast<unsigned>(hr));
        device_.Reset();
        context_.Reset();
        created = D3D_FEATURE_LEVEL_11_0;
        hr = createDeviceWithFlags(D3D11_CREATE_DEVICE_BGRA_SUPPORT);
    }
    // NO WARP RETRY, deliberately. WARP reports feature level 11.0, so a software
    // fallback here would pass the guard below, report `available() == true`, and
    // leave a host whose hardware D3D11 failed silently running a software
    // rasterizer plus this pass's ~5.3 ms of host copies per frame - instead of
    // the fused CPU kernel this design designates as THE fallback. Selecting a
    // software path the design did not choose is worse than an honest refusal, so
    // a hardware failure returns false and the caller uses the CPU kernel.
    // The encoder's own device creation has no WARP branch for the same reason.
    if (FAILED(hr)) {
        spdlog::warn("[GpuAlphaPacker] no hardware D3D11 device, falling back to the CPU kernel "
                     "hr=0x{:08x}",
                     static_cast<unsigned>(hr));
        return false;
    }
    // cs_5_0 needs feature level 11.0; anything lower cannot run this shader and
    // must report unavailable rather than fail once per frame.
    if (created < D3D_FEATURE_LEVEL_11_0) {
        spdlog::warn("[GpuAlphaPacker] device is feature level {:#x}, below the compute path",
                     static_cast<unsigned>(created));
        device_.Reset();
        context_.Reset();
        return false;
    }
    // This device is also handed to an in-process Media Foundation encoder for the
    // zero-copy hand-off (VideoEncoder::adoptD3D11Device). What
    // MFT_MESSAGE_SET_D3D_MANAGER then gives that transform is the DEVICE: it pulls
    // the immediate context out of the manager under LockDevice, and that is why
    // the encoder turns D3D11 multithread protection on at adoption - the lock
    // serialises the MFT's own calls, not this class's or the capture thread's.
    // That protection is deliberately NOT enabled here: it costs a lock on every
    // immediate-context call for the whole process, and the host-byte path, which
    // is every run without a hand-off, must not pay it.
    //
    // What the manager does NOT give is ordering between this class's dispatch and
    // the transform's read of the surface: D3D11 orders commands within one context
    // and the transform's copy is its own submission. That ordering is closed by
    // the hand-off gate rather than by a per-frame fence - tests/test_nv12_passthrough.cpp
    // encodes the same fixtures through the host path and through the surface path
    // and requires bit-identical H.264 for every frame, so a read that overtook the
    // dispatch fails the gate instead of shipping a torn frame. A fence would put a
    // bounded wait on every frame to cover a hazard a gate can see for free.
    return true;
}

bool GpuAlphaPacker::createPipeline() {
    // One source, compiled twice: the byte path and the resident-texture path
    // differ only in how sourceTexel reads its four bytes, and a second copy of
    // the shader would be a second place for the arithmetic to drift.
    const auto compileShader = [&](const char *source,
                                   const char *sourceName,
                                   const char *entryPoint,
                                   const D3D_SHADER_MACRO *defines,
                                   Microsoft::WRL::ComPtr<ID3D11ComputeShader> &out) {
        Microsoft::WRL::ComPtr<ID3DBlob> bytecode;
        Microsoft::WRL::ComPtr<ID3DBlob> errors;
        const HRESULT hr = D3DCompile(source,
                                      std::strlen(source),
                                      sourceName,
                                      defines,
                                      nullptr,
                                      entryPoint,
                                      "cs_5_0",
                                      D3DCOMPILE_OPTIMIZATION_LEVEL3,
                                      0,
                                      bytecode.GetAddressOf(),
                                      errors.GetAddressOf());
        if (FAILED(hr)) {
            spdlog::error("[GpuAlphaPacker] shader compile ({}) failed hr=0x{:08x}: {}",
                          entryPoint,
                          static_cast<unsigned>(hr),
                          errors ? static_cast<const char *>(errors->GetBufferPointer())
                                 : "no detail");
            return false;
        }
        return !failed(device_->CreateComputeShader(bytecode->GetBufferPointer(),
                                                    bytecode->GetBufferSize(),
                                                    nullptr,
                                                    out.GetAddressOf()),
                       "CreateComputeShader");
    };
    const D3D_SHADER_MACRO textureDefines[] = {{"SOURCE_TEXTURE", "1"}, {nullptr, nullptr}};
    const D3D_SHADER_MACRO opaqueByteDefines[] = {{"OPAQUE_UNPACKED", "1"}, {nullptr, nullptr}};
    const D3D_SHADER_MACRO opaqueTextureDefines[] = {
        {"SOURCE_TEXTURE", "1"}, {"OPAQUE_UNPACKED", "1"}, {nullptr, nullptr}};
    if (!compileShader(kPackingShaderSource, "gpu_alpha_packer.hlsl", "PackNv12", nullptr, shader_) ||
        !compileShader(kPackingShaderSource, "gpu_alpha_packer.hlsl", "PackNv12", textureDefines, textureShader_) ||
        !compileShader(kPackingShaderSource, "gpu_alpha_packer.hlsl", "PackNv12Quad", nullptr, quadByteShader_) ||
        !compileShader(kPackingShaderSource, "gpu_alpha_packer.hlsl", "PackNv12Quad", textureDefines, quadTextureShader_) ||
        !compileShader(kPackingShaderSource, "gpu_alpha_packer.hlsl", "PackNv12Quad", opaqueByteDefines, opaqueByteShader_) ||
        !compileShader(kPackingShaderSource, "gpu_alpha_packer.hlsl", "PackNv12Quad", opaqueTextureDefines, opaqueTextureShader_) ||
        !compileShader(kNv12ScaleShaderSource, "gpu_nv12_scaler.hlsl", "ScaleNv12", nullptr, nv12ScaleShader_)) {
        return false;
    }

    D3D11_BUFFER_DESC constantDesc{};
    constantDesc.ByteWidth = sizeof(PackConstants);
    constantDesc.Usage = D3D11_USAGE_DYNAMIC;
    constantDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    constantDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (failed(device_->CreateBuffer(&constantDesc, nullptr, constants_.GetAddressOf()),
               "CreateBuffer(constants)")) {
        return false;
    }
    constantsValid_ = false;

    D3D11_QUERY_DESC disjointDesc{};
    disjointDesc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    disjointDesc.MiscFlags = 0;
    D3D11_QUERY_DESC timestampDesc{};
    timestampDesc.Query = D3D11_QUERY_TIMESTAMP;
    timestampDesc.MiscFlags = 0;
    HRESULT hrTiming = S_OK;
    for (TimingTriple &triple : timingRing_) {
        hrTiming = device_->CreateQuery(&disjointDesc, triple.disjoint.GetAddressOf());
        hrTiming = SUCCEEDED(hrTiming)
                       ? device_->CreateQuery(&timestampDesc, triple.begin.GetAddressOf())
                       : hrTiming;
        hrTiming = SUCCEEDED(hrTiming)
                       ? device_->CreateQuery(&timestampDesc, triple.end.GetAddressOf())
                       : hrTiming;
        if (FAILED(hrTiming)) {
            break;
        }
    }
    if (FAILED(hrTiming)) {
        // Timings are diagnostics, not correctness. A device that cannot be
        // timestamped still packs; its GPU phase reports 0, and gpuTimingAvailable()
        // is false so a reader can tell "not measured" from "instant".
        spdlog::warn("[GpuAlphaPacker] timestamp queries unavailable hr=0x{:08x}",
                     static_cast<unsigned>(hrTiming));
        timingRing_ = {};
        timingRingSlot_ = -1;
        timingQueriesReady_ = false;
    } else {
        timingQueriesReady_ = true;
        // A device can accept the query objects and still refuse to report them,
        // and the read that decides it has to be non-blocking and RETRIED.
        //
        // What the previous version of this probe got wrong, measured on an RTX
        // 5070 Ti (see .superpowers/.../diag_gpu_timestamps.cpp):
        //
        //   * It read the interval in the same submission that opened it. An
        //     interval that has not executed does not report, and GetData answers
        //     S_FALSE (0x00000001) - it does NOT block and flush as the comment
        //     here used to claim: 20 consecutive flags-0 reads of a fresh interval
        //     returned S_FALSE in 0.077 ms total, worst 0.006 ms.
        //   * On S_FALSE the output struct is left ZEROED, so `probe.Frequency ==
        //     0` was reading a buffer that was never written, and the warning told
        //     the operator the adapter cannot timestamp. The same device reports
        //     Frequency == 1000000000 once the interval is given a moment to
        //     report.
        //
        // So the probe polls, and it reports the HRESULT it actually saw. It is
        // bounded and it runs once, at construction.
        TimingTriple &probe = timingRing_[0];
        context_->Begin(probe.disjoint.Get());
        context_->End(probe.disjoint.Get());
        context_->Flush();
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data{};
        HRESULT probeHr = S_FALSE;
        int attempts = 0;
        for (; attempts < kTimingProbeAttempts; ++attempts) {
            probeHr = context_->GetData(probe.disjoint.Get(), &data, sizeof(data),
                                       D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (probeHr != S_FALSE) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (probeHr != S_OK) {
            spdlog::warn("[GpuAlphaPacker] timestamp interval did not report: GetData "
                         "hr=0x{:08x} on every one of {} polls; GPU phases will read as "
                         "unmeasured",
                         static_cast<unsigned>(probeHr),
                         attempts);
            timingQueriesReady_ = false;
        } else if (data.Frequency == 0) {
            // A real answer, and a legitimate one: this adapter does not support
            // timestamp queries. Reported as what it is rather than as a failure
            // to read.
            spdlog::warn("[GpuAlphaPacker] the adapter reports timestamp frequency 0 "
                         "(Disjoint={}); it does not support GPU timestamps, so GPU phases "
                         "will read as unmeasured",
                         static_cast<unsigned>(data.Disjoint));
            timingQueriesReady_ = false;
        } else {
            // The verdict, with the numbers it is based on, so a reader can tell a
            // working timestamp clock from a guessed one. The poll count is
            // attempts + 1 because attempts counts the polls that came back
            // S_FALSE; a device that reports immediately prints 1.
            spdlog::info("[GpuAlphaPacker] GPU timestamps available: frequency={} Hz on poll {}, "
                         "Disjoint={}",
                         static_cast<unsigned long long>(data.Frequency),
                         attempts + 1,
                         static_cast<unsigned>(data.Disjoint));
        }
        // The probe's own interval is not a frame's: the ring starts empty, so the
        // first pack opens slot 0 afresh and the probe's ticks are never reported
        // as a dispatch time.
        timingRingSlot_ = -1;
    }
    return true;
}

bool GpuAlphaPacker::ensureSourceBuffer(int sourceHeight, std::size_t sourceStride) {
    if (sourceHeight <= 0 || sourceStride == 0) {
        return false;
    }
    const UINT requiredBytes = static_cast<UINT>(sourceStride * static_cast<std::size_t>(sourceHeight));
    if (sourceBuffer_ && sourceView_) {
        D3D11_BUFFER_DESC existing{};
        sourceBuffer_->GetDesc(&existing);
        if (existing.ByteWidth == requiredBytes) {
            sourceStride_ = sourceStride;
            return true;
        }
    }
    sourceBuffer_.Reset();
    sourceView_.Reset();
    D3D11_BUFFER_DESC sourceDesc{};
    sourceDesc.ByteWidth = requiredBytes;
    sourceDesc.Usage = D3D11_USAGE_DEFAULT;
    sourceDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (failed(device_->CreateBuffer(&sourceDesc, nullptr, sourceBuffer_.GetAddressOf()),
               "CreateBuffer(source)")) {
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sourceViewDesc{};
    sourceViewDesc.Format = DXGI_FORMAT_R32_UINT;
    sourceViewDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sourceViewDesc.Buffer.FirstElement = 0;
    sourceViewDesc.Buffer.NumElements = sourceDesc.ByteWidth / 4u;
    if (failed(device_->CreateShaderResourceView(sourceBuffer_.Get(), &sourceViewDesc,
                                                 sourceView_.GetAddressOf()),
               "CreateShaderResourceView(source)")) {
        sourceBuffer_.Reset();
        return false;
    }
    sourceStride_ = sourceStride;
    return true;
}

bool GpuAlphaPacker::ensureOutputFor(int sourceWidth,
                                     int sourceHeight,
                                     std::size_t sourceStride,
                                     int outputBaseWidth,
                                     int outputBaseHeight,
                                     DispatchMode mode,
                                     bool needSourceBuffer) {
    const int outputWidth = mode == DispatchMode::PackedSbs ? outputBaseWidth * 2 : outputBaseWidth;
    const int resourceWidth = outputWidth + (outputWidth & 1);
    const int resourceHeight = outputBaseHeight + (outputBaseHeight & 1);
    const int outputHeight = outputBaseHeight + outputBaseHeight / 2;
    if (sourceWidth_ == sourceWidth && sourceHeight_ == sourceHeight &&
        outputBaseWidth_ == outputBaseWidth && outputBaseHeight_ == outputBaseHeight &&
        outputMode_ == mode && outputTexture_) {
        if (needSourceBuffer && !ensureSourceBuffer(sourceHeight, sourceStride)) {
            return false;
        }
        return true;
    }

    sourceBuffer_.Reset();
    sourceView_.Reset();
    residentViewCache_.clear();
    nv12ViewCache_.clear();
    activeResidentView_ = nullptr;
    activeNv12LumaView_ = nullptr;
    activeNv12ChromaView_ = nullptr;
    xAxisBuffer_.Reset();
    yAxisBuffer_.Reset();
    xAxisView_.Reset();
    yAxisView_.Reset();
    cxAxisBuffer_.Reset();
    cyAxisBuffer_.Reset();
    cxAxisView_.Reset();
    cyAxisView_.Reset();
    outputTexture_.Reset();
    outputTextureAlt_.Reset();
    outputTextureByte_.Reset();
    lumaViewByte_.Reset();
    chromaViewByte_.Reset();
    lumaView_.Reset();
    chromaView_.Reset();
    lumaViewAlt_.Reset();
    chromaViewAlt_.Reset();
    stagingTexture_.Reset();
    readbackStagingTexture_.Reset();
    readbackStagingDesc_ = {};
    stagingBytes_.clear();
    stagingFrame_.clear();
    constantsValid_ = false;
    sourceWidth_ = 0;
    sourceHeight_ = 0;
    outputBaseWidth_ = 0;
    outputBaseHeight_ = 0;

    if (needSourceBuffer && !ensureSourceBuffer(sourceHeight, sourceStride)) {
        return false;
    }

    D3D11_TEXTURE2D_DESC outputDesc{};
    outputDesc.Width = static_cast<UINT>(resourceWidth);
    outputDesc.Height = static_cast<UINT>(resourceHeight);
    outputDesc.MipLevels = 1;
    outputDesc.ArraySize = 1;
    outputDesc.Format = DXGI_FORMAT_NV12;
    outputDesc.SampleDesc.Count = 1;
    outputDesc.Usage = D3D11_USAGE_DEFAULT;
    outputDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    if (failed(device_->CreateTexture2D(&outputDesc, nullptr, outputTexture_.GetAddressOf()),
               "CreateTexture2D(output NV12)")) {
        return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC lumaDesc{};
    lumaDesc.Format = DXGI_FORMAT_R8_UINT;
    lumaDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    lumaDesc.Texture2D.MipSlice = 0;
    if (failed(device_->CreateUnorderedAccessView(outputTexture_.Get(), &lumaDesc,
                                                  lumaView_.GetAddressOf()),
               "CreateUnorderedAccessView(luma)")) {
        return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC chromaDesc{};
    chromaDesc.Format = DXGI_FORMAT_R8G8_UINT;
    chromaDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    chromaDesc.Texture2D.MipSlice = 0;
    if (failed(device_->CreateUnorderedAccessView(outputTexture_.Get(), &chromaDesc,
                                                  chromaView_.GetAddressOf()),
               "CreateUnorderedAccessView(chroma)")) {
        return false;
    }
    if (failed(device_->CreateTexture2D(&outputDesc, nullptr, outputTextureAlt_.GetAddressOf()),
               "CreateTexture2D(output NV12 alt)") ||
        failed(device_->CreateUnorderedAccessView(outputTextureAlt_.Get(), &lumaDesc,
                                                 lumaViewAlt_.GetAddressOf()),
               "CreateUnorderedAccessView(luma alt)") ||
        failed(device_->CreateUnorderedAccessView(outputTextureAlt_.Get(), &chromaDesc,
                                                 chromaViewAlt_.GetAddressOf()),
               "CreateUnorderedAccessView(chroma alt)")) {
        return false;
    }
    activeOutputSlot_ = 0;

    sourceWidth_ = sourceWidth;
    sourceHeight_ = sourceHeight;
    sourceStride_ = sourceStride;
    outputBaseWidth_ = outputBaseWidth;
    outputBaseHeight_ = outputBaseHeight;
    outputWidth_ = outputWidth;
    outputHeight_ = outputHeight;
    resourceHeight_ = resourceHeight;
    outputMode_ = mode;

    const AspectFitRect fit =
        computeAspectFitRect(sourceWidth, sourceHeight, outputBaseWidth, outputBaseHeight);
    if (fit.width <= 0 || fit.height <= 0) {
        return false;
    }
    fitX_ = fit.x;
    fitY_ = fit.y;
    fitW_ = fit.width;
    fitH_ = fit.height;
    if (!buildAxisMap(sourceWidth, fitW_, xAxisBuffer_, xAxisView_) ||
        !buildAxisMap(sourceHeight, fitH_, yAxisBuffer_, yAxisView_)) {
        return false;
    }
    if (mode == DispatchMode::ScaleNv12) {
        cFitX_ = fitX_ / 2;
        cFitY_ = fitY_ / 2;
        cFitW_ = std::max(1, fitW_ / 2);
        cFitH_ = std::max(1, fitH_ / 2);
        if (!buildAxisMap(std::max(1, sourceWidth / 2), cFitW_, cxAxisBuffer_, cxAxisView_) ||
            !buildAxisMap(std::max(1, sourceHeight / 2), cFitH_, cyAxisBuffer_, cyAxisView_)) {
            return false;
        }
    } else {
        cFitX_ = cFitY_ = cFitW_ = cFitH_ = 0;
    }
    packedBytes_ = mode == DispatchMode::PackedSbs
        ? packedNv12Bytes(outputBaseWidth, outputBaseHeight)
        : nv12FrameBytes(outputBaseWidth, outputBaseHeight);
    return true;
}

bool GpuAlphaPacker::ensureByteOutputTarget() {
    if (outputTextureByte_ && lumaViewByte_ && chromaViewByte_) {
        return true;
    }
    const int resourceWidth = outputWidth_ + (outputWidth_ & 1);
    if (resourceWidth <= 0 || resourceHeight_ <= 0) {
        return false;
    }
    outputTextureByte_.Reset();
    lumaViewByte_.Reset();
    chromaViewByte_.Reset();

    D3D11_TEXTURE2D_DESC outputDesc{};
    outputDesc.Width = static_cast<UINT>(resourceWidth);
    outputDesc.Height = static_cast<UINT>(resourceHeight_);
    outputDesc.MipLevels = 1;
    outputDesc.ArraySize = 1;
    outputDesc.Format = DXGI_FORMAT_NV12;
    outputDesc.SampleDesc.Count = 1;
    outputDesc.Usage = D3D11_USAGE_DEFAULT;
    outputDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

    D3D11_UNORDERED_ACCESS_VIEW_DESC lumaDesc{};
    lumaDesc.Format = DXGI_FORMAT_R8_UINT;
    lumaDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    lumaDesc.Texture2D.MipSlice = 0;

    D3D11_UNORDERED_ACCESS_VIEW_DESC chromaDesc{};
    chromaDesc.Format = DXGI_FORMAT_R8G8_UINT;
    chromaDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    chromaDesc.Texture2D.MipSlice = 0;

    if (failed(device_->CreateTexture2D(&outputDesc, nullptr, outputTextureByte_.GetAddressOf()),
               "CreateTexture2D(output NV12 byte)") ||
        failed(device_->CreateUnorderedAccessView(outputTextureByte_.Get(), &lumaDesc,
                                                 lumaViewByte_.GetAddressOf()),
               "CreateUnorderedAccessView(luma byte)") ||
        failed(device_->CreateUnorderedAccessView(outputTextureByte_.Get(), &chromaDesc,
                                                 chromaViewByte_.GetAddressOf()),
               "CreateUnorderedAccessView(chroma byte)")) {
        outputTextureByte_.Reset();
        lumaViewByte_.Reset();
        chromaViewByte_.Reset();
        return false;
    }
    return true;
}

bool GpuAlphaPacker::buildAxisMap(int sourceExtent,
                                  int targetExtent,
                                  Microsoft::WRL::ComPtr<ID3D11Buffer> &buffer,
                                  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> &view) {
    if (targetExtent <= 0 || sourceExtent <= 0) {
        return false;
    }

    // blitBgraAspectFit's buildAxisMap, term for term: the same centre-of-pixel
    // source position, the same floor, the same clamp to the last source sample
    // and the same lround(frac * 256) weight. This is the arithmetic byte
    // equality depends on, so it is replicated deliberately rather than
    // re-derived, and the gate holds the GPU to it.
    std::vector<int> taps(static_cast<std::size_t>(targetExtent) * 4u, 0);
    const double scale = static_cast<double>(sourceExtent) / std::max(1, targetExtent);
    const int maxCoord = sourceExtent - 1;
    for (int i = 0; i < targetExtent; ++i) {
        double srcPos = ((static_cast<double>(i) + 0.5) * scale) - 0.5;
        int low = static_cast<int>(std::floor(srcPos));
        double frac = srcPos - low;
        if (low < 0) {
            low = 0;
            frac = 0.0;
        } else if (low >= maxCoord) {
            low = maxCoord;
            frac = 0.0;
        }
        const int high = std::min(low + 1, maxCoord);
        const int weight = std::clamp(static_cast<int>(std::lround(frac * 256.0)), 0, 256);
        const std::size_t base = static_cast<std::size_t>(i) * 4u;
        taps[base + 0] = low;
        taps[base + 1] = high;
        taps[base + 2] = weight;
    }

    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = static_cast<UINT>(taps.size() * sizeof(int));
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    // int4 per entry: the shader declares StructuredBuffer<int4>, and a stride
    // that does not match the declaration reads the wrong entries silently.
    desc.StructureByteStride = 16;
    D3D11_SUBRESOURCE_DATA initial{};
    initial.pSysMem = taps.data();
    if (failed(device_->CreateBuffer(&desc, &initial, buffer.GetAddressOf()),
               "CreateBuffer(axis map)")) {
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
    viewDesc.Format = DXGI_FORMAT_UNKNOWN;
    viewDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    viewDesc.Buffer.NumElements = static_cast<UINT>(targetExtent);
    if (failed(device_->CreateShaderResourceView(buffer.Get(), &viewDesc, view.GetAddressOf()),
               "CreateShaderResourceView(axis map)")) {
        return false;
    }
    return true;
}

bool GpuAlphaPacker::uploadPixels(const uint8_t *bgra,
                                  int width,
                                  int height,
                                  std::size_t stride) {
    (void)width;
    (void)height;
    // The row pitch is the SOURCE stride, not width * 4: a captured frame is not
    // obliged to be tightly packed, and fuseToPackedNv12 honours the stride it is
    // handed, so this pass must too. UpdateSubresource returns void - a copy into
    // a DEFAULT-usage buffer has no failure to report beyond device removal,
    // which the readback Map would report anyway.
    context_->UpdateSubresource(sourceBuffer_.Get(), 0, nullptr, bgra,
                                static_cast<UINT>(stride), 0);
    return true;
}

std::size_t GpuAlphaPacker::textureRowPitch(ID3D11Texture2D *source) {
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    if (!acceptsSourceTextureFormat(desc.Format)) {
        spdlog::warn("[GpuAlphaPacker] source texture format {} is not a 32-bit RGBA/BGRA order",
                     static_cast<unsigned>(desc.Format));
        return 0;
    }
    // A staging copy of a DEFAULT-usage texture keeps the resource's own row
    // pitch, which for a tightly packed BGRA surface is four bytes per texel.
    // This is the pitch Map will report; uploadTexture asserts nothing here, it
    // just uploads with whatever pitch the mapping reports.
    return static_cast<std::size_t>(desc.Width) * 4u;
}

bool GpuAlphaPacker::uploadTexture(ID3D11Texture2D *source, int width, int height) {
    // A texture on our own device is read back through a staging copy and then
    // uploaded as bytes. The staging texture is the one place this class crosses
    // to the CPU for input, and the texture overload is not the default path:
    // the encode loop hands pixels, and only a future WGC capture point hands a
    // texture.
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    if (desc.Width != static_cast<UINT>(width) || desc.Height != static_cast<UINT>(height)) {
        spdlog::warn("[GpuAlphaPacker] source texture is {}x{}, expected {}x{}", desc.Width,
                     desc.Height, width, height);
        return false;
    }

    D3D11_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (failed(device_->CreateTexture2D(&stagingDesc, nullptr, staging.GetAddressOf()),
               "CreateTexture2D(texture staging)")) {
        return false;
    }
    context_->CopyResource(staging.Get(), source);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (failed(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map(source)")) {
        return false;
    }
    // Uploaded with the staging pitch as the row stride, so the shader reads the
    // rows from the same layout the mapping reported. A format-28 source's rows
    // are RGBA and the byte-path shader reads the source buffer's words as
    // B,G,R,A, so that order is changed here - the one crossing into host bytes
    // where the resource's format is still known.
    const void *sourceRows = mapped.pData;
    if (sourceTextureIsRgba(desc.Format)) {
        const std::size_t pitch = static_cast<std::size_t>(mapped.RowPitch);
        uploadScratch_.resize(pitch * static_cast<std::size_t>(height));
        for (int y = 0; y < height; ++y) {
            copyRgbaRowAsBgra(static_cast<const uint8_t *>(mapped.pData) +
                                  static_cast<std::size_t>(y) * pitch,
                              uploadScratch_.data() + static_cast<std::size_t>(y) * pitch, pitch);
        }
        sourceRows = uploadScratch_.data();
    }
    context_->UpdateSubresource(sourceBuffer_.Get(), 0, nullptr, sourceRows,
                                mapped.RowPitch, 0);
    context_->Unmap(staging.Get(), 0);
    return true;
}

bool GpuAlphaPacker::createResidentView(ID3D11Texture2D *source) {
    activeResidentView_ = nullptr;
    if (source == nullptr) {
        return false;
    }
    for (const CachedSourceView &entry : residentViewCache_) {
        if (entry.texture.Get() == source) {
            activeResidentView_ = entry.view.Get();
            return true;
        }
    }
    // A null descriptor takes the resource's own format, which is what makes the
    // sample's .rgb the logical colour whichever of the accepted 32-bit orders the
    // producer wrote. No format is guessed here.
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    if (failed(device_->CreateShaderResourceView(source, nullptr, view.GetAddressOf()),
               "CreateShaderResourceView(resident)")) {
        return false;
    }
    ++residentViewCreations_;
    if (residentViewCache_.size() >= kMaxCachedSourceViews) {
        residentViewCache_.erase(residentViewCache_.begin());
    }
    activeResidentView_ = view.Get();
    residentViewCache_.push_back({source, std::move(view)});
    return true;
}

bool GpuAlphaPacker::createNv12ResidentViews(ID3D11Texture2D *source) {
    activeNv12LumaView_ = nullptr;
    activeNv12ChromaView_ = nullptr;
    if (!source) {
        return false;
    }
    for (const CachedNv12Views &entry : nv12ViewCache_) {
        if (entry.texture.Get() == source) {
            activeNv12LumaView_ = entry.luma.Get();
            activeNv12ChromaView_ = entry.chroma.Get();
            return true;
        }
    }
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_NV12) {
        spdlog::warn("[GpuAlphaPacker] NV12 scaler expects DXGI_FORMAT_NV12, got {}",
                     static_cast<unsigned>(desc.Format));
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC lumaDesc{};
    lumaDesc.Format = DXGI_FORMAT_R8_UINT;
    lumaDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    lumaDesc.Texture2D.MipLevels = 1;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> lumaView;
    if (failed(device_->CreateShaderResourceView(source, &lumaDesc, lumaView.GetAddressOf()),
               "CreateShaderResourceView(nv12 luma)")) {
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC chromaDesc{};
    chromaDesc.Format = DXGI_FORMAT_R8G8_UINT;
    chromaDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    chromaDesc.Texture2D.MipLevels = 1;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> chromaView;
    if (failed(device_->CreateShaderResourceView(source, &chromaDesc, chromaView.GetAddressOf()),
               "CreateShaderResourceView(nv12 chroma)")) {
        return false;
    }
    residentViewCreations_ += 2;
    if (nv12ViewCache_.size() >= kMaxCachedSourceViews) {
        nv12ViewCache_.erase(nv12ViewCache_.begin());
    }
    activeNv12LumaView_ = lumaView.Get();
    activeNv12ChromaView_ = chromaView.Get();
    nv12ViewCache_.push_back({source, std::move(lumaView), std::move(chromaView)});
    return true;
}

bool GpuAlphaPacker::dispatchPacking(AlphaAssociation association,
                                     bool sampleSourceTexture,
                                     DispatchMode mode) {
    const bool isIdentity = sourceWidth_ == outputBaseWidth_ &&
        sourceHeight_ == outputBaseHeight_ && fitX_ == 0 && fitY_ == 0 &&
        fitW_ == outputBaseWidth_ && fitH_ == outputBaseHeight_;
    PackConstants pack{};
    pack.baseWidth = outputBaseWidth_;
    pack.baseHeight = outputBaseHeight_;
    pack.srcStride = static_cast<int>(sourceStride_);
    pack.association = association == AlphaAssociation::Premultiplied ? 1 : 0;
    pack.packedWidth = outputWidth_;
    pack.yRows = outputBaseHeight_;
    pack.uvRows = outputHeight_ - outputBaseHeight_;
    pack.uvRowBase = outputBaseHeight_;
    pack.uvBytes = outputWidth_ * pack.uvRows;
    pack.fitX = fitX_;
    pack.fitY = fitY_;
    pack.fitW = fitW_;
    pack.fitH = fitH_;
    pack.cFitX = cFitX_;
    pack.cFitY = cFitY_;
    pack.cFitW = cFitW_;
    pack.cFitH = cFitH_;
    pack.maskOpaqueCeiling = maskOpaqueCeiling_.load(std::memory_order_relaxed);
    pack.isIdentity = isIdentity ? 1 : 0;

    if (!constantsValid_ ||
        std::memcmp(&pack, lastConstantsBytes_.data(), sizeof(pack)) != 0) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            spdlog::warn("[GpuAlphaPacker] could not map the constant buffer; refusing the pack");
            return false;
        }
        std::memcpy(mapped.pData, &pack, sizeof(pack));
        context_->Unmap(constants_.Get(), 0);
        std::memcpy(lastConstantsBytes_.data(), &pack, sizeof(pack));
        constantsValid_ = true;
        ++constantBufferUploads_;
    }

    const bool evenOutput = (outputBaseWidth_ & 1) == 0 && (outputBaseHeight_ & 1) == 0;
    const bool useQuad = mode == DispatchMode::OpaqueBgra ||
        (mode == DispatchMode::PackedSbs && evenOutput);

    ID3D11ComputeShader *activeShader = nullptr;
    if (mode == DispatchMode::ScaleNv12) {
        activeShader = nv12ScaleShader_.Get();
    } else if (mode == DispatchMode::OpaqueBgra) {
        activeShader = sampleSourceTexture ? opaqueTextureShader_.Get() : opaqueByteShader_.Get();
    } else if (useQuad) {
        activeShader = sampleSourceTexture ? quadTextureShader_.Get() : quadByteShader_.Get();
    } else {
        activeShader = sampleSourceTexture ? textureShader_.Get() : shader_.Get();
    }

    ID3D11UnorderedAccessView *uavs[] = {activeLumaView(), activeChromaView()};
    ID3D11Buffer *buffers[] = {constants_.Get()};
    context_->CSSetShader(activeShader, nullptr, 0);
    if (mode == DispatchMode::ScaleNv12) {
        ID3D11ShaderResourceView *views[] = {
            activeNv12LumaView_, xAxisView_.Get(), yAxisView_.Get(),
            activeNv12ChromaView_, cxAxisView_.Get(), cyAxisView_.Get()};
        context_->CSSetShaderResources(0, 6, views);
    } else {
        ID3D11ShaderResourceView *views[] = {
            sampleSourceTexture ? activeResidentView_ : sourceView_.Get(), xAxisView_.Get(),
            yAxisView_.Get()};
        context_->CSSetShaderResources(0, 3, views);
    }
    context_->CSSetConstantBuffers(0, 1, buffers);
    context_->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);

    if (mode != DispatchMode::ScaleNv12 && !useQuad) {
        union {
            unsigned int words[4];
            uint8_t bytes[16];
        } clear{};
        clear.bytes[0] = 128;
        clear.bytes[1] = 128;
        clear.bytes[2] = 128;
        clear.bytes[3] = 128;
        context_->ClearUnorderedAccessViewUint(uavs[0], clear.words);
        context_->ClearUnorderedAccessViewUint(uavs[1], clear.words);
    }

    UINT groupsX = 1;
    UINT groupsY = 1;
    if (mode == DispatchMode::ScaleNv12) {
        groupsX = (static_cast<UINT>(outputWidth_) + 31u) / 32u;
        groupsY = (static_cast<UINT>(outputHeight_) + 3u) / 4u;
    } else if (useQuad) {
        groupsX = (static_cast<UINT>(outputBaseWidth_ / 2) + kGpuPackerGroupX - 1u) /
                  kGpuPackerGroupX;
        groupsY = (static_cast<UINT>(outputBaseHeight_ / 2) + kGpuPackerGroupY - 1u) /
                  kGpuPackerGroupY;
    } else {
        groupsX = (static_cast<UINT>(outputWidth_) + kGpuPackerGroupX - 1u) / kGpuPackerGroupX;
        groupsY = (static_cast<UINT>(outputHeight_) + kGpuPackerGroupY - 1u) / kGpuPackerGroupY;
    }
    context_->Dispatch(groupsX, groupsY, 1);

    ID3D11ShaderResourceView *nullSrvs[6] = {};
    ID3D11UnorderedAccessView *nullUavs[2] = {};
    context_->CSSetShaderResources(0, 6, nullSrvs);
    context_->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
    return true;
}

// The staging target the two host-bytes readers map. Created on first use and
// never for a pure hand-off run, which is the whole point of it being here rather
// than in ensureOutputFor: a zero-copy frame has no bytes to read.
namespace {
Microsoft::WRL::ComPtr<ID3D11Texture2D> createReadbackStaging(ID3D11Device *device,
                                                              int width,
                                                              int resourceHeight) {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (device == nullptr || width <= 0 || resourceHeight <= 0) {
        return staging;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(resourceHeight);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, staging.GetAddressOf()))) {
        staging.Reset();
    }
    return staging;
}
}  // namespace

bool GpuAlphaPacker::readbackOutput() {
    if (!stagingTexture_) {
        const int resourceWidth = outputWidth_ + (outputWidth_ & 1);
        stagingTexture_ = createReadbackStaging(device_.Get(), resourceWidth, resourceHeight_);
        if (!stagingTexture_) {
            spdlog::warn("[GpuAlphaPacker] could not create the readback staging texture");
            return false;
        }
    }
    context_->CopyResource(stagingTexture_.Get(), activeOutputTexture());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (failed(context_->Map(stagingTexture_.Get(), 0, D3D11_MAP_READ, 0, &mapped),
               "Map(staging)")) {
        return false;
    }
    // A mapped NV12 resource holds luma then chroma, both RowPitch-strided.
    // RowPitch is NOT 2W: D3D11 aligns it (measured 128 -> 128, 130 -> 256,
    // 1300 -> 1408), so the copy drops padding row by row and the chroma plane
    // begins at resourceHeight_ rows of RowPitch. The resource may carry one extra
    // luma and chroma row for an odd packed height; those are not part of the
    // frame. The frame has outputBaseHeight_ luma rows and half as many chroma
    // rows, each 2W bytes.
    const std::size_t rowBytes = static_cast<std::size_t>(outputWidth_);
    const std::size_t pitch = static_cast<std::size_t>(mapped.RowPitch);
    resourceRowPitch_ = mapped.RowPitch;
    const uint8_t *rows = static_cast<const uint8_t *>(mapped.pData);
    // The frame's own row counts: H luma rows and H/2 chroma rows, each `2W`
    // bytes, where H is the OUTPUT base height - not the source's. Those two are
    // equal on every identity path, which is why the source's height read as the
    // frame's here until the fused scale made them differ: with a 240-row source
    // and a 256-row output the luma copy stopped 16 rows early and the whole
    // chroma plane landed 16 rows up, which is the scrambling this gate caught.
    // The resource may carry one extra luma row and one extra chroma row when the
    // packed height is odd (an NV12 resource needs both dimensions even); those
    // are not part of the frame and are dropped here.
    const int lumaRows = outputBaseHeight_;
    const int chromaRows = outputBaseHeight_ / 2;
    const std::size_t frameRows =
        static_cast<std::size_t>(outputWidth_) * static_cast<std::size_t>(outputHeight_);
    const std::size_t neededStagingBytes = std::max(packedBytes_, frameRows);
    if (stagingBytes_.size() != neededStagingBytes) {
        stagingBytes_.resize(neededStagingBytes);
    }
    if (stagingFrame_.size() != packedBytes_) {
        stagingFrame_.resize(packedBytes_);
    }
    for (int y = 0; y < lumaRows; ++y) {
        std::memcpy(stagingBytes_.data() + static_cast<std::size_t>(y) * rowBytes,
                    rows + static_cast<std::size_t>(y) * pitch, rowBytes);
    }
    for (int y = 0; y < chromaRows; ++y) {
        // The chroma plane begins at the resource's luma plane, which is
        // `resourceHeight_` rows of RowPitch - NOT of the frame's row pitch.
        const std::size_t sourceRow =
            static_cast<std::size_t>(resourceHeight_) + static_cast<std::size_t>(y);
        const std::size_t destRow =
            static_cast<std::size_t>(lumaRows) + static_cast<std::size_t>(y);
        std::memcpy(stagingBytes_.data() + destRow * rowBytes, rows + sourceRow * pitch, rowBytes);
    }
    context_->Unmap(stagingTexture_.Get(), 0);
    // The frame's own layout is the luma plane and then H/2 chroma rows, each
    // `2W` bytes. An odd packed height carries up to one packed row more than
    // that, and fuseToPackedNv12 pre-fills its whole output with 128, so the
    // bytes with no frame row behind them stay at the fill rather than at a
    // stale or zero value.
    std::fill(stagingBytes_.begin() +
                  static_cast<std::ptrdiff_t>(rowBytes * static_cast<std::size_t>(outputHeight_)),
              stagingBytes_.end(),
              static_cast<uint8_t>(128));
    // The caller gets the FRAME, not the resource: an odd packed height rounds
    // the resource up by one luma row and one chroma row, and neither belongs to
    // the packed frame the kernel produces.
    stagingFrame_.assign(stagingBytes_.begin(),
                         stagingBytes_.begin() + static_cast<std::ptrdiff_t>(packedBytes_));
    lastBytesOut_ = stagingFrame_.size();
    return true;
}

// Maps the output resource a second time and returns the FRAME's bytes from it,
// by independent addressing over the resource's own pitch. Deliberately not
// `readbackOutput`: the point is to check the surface without reusing the code
// whose correctness is in question. A consumer holding the texture would walk it
// this way.
std::vector<uint8_t> GpuAlphaPacker::mapResourceForVerification() {
    std::vector<uint8_t> out;
    if (!ready_ || !outputTexture_ || outputWidth_ <= 0) {
        return out;
    }
    if (!stagingTexture_) {
        const int resourceWidth = outputWidth_ + (outputWidth_ & 1);
        stagingTexture_ = createReadbackStaging(device_.Get(), resourceWidth, resourceHeight_);
        if (!stagingTexture_) {
            spdlog::warn("[GpuAlphaPacker] could not create the verification staging texture");
            return out;
        }
    }
    // Same shared context as the pack: a verification copy must not interleave
    // with the capture thread's receive either.
    std::lock_guard<std::mutex> contextLock(contextMutex_);
    context_->CopyResource(stagingTexture_.Get(), activeOutputTexture());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(stagingTexture_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        spdlog::warn("[GpuAlphaPacker] verification mapping of the output resource failed");
        return out;
    }
    const std::size_t rowBytes = static_cast<std::size_t>(outputWidth_);
    const std::size_t pitch = static_cast<std::size_t>(mapped.RowPitch);
    resourceRowPitch_ = mapped.RowPitch;
    const uint8_t *rows = static_cast<const uint8_t *>(mapped.pData);
    // The frame's extent: H luma rows and H/2 chroma rows, each 2W bytes, where H
    // is the OUTPUT base height - the source's only coincides on identity paths,
    // and reading it here is the same defect readbackOutput had. The chroma plane
    // starts at the RESOURCE's luma extent, which is the resource height times the
    // pitch - not H times 2W.
    const int lumaRows = outputBaseHeight_;
    const int chromaRows = outputBaseHeight_ / 2;
    const std::size_t frameBytes = static_cast<std::size_t>(lumaRows + chromaRows) * rowBytes;
    out.assign(frameBytes, 0);
    for (int y = 0; y < lumaRows; ++y) {
        std::memcpy(out.data() + static_cast<std::size_t>(y) * rowBytes,
                    rows + static_cast<std::size_t>(y) * pitch, rowBytes);
    }
    for (int y = 0; y < chromaRows; ++y) {
        const std::size_t sourceRow =
            static_cast<std::size_t>(resourceHeight_) + static_cast<std::size_t>(y);
        const std::size_t destRow =
            static_cast<std::size_t>(lumaRows) + static_cast<std::size_t>(y);
        std::memcpy(out.data() + destRow * rowBytes, rows + sourceRow * pitch, rowBytes);
    }
    context_->Unmap(stagingTexture_.Get(), 0);
    return out;
}

void GpuAlphaPacker::resolvePreviousGpuPhase() {
    lastDispatchUs_ = 0;
    lastGpuSampleResolved_ = false;
    if (timingRingSlot_ < 0) {
        // Nothing has been issued yet, so there is no previous interval and no
        // sample is owed. Not counted as skipped: the accounting is that every
        // pack AFTER the first resolves one sample or skips one.
        return;
    }
    const TimingTriple &previous = timingRing_[static_cast<std::size_t>(timingRingSlot_)];
    // D3D11_ASYNC_GETDATA_DONOTFLUSH, never flags 0. The previous interval has had
    // a whole frame's readback - a CopyResource and a blocking Map - submitted
    // over it, so the GPU has executed past its End and the read either reports
    // now or the sample is lost. A flags-0 read would not be faster anyway
    // (measured: it returns S_FALSE rather than blocking, 0.006 ms worst) and on a
    // driver that does honour the documented blocking behaviour it would put the
    // GPU's remaining latency into the frame path for a diagnostic.
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
    const HRESULT hr =
        context_->GetData(previous.disjoint.Get(), &disjoint, sizeof(disjoint),
                          D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr != S_OK || disjoint.Disjoint || disjoint.Frequency == 0) {
        // Three distinct causes, one honest outcome: the interval had not
        // reported, the clock changed inside it so the tick difference is
        // meaningless, or the device reports frequency 0 and cannot be timed at
        // all. Either way the phase is NOT MEASURED and dispatchUs stays 0, and
        // the sample is counted so a reader sees coverage rather than a number
        // that looks small.
        ++skippedGpuSamples_;
        return;
    }
    UINT64 begin = 0;
    UINT64 end = 0;
    if (context_->GetData(previous.begin.Get(), &begin, sizeof(begin),
                          D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
        context_->GetData(previous.end.Get(), &end, sizeof(end),
                          D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
        ++skippedGpuSamples_;
        return;
    }
    // The same conversion the timing gate exercises directly, so the MEASURED
    // branch is covered by an assertion rather than only by the unavailable one.
    int64_t microseconds = 0;
    if (!ticksToMicroseconds(begin, end, disjoint.Frequency, disjoint.Disjoint, microseconds)) {
        ++skippedGpuSamples_;
        return;
    }
    lastDispatchUs_ = microseconds;
    lastGpuSampleResolved_ = true;
    ++resolvedGpuSamples_;
}

void GpuAlphaPacker::openGpuPhaseInterval() {
    timingRingSlot_ = (timingRingSlot_ + 1) % kTimingRingSlots;
    const TimingTriple &triple = timingRing_[static_cast<std::size_t>(timingRingSlot_)];
    context_->Begin(triple.disjoint.Get());
    context_->End(triple.begin.Get());
}

void GpuAlphaPacker::closeGpuPhaseInterval() {
    const TimingTriple &triple = timingRing_[static_cast<std::size_t>(timingRingSlot_)];
    context_->End(triple.end.Get());
    // The DISJOINT interval is closed, and that is the whole point of this
    // function existing separately. Without this End the interval is still open
    // when it is read, and D3D11 answers every read of it with
    // DXGI_ERROR_INVALID_CALL (0x887a0001) - measured, and permanently: supplying
    // the missing End afterwards does not make that query report again. That is
    // what the previous frame path did, and it is why the sampling path could
    // never have produced a number however it read the query.
    context_->End(triple.disjoint.Get());
}

bool GpuAlphaPacker::packPixels(const uint8_t *bgra,
                                std::size_t srcSize,
                                int width,
                                int height,
                                std::size_t srcStride,
                                ID3D11Texture2D *sourceTexture,
                                AlphaAssociation association,
                                std::vector<uint8_t> *nv12Out,
                                int scaleToBaseWidth,
                                int scaleToBaseHeight,
                                bool sampleSourceTexture,
                                DispatchMode mode) {
    lastUploadUs_ = 0;
    lastDispatchUs_ = 0;
    lastReadbackUs_ = 0;
    lastBytesOut_ = 0;
    lastPackTextureOnly_ = false;
    lastGpuSampleResolved_ = false;

    if (!ready_) {
        return false;
    }
    struct PackStepGuard {
        std::atomic<uint8_t> &step;
        ~PackStepGuard() {
            step.store(static_cast<uint8_t>(PackStep::Idle), std::memory_order_release);
        }
    } stepGuard{activePackStep_};
    const auto setPackStep = [this](PackStep step) {
        activePackStep_.store(static_cast<uint8_t>(step), std::memory_order_release);
    };
    setPackStep(PackStep::WaitContextMutex);
    std::lock_guard<std::mutex> contextLock(contextMutex_);
    setPackStep(PackStep::EnsureOutput);
    if (mode == DispatchMode::ScaleNv12) {
        if (sourceTexture == nullptr || width <= 0 || height <= 0) {
            return false;
        }
        sampleSourceTexture = true;
    } else if (sourceTexture == nullptr) {
        if (!detail::isReadableBgraBuffer(bgra, srcSize, width, height, srcStride)) {
            return false;
        }
    }
    if (width > (1 << 23) || height > (1 << 23)) {
        return false;
    }
    if (sourceTexture != nullptr) {
        D3D11_TEXTURE2D_DESC sourceDesc{};
        sourceTexture->GetDesc(&sourceDesc);
        // The caller's width/height are the sample extent the axis maps were
        // built from. A texture smaller than that would read clamped samples and
        // still report success, so refuse it here instead.
        if (sourceDesc.Width < static_cast<UINT>(width) ||
            sourceDesc.Height < static_cast<UINT>(height)) {
            spdlog::warn("[GpuAlphaPacker] source texture is {}x{}, smaller than the declared {}x{}; "
                         "refusing the pack",
                         sourceDesc.Width,
                         sourceDesc.Height,
                         width,
                         height);
            return false;
        }
        if (sampleSourceTexture && mode != DispatchMode::ScaleNv12 &&
            !acceptsSourceTextureFormat(sourceDesc.Format)) {
            spdlog::warn("[GpuAlphaPacker] source texture format {} is not a 32-bit RGBA/BGRA order; "
                         "refusing the pack",
                         static_cast<unsigned>(sourceDesc.Format));
            return false;
        }
    }
    const int outputBaseWidth = scaleToBaseWidth > 0 ? scaleToBaseWidth : width;
    const int outputBaseHeight = scaleToBaseHeight > 0 ? scaleToBaseHeight : height;
    if (outputBaseWidth > (1 << 23) || outputBaseHeight > (1 << 23)) {
        return false;
    }
    if (mode != DispatchMode::PackedSbs &&
        ((outputBaseWidth & 1) != 0 || (outputBaseHeight & 1) != 0)) {
        // The opaque and NV12-scale paths are held to convertBGRAtoNV12's bytes,
        // and that reference only ever writes complete 2x2 chroma blocks; DXGI
        // NV12 also wants even dimensions. Refuse the odd case rather than emit
        // a frame no CPU reference defines.
        spdlog::warn("[GpuAlphaPacker] NV12 output must be even, got {}x{}; refusing the pack",
                     outputBaseWidth,
                     outputBaseHeight);
        return false;
    }

    const int64_t uploadStart = steadyNowUs();
    std::size_t bufferStride = 0;
    if (mode == DispatchMode::ScaleNv12) {
        bufferStride = 0;
    } else if (sourceTexture != nullptr) {
        bufferStride = textureRowPitch(sourceTexture);
        if (bufferStride == 0) {
            return false;
        }
    } else {
        bufferStride = srcStride;
    }
    const bool needSourceBuffer = !sampleSourceTexture;
    if (!ensureOutputFor(width, height, bufferStride, outputBaseWidth, outputBaseHeight, mode,
                         needSourceBuffer)) {
        return false;
    }
    if (nv12Out != nullptr) {
        if (!ensureByteOutputTarget()) {
            return false;
        }
        activeOutputSlot_ = kBytePackSlot;
    } else {
        activeOutputSlot_ = (activeOutputSlot_ == 1) ? 0 : 1;
    }
    const bool timing = timingQueriesReady_;
    if (mode == DispatchMode::ScaleNv12) {
        setPackStep(PackStep::ResidentView);
        if (!createNv12ResidentViews(sourceTexture)) {
            return false;
        }
    } else if (sampleSourceTexture) {
        setPackStep(PackStep::ResidentView);
        if (!createResidentView(sourceTexture)) {
            return false;
        }
    } else if (sourceTexture != nullptr) {
        setPackStep(PackStep::Upload);
        if (!uploadTexture(sourceTexture, width, height)) {
            return false;
        }
    } else {
        setPackStep(PackStep::Upload);
        if (!uploadPixels(bgra, width, height, srcStride)) {
            return false;
        }
    }
    lastUploadUs_ = steadyNowUs() - uploadStart;

    if (timing) {
        setPackStep(PackStep::TimingQuery);
        resolvePreviousGpuPhase();
        openGpuPhaseInterval();
    }
    setPackStep(PackStep::Dispatch);
    const bool dispatched = dispatchPacking(association, sampleSourceTexture, mode);
    if (timing) {
        setPackStep(PackStep::TimingQuery);
        closeGpuPhaseInterval();
    }
    if (!dispatched) {
        return false;
    }
    if (nv12Out == nullptr) {
        // Flush so the compute dispatch is queued on the GPU before the MFT reads
        // activeOutputTexture() via IMFDXGIDeviceManager on another submission.
        setPackStep(PackStep::Flush);
        context_->Flush();
        lastBytesOut_ = packedBytes_;
        lastPackTextureOnly_ = true;
        return true;
    }
    setPackStep(PackStep::ReadbackMap);
    const int64_t readbackStart = steadyNowUs();
    if (!readbackOutput()) {
        return false;
    }
    lastReadbackUs_ = steadyNowUs() - readbackStart;

    *nv12Out = stagingFrame_;
    return true;
}

bool GpuAlphaPacker::packToNv12(const CapturedFrame &frame,
                                AlphaAssociation association,
                                std::vector<uint8_t> &nv12Out) {
    return packPixels(frame.data.empty() ? nullptr : frame.data.data(),
                      frame.data.size(),
                      frame.width,
                      frame.height,
                      static_cast<std::size_t>(frame.stride),
                      nullptr,
                      association,
                      &nv12Out,
                      0,
                      0);
}

bool GpuAlphaPacker::packScaledToNv12(const CapturedFrame &frame,
                                      int dstBaseWidth,
                                      int dstBaseHeight,
                                      AlphaAssociation association,
                                      std::vector<uint8_t> &nv12Out) {
    if (dstBaseWidth <= 0 || dstBaseHeight <= 0) {
        return false;
    }
    return packPixels(frame.data.empty() ? nullptr : frame.data.data(),
                      frame.data.size(),
                      frame.width,
                      frame.height,
                      static_cast<std::size_t>(frame.stride),
                      nullptr,
                      association,
                      &nv12Out,
                      dstBaseWidth,
                      dstBaseHeight);
}

bool GpuAlphaPacker::packToNv12(ID3D11Texture2D *source,
                                int width,
                                int height,
                                AlphaAssociation association,
                                std::vector<uint8_t> &nv12Out) {
    if (source == nullptr) {
        return false;
    }
    return packPixels(nullptr, 0, width, height, 0, source, association, &nv12Out, 0, 0);
}

bool GpuAlphaPacker::packScaledToNv12(ID3D11Texture2D *source,
                                      int sourceWidth,
                                      int sourceHeight,
                                      int dstBaseWidth,
                                      int dstBaseHeight,
                                      AlphaAssociation association,
                                      std::vector<uint8_t> &nv12Out) {
    if (source == nullptr || sourceWidth <= 0 || sourceHeight <= 0 || dstBaseWidth <= 0 ||
        dstBaseHeight <= 0) {
        return false;
    }
    return packPixels(nullptr, 0, sourceWidth, sourceHeight, 0, source, association, &nv12Out,
                      dstBaseWidth, dstBaseHeight, /*sampleSourceTexture=*/true);
}

// The zero-copy hand-off: the same dispatch, the same arithmetic, the same axis
// maps - and then nothing. No staging copy, no Map, no host bytes. The surface
// the dispatch wrote IS the frame, which is what an in-process Media Foundation
// encoder consumes directly as a DXGI surface buffer.
bool GpuAlphaPacker::packToPackedTexture(const CapturedFrame &frame,
                                        int dstBaseWidth,
                                        int dstBaseHeight,
                                        AlphaAssociation association) {
    return packPixels(frame.data.empty() ? nullptr : frame.data.data(),
                      frame.data.size(),
                      frame.width,
                      frame.height,
                      static_cast<std::size_t>(frame.stride),
                      nullptr,
                      association,
                      nullptr,
                      dstBaseWidth,
                      dstBaseHeight);
}

bool GpuAlphaPacker::packToPackedTexture(ID3D11Texture2D *source,
                                         int sourceWidth,
                                         int sourceHeight,
                                         int dstBaseWidth,
                                         int dstBaseHeight,
                                         AlphaAssociation association) {
    if (source == nullptr || sourceWidth <= 0 || sourceHeight <= 0) {
        return false;
    }
    return packPixels(nullptr, 0, sourceWidth, sourceHeight, 0, source, association, nullptr,
                      dstBaseWidth, dstBaseHeight, /*sampleSourceTexture=*/true,
                      DispatchMode::PackedSbs);
}

bool GpuAlphaPacker::convertOpaqueToNv12Texture(ID3D11Texture2D *source,
                                                int sourceWidth,
                                                int sourceHeight,
                                                int dstWidth,
                                                int dstHeight) {
    if (source == nullptr || sourceWidth <= 0 || sourceHeight <= 0) {
        return false;
    }
    return packPixels(nullptr, 0, sourceWidth, sourceHeight, 0, source, AlphaAssociation::Straight,
                      nullptr, dstWidth, dstHeight, /*sampleSourceTexture=*/true,
                      DispatchMode::OpaqueBgra);
}

bool GpuAlphaPacker::convertOpaqueToNv12(ID3D11Texture2D *source,
                                         int sourceWidth,
                                         int sourceHeight,
                                         int dstWidth,
                                         int dstHeight,
                                         std::vector<uint8_t> &nv12Out) {
    if (source == nullptr || sourceWidth <= 0 || sourceHeight <= 0) {
        return false;
    }
    return packPixels(nullptr, 0, sourceWidth, sourceHeight, 0, source, AlphaAssociation::Straight,
                      &nv12Out, dstWidth, dstHeight, /*sampleSourceTexture=*/true,
                      DispatchMode::OpaqueBgra);
}

bool GpuAlphaPacker::convertOpaqueToNv12(const CapturedFrame &frame,
                                         int dstWidth,
                                         int dstHeight,
                                         std::vector<uint8_t> &nv12Out) {
    return packPixels(frame.data.empty() ? nullptr : frame.data.data(),
                      frame.data.size(),
                      frame.width,
                      frame.height,
                      static_cast<std::size_t>(frame.stride),
                      nullptr,
                      AlphaAssociation::Straight,
                      &nv12Out,
                      dstWidth,
                      dstHeight,
                      /*sampleSourceTexture=*/false,
                      DispatchMode::OpaqueBgra);
}

bool GpuAlphaPacker::scaleNv12ToTexture(ID3D11Texture2D *source,
                                        int sourceWidth,
                                        int sourceHeight,
                                        int dstWidth,
                                        int dstHeight) {
    if (source == nullptr || sourceWidth <= 0 || sourceHeight <= 0) {
        return false;
    }
    return packPixels(nullptr, 0, sourceWidth, sourceHeight, 0, source, AlphaAssociation::Straight,
                      nullptr, dstWidth, dstHeight, /*sampleSourceTexture=*/true,
                      DispatchMode::ScaleNv12);
}

bool GpuAlphaPacker::scaleNv12ToHost(ID3D11Texture2D *source,
                                     int sourceWidth,
                                     int sourceHeight,
                                     int dstWidth,
                                     int dstHeight,
                                     std::vector<uint8_t> &nv12Out) {
    if (source == nullptr || sourceWidth <= 0 || sourceHeight <= 0) {
        return false;
    }
    return packPixels(nullptr, 0, sourceWidth, sourceHeight, 0, source, AlphaAssociation::Straight,
                      &nv12Out, dstWidth, dstHeight, /*sampleSourceTexture=*/true,
                      DispatchMode::ScaleNv12);
}

void GpuAlphaPacker::ensureMultithreadProtected() {
    if (!ready_ || !device_) {
        return;
    }
    std::lock_guard<std::mutex> lock(contextMutex_);
    if (multithreadProtected_) {
        return;
    }
    Microsoft::WRL::ComPtr<ID3D11Multithread> multithread;
    if (SUCCEEDED(device_.As(&multithread)) && multithread) {
        multithread->SetMultithreadProtected(TRUE);
        multithreadProtected_ = true;
    }
}

ID3D11Texture2D *GpuAlphaPacker::outputTexture() const { return activeOutputTexture(); }

bool GpuAlphaPacker::readbackBgra(ID3D11Texture2D *source,
                                  int width,
                                  int height,
                                  std::vector<uint8_t> &bgraOut) {
    if (!ready_ || source == nullptr || width <= 0 || height <= 0) {
        return false;
    }
    // The same row pitch the byte path would use for this texture, so a format
    // this class will not read as BGRA is refused here rather than copied.
    const std::size_t stride = textureRowPitch(source);
    if (stride == 0) {
        return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    if (desc.Width < static_cast<UINT>(width) || desc.Height < static_cast<UINT>(height)) {
        spdlog::warn("[GpuAlphaPacker] readback texture is {}x{}, smaller than the frame {}x{}",
                     desc.Width, desc.Height, width, height);
        return false;
    }
    std::lock_guard<std::mutex> contextLock(contextMutex_);
    if (!readbackStagingTexture_ ||
        readbackStagingDesc_.Width != desc.Width ||
        readbackStagingDesc_.Height != desc.Height ||
        readbackStagingDesc_.Format != desc.Format) {
        D3D11_TEXTURE2D_DESC stagingDesc = desc;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.BindFlags = 0;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        stagingDesc.MiscFlags = 0;
        readbackStagingTexture_.Reset();
        if (failed(device_->CreateTexture2D(&stagingDesc, nullptr, readbackStagingTexture_.GetAddressOf()),
                   "CreateTexture2D(readback staging)")) {
            readbackStagingDesc_ = {};
            return false;
        }
        readbackStagingDesc_ = desc;
    }
    context_->CopyResource(readbackStagingTexture_.Get(), source);
    // shortcut: synchronous Map stalls the calling encode thread while holding contextMutex_, upgrade to an asynchronous staging ring or separate readback context if LQ latency under contention matters
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (failed(context_->Map(readbackStagingTexture_.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map(readback)")) {
        return false;
    }
    bgraOut.resize(stride * static_cast<std::size_t>(height));
    // Tight rows: the frame this feeds is one whose stride IS width * 4, so the
    // mapped pitch is dropped here rather than carried in the frame. A format-28
    // source's rows are RGBA and this vector is declared BGRA to its consumers, so
    // the same row is where that order is changed.
    const bool sourceIsRgba = sourceTextureIsRgba(desc.Format);
    for (int y = 0; y < height; ++y) {
        const uint8_t *sourceRow = static_cast<const uint8_t *>(mapped.pData) +
                                   static_cast<std::size_t>(y) * mapped.RowPitch;
        uint8_t *destinationRow = bgraOut.data() + static_cast<std::size_t>(y) * stride;
        if (sourceIsRgba) {
            copyRgbaRowAsBgra(sourceRow, destinationRow, stride);
        } else {
            std::memcpy(destinationRow, sourceRow, stride);
        }
    }
    context_->Unmap(readbackStagingTexture_.Get(), 0);
    return true;
}

}  // namespace versus::video

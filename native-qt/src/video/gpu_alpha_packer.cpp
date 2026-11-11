#include "versus/video/gpu_alpha_packer.h"

#include "versus/video/aspect_fit.h"

#include <spdlog/spdlog.h>

#include <d3d10.h>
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

// The compute shader.
//
// It reproduces Nv12Kernel's arithmetic term for term, because byte equality is
// the contract and the encoded bitrate depends on these bytes. Read it beside
// nv12_kernel.h:
//
//   * The packed frame is addressed as one flat 2W x H byte plane for luma and
//     one W x H/2 byte plane for interleaved chroma, exactly as
//     fuseToPackedNv12's yPlane/uvPlane pointers address it.
//   * Base column c lands at packed column c as the colour half and packed
//     column c + baseWidth as the mask half - the defect the kernel's parity
//     test caught first, so it is stated here in the same terms.
//   * The colour rules and the truncating un-premultiply are nv12_kernel_detail
//     ::packedPixel's, including A == 0 forced to black rather than divided.
//   * The chroma 2x2 box filter, its +2 rounding and the integer division are
//     the kernel's. That division truncates: use int, never float.
//   * Every luma and chroma value saturates exactly where the clamp in
//     convertBGRAtoNV12 saturates, which is why the arithmetic is 32-bit int.
//   * Unwritten positions take 128, which is the prefill fuseToPackedNv12
//     assigns and the encoder's own behaviour for a geometry it cannot cover.
//
// The source is read as raw BYTES rather than through a texture view on purpose.
// Loading a BGRA surface as a float4 puts the channels in the view's order, not
// the buffer's, and on the hardware this was measured on the red channel came
// back in .x while the byte in memory was blue - which silently swaps two of the
// BT.601 coefficients and produces output that is wrong by a small amount and
// looks plausible. A byte read has no channel order to get wrong.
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
    int pad0;
    int pad1;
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
    if (column < fitX || column >= fitX + fitW || row < fitY || row >= fitY + fitH) {
        return uint4(0u, 0u, 0u, 0u);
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
int3 packedColourOf(int column, int row) {
    const uint4 pixel = sourcePixel(column, row);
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
}

[numthreads(16, 8, 1)]
void PackNv12(uint3 id : SV_DispatchThreadID) {
    const int x = (int)id.x;
    const int y = (int)id.y;
    if (x >= packedWidth) {
        return;
    }

    if (y < yRows) {
        // Luma. The colour half reads base column x; the mask half reads base
        // column x - baseWidth.
        if (x < baseWidth) {
            const int3 colour = packedColourOf(x, y);
            // nv12_kernel_detail::lumaOf, including its coefficient order. The
            // kernel's clamp is kept even though the weighted sum of three bytes
            // cannot leave [16, 235]: a redundant clamp that matches the shipped
            // code costs nothing, and one that does not is a mismatch nobody
            // looks for.
            const int luma = ((66 * colour.z + 129 * colour.y + 25 * colour.x + 128) >> 8) + 16;
            lumaPlane[int2(x, y)] = (uint)clamp(luma, 0, 255);
        } else {
            // The mask half is R = G = B = alpha, so its luma is a function of
            // the alpha alone.
            const int alpha = (int)sourcePixel(x - baseWidth, y).w;
            const int luma = ((66 * alpha + 129 * alpha + 25 * alpha + 128) >> 8) + 16;
            lumaPlane[int2(x, y)] = (uint)clamp(luma, 0, 255);
        }
        return;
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
        // The kernel clamps the block's bottom row to the frame edge
        // (`std::min(y + 1, dstH - 1)`) and its right column to the packed
        // width, so the block at the colour/mask boundary reuses the last column
        // of one half rather than being skipped. Which half a sample is in is
        // decided PER SAMPLE: with an odd base width the boundary pair genuinely
        // spans both halves - its left column is the last colour pixel and its
        // right column is the first mask pixel, which is what the kernel's own
        // packedRow does.
        const int packedColumn0 = 2 * x;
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
                const int sampleAlpha = (int)sourcePixel(column - baseWidth, row).w;
                triple[i] = int3(sampleAlpha, sampleAlpha, sampleAlpha);
            }
        }
        const int b = (triple[0].x + triple[1].x + triple[2].x + triple[3].x + 2) / 4;
        const int g = (triple[0].y + triple[1].y + triple[2].y + triple[3].y + 2) / 4;
        const int r = (triple[0].z + triple[1].z + triple[2].z + triple[3].z + 2) / 4;
        const int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
        const int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
        chromaPlane[int2(x, chromaRow)] = uint2((uint)clamp(u, 0, 255), (uint)clamp(v, 0, 255));
    }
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
    int pad0;
    int pad1;
    int pad2;
};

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

}  // namespace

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

    HRESULT hr = D3D11CreateDevice(nullptr,
                                   D3D_DRIVER_TYPE_HARDWARE,
                                   nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   featureLevels,
                                   ARRAYSIZE(featureLevels),
                                   D3D11_SDK_VERSION,
                                   device_.ReleaseAndGetAddressOf(),
                                   &created,
                                   context_.ReleaseAndGetAddressOf());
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
    const auto compileShader = [&](const D3D_SHADER_MACRO *defines,
                                   Microsoft::WRL::ComPtr<ID3D11ComputeShader> &out) {
        Microsoft::WRL::ComPtr<ID3DBlob> bytecode;
        Microsoft::WRL::ComPtr<ID3DBlob> errors;
        const HRESULT hr = D3DCompile(kPackingShaderSource,
                                      std::strlen(kPackingShaderSource),
                                      "gpu_alpha_packer.hlsl",
                                      defines,
                                      nullptr,
                                      "PackNv12",
                                      "cs_5_0",
                                      0,
                                      0,
                                      bytecode.GetAddressOf(),
                                      errors.GetAddressOf());
        if (FAILED(hr)) {
            spdlog::error("[GpuAlphaPacker] shader compile failed hr=0x{:08x}: {}",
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
    if (!compileShader(nullptr, shader_) || !compileShader(textureDefines, textureShader_)) {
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

bool GpuAlphaPacker::ensureOutputFor(int sourceWidth,
                                     int sourceHeight,
                                     std::size_t sourceStride,
                                     int outputBaseWidth,
                                     int outputBaseHeight) {
    const int outputWidth = outputBaseWidth * 2;
    // An NV12 resource requires BOTH dimensions even. The debug layer states it
    // exactly: "The dimensions ... must be multiples of (Width: 2, Height: 2)",
    // and 130x37 fails outright with E_INVALIDARG. Since the packed height IS the
    // base height, an odd base height cannot be the resource height.
    //
    // Rounding up costs one luma row and one extra chroma row, and the BYTE-COUNT
    // consequence is worth stating plainly: the RESOURCE is then larger than the
    // FRAME. The encoder's expectation is the frame - `lastBytesOut()` stays
    // packedNv12Bytes(base) and the readback drops the extra rows - so a consumer
    // must not size a copy from the resource's own dimensions.
    // `outputResourceHeight()` is exposed for exactly that reason.
    const int resourceHeight = outputBaseHeight + (outputBaseHeight & 1);
    // Chroma is one interleaved row per complete 2x2 block of luma rows, and the
    // frame's own chroma plane is H/2 rows.
    const int outputHeight = outputBaseHeight + outputBaseHeight / 2;
    if (sourceWidth_ == sourceWidth && sourceHeight_ == sourceHeight &&
        sourceStride_ == sourceStride && outputBaseWidth_ == outputBaseWidth &&
        outputBaseHeight_ == outputBaseHeight && outputTexture_) {
        return true;
    }

    sourceBuffer_.Reset();
    sourceView_.Reset();
    xAxisBuffer_.Reset();
    yAxisBuffer_.Reset();
    xAxisView_.Reset();
    yAxisView_.Reset();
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
    sourceWidth_ = 0;
    sourceHeight_ = 0;
    outputBaseWidth_ = 0;
    outputBaseHeight_ = 0;

    // The source frame as a raw byte buffer: one BGRA pixel per four bytes at
    // sourceStride per row. Readable as bytes and never converted, so no channel
    // order is assumed anywhere in this pass.
    //
    // Sized from the STRIDE, not from width * 4: a caller may hand a frame whose
    // rows are padded, and UpdateSubresource would then be writing past a buffer
    // sized for tight rows.
    D3D11_BUFFER_DESC sourceDesc{};
    sourceDesc.ByteWidth = static_cast<UINT>(sourceStride * static_cast<std::size_t>(sourceHeight));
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
        return false;
    }

    // A real DXGI_FORMAT_NV12 resource, so the packer's output IS an NV12 surface
    // and the in-process encoder hand-off needs no repack.
    //
    // Two constraints are load-bearing here. First, an NV12 resource requires
    // BOTH dimensions even - the debug layer says they "must be multiples of
    // (Width: 2, Height: 2)" - so an odd base height cannot be the resource
    // height even though it is the packed frame's height. Rounding up costs one
    // luma row and one chroma row, which the readback drops, so the frame's byte
    // count stays packedNv12Bytes() while the RESOURCE is larger. Second, the
    // planes are addressed by view FORMAT, not by an index: D3D11 has no
    // PlaneSlice.
    D3D11_TEXTURE2D_DESC outputDesc{};
    outputDesc.Width = static_cast<UINT>(outputWidth);
    outputDesc.Height = static_cast<UINT>(resourceHeight);
    outputDesc.MipLevels = 1;
    outputDesc.ArraySize = 1;
    outputDesc.Format = DXGI_FORMAT_NV12;
    outputDesc.SampleDesc.Count = 1;
    outputDesc.Usage = D3D11_USAGE_DEFAULT;
    // The UAVs are the only write path a dispatch has. SRV is kept so the surface
    // is readable by a later consumer; nothing is ever simultaneously an RTV and
    // a UAV, which is the binding-time rule the earlier render-target-first
    // instruction got wrong.
    outputDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    if (failed(device_->CreateTexture2D(&outputDesc, nullptr, outputTexture_.GetAddressOf()),
               "CreateTexture2D(output NV12)")) {
        return false;
    }
    // R8_UINT/R8G8_UINT rather than UNORM because the shader's UAVs are
    // RWTexture2D<uint> and RWTexture2D<uint2>: the view's resource return type
    // has to match, and a mismatch is silent outside the debug layer - the driver
    // drops every write and the dispatch still returns success.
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
    // The second pooled output and its pair of plane views, identical in every
    // respect. It exists so a texture-only pack can alternate: the encoder that
    // was handed one surface may still be reading it while the next dispatch runs,
    // and a single surface would then be overwritten underneath it.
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
    // The byte-pack surface, outside the hand-off pool. Same description, its own
    // allocation: a host-byte pack may run in the very frame after a bounded miss,
    // when the transform can still be reading the surface it was handed, and this is
    // what keeps that write off it.
    if (failed(device_->CreateTexture2D(&outputDesc, nullptr, outputTextureByte_.GetAddressOf()),
               "CreateTexture2D(output NV12 byte)") ||
        failed(device_->CreateUnorderedAccessView(outputTextureByte_.Get(), &lumaDesc,
                                                 lumaViewByte_.GetAddressOf()),
               "CreateUnorderedAccessView(luma byte)") ||
        failed(device_->CreateUnorderedAccessView(outputTextureByte_.Get(), &chromaDesc,
                                                 chromaViewByte_.GetAddressOf()),
               "CreateUnorderedAccessView(chroma byte)")) {
        return false;
    }
    activeOutputSlot_ = 0;

    // stagingTexture_ is NOT created here: it is 6.2 MB of VRAM that only the two
    // host-bytes readers need, and a pure zero-copy run never touches it. Both of
    // them create it on first use (see readbackOutput), exactly as the LQ readback
    // staging texture already does.

    sourceWidth_ = sourceWidth;
    sourceHeight_ = sourceHeight;
    // Assigned here, not only on the cache-miss path: the shader reads this from
    // the constant buffer on every dispatch, and leaving it unassigned gives the
    // shader a stride of zero - which reads the first row for every row and
    // produces output that is horizontal detail repeated down the frame.
    sourceStride_ = sourceStride;
    outputBaseWidth_ = outputBaseWidth;
    outputBaseHeight_ = outputBaseHeight;
    outputWidth_ = outputWidth;
    outputHeight_ = outputHeight;
    resourceHeight_ = resourceHeight;

    // The letterbox rect and the per-axis taps, from the same aspect rule the CPU
    // path asks (computeAspectFitRect) and the same integer weight quantisation
    // (buildAxisMap). The identity case is not special-cased: equal extents give
    // x0 == x1 == column with weight 0, which reproduces the source byte exactly,
    // and the fit rect covers the frame so the pad branch is unreachable.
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
    // The frame's exact size, which is what the caller receives and what the diag
    // byte invariant is checked against. For an odd packed height it is SMALLER
    // than the resource, which carries one extra luma row and one extra chroma
    // row; those are dropped by the readback.
    packedBytes_ = packedNv12Bytes(outputBaseWidth, outputBaseHeight);
    // stagingBytes_ holds the frame's rows before the resource-only trailing rows
    // are dropped. The frame's own size is the luma plane (H rows of 2W) plus
    // H/2 chroma rows of 2W, which for an odd height is less than
    // packedNv12Bytes() by the tail the kernel fills with 128.
    const std::size_t frameRows =
        static_cast<std::size_t>(outputWidth) * static_cast<std::size_t>(outputHeight);
    stagingBytes_.resize(std::max(packedBytes_, frameRows));
    stagingFrame_.resize(packedBytes_);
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
    // A null descriptor takes the resource's own format, which is what makes the
    // sample's .rgb the logical colour whichever of the accepted 32-bit orders the
    // producer wrote. No format is guessed here.
    residentView_.Reset();
    return !failed(device_->CreateShaderResourceView(source, nullptr,
                                                     residentView_.GetAddressOf()),
                   "CreateShaderResourceView(resident)");
}

void GpuAlphaPacker::dispatchPacking(AlphaAssociation association, bool sampleSourceTexture) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        spdlog::warn("[GpuAlphaPacker] could not map the constant buffer");
        return;
    }
    PackConstants pack{};
    // The OUTPUT base geometry, not the source's: the pack's geometry is what the
    // encoder is configured for, and the source is reconciled to it by the axis
    // maps. On every identity path the two are equal, so this is the same number
    // it always was.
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
    std::memcpy(mapped.pData, &pack, sizeof(pack));
    context_->Unmap(constants_.Get(), 0);

    // t0 is the source bytes, t1/t2 the letterbox taps. The taps are bound on the
    // identity path too, where they describe a one-to-one map, so there is one
    // read path rather than two. On the resident path t0 is a view over the
    // source texture and the shader is the SOURCE_TEXTURE build of the same
    // source: only sourceTexel differs between them.
    ID3D11ShaderResourceView *views[] = {
        sampleSourceTexture ? residentView_.Get() : sourceView_.Get(), xAxisView_.Get(),
        yAxisView_.Get()};
    // Slot 0 is the luminance plane and slot 1 the chrominance plane, matching
    // the shader's u0/u1. Both views address the SAME NV12 resource, and which
    // resource is the active pooled output (see packToPackedTexture).
    ID3D11UnorderedAccessView *uavs[] = {activeLumaView(), activeChromaView()};
    ID3D11Buffer *buffers[] = {constants_.Get()};
    context_->CSSetShader(sampleSourceTexture ? textureShader_.Get() : shader_.Get(), nullptr, 0);
    context_->CSSetShaderResources(0, 3, views);
    context_->CSSetConstantBuffers(0, 1, buffers);
    context_->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);

    // Fill BOTH planes with the neutral value BEFORE the dispatch. This is not
    // tidiness: fuseToPackedNv12 pre-fills its output with 128 and leaves exactly
    // the positions it does not compute at that value, so a dispatch without the
    // fill would leave the previous frame's bytes in the 4:2:0 tail and disagree
    // with the kernel on odd heights.
    //
    // The clear value is unsigned 8-bit; D3D11 requires a 4-byte-aligned array.
    union {
        unsigned int words[4];
        uint8_t bytes[16];
    } clear{};
    clear.bytes[0] = 128;
    clear.bytes[1] = 128;
    clear.bytes[2] = 128;
    clear.bytes[3] = 128;
    // The luma view is R8, so one word fills four texels; the chroma view is
    // R8G8, so its two channels are the first two bytes of the word. Every byte
    // either view exposes gets 0x80, which is the fill the kernel uses.
    context_->ClearUnorderedAccessViewUint(uavs[0], clear.words);
    context_->ClearUnorderedAccessViewUint(uavs[1], clear.words);

    const UINT groupsX =
        (static_cast<UINT>(outputWidth_) + kGpuPackerGroupX - 1u) / kGpuPackerGroupX;
    const UINT groupsY =
        (static_cast<UINT>(outputHeight_) + kGpuPackerGroupY - 1u) / kGpuPackerGroupY;
    context_->Dispatch(groupsX, groupsY, 1);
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
        stagingTexture_ = createReadbackStaging(device_.Get(), outputWidth_, resourceHeight_);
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
    // A mapped NV12 resource holds the luminance plane and then the chroma plane,
    // and BOTH are RowPitch-strided. RowPitch is not 2W: D3D11 aligns it
    // (measured on this machine, a 128-wide NV12 staging texture reports 128 but
    // a 130-wide one reports 256), and the chroma plane is strided identically.
    // So the only correct addressing is the mapped pitch, and the copy drops the
    // alignment padding row by row.
    // A mapped NV12 resource holds the luminance plane and then the chroma plane,
    // and BOTH are RowPitch-strided. Three measured facts the copy depends on:
    //
    // 1. RowPitch is NOT 2W. D3D11 aligns it: measured on this machine a
    //    128-wide NV12 staging texture reports 128, but a 130-wide one reports
    //    256 and a 1300-wide one 1408. So the copy must drop the alignment
    //    padding row by row.
    // 2. The chroma plane is strided IDENTICALLY, and it begins at the luma
    //    plane's byte extent, which is `resourceHeight_` rows of RowPitch - not
    //    of the frame's own row pitch. Using the frame's pitch there reads the
    //    wrong plane.
    // 3. The resource may be one luma row and one chroma row taller than the
    //    frame (see ensureOutputFor: an NV12 resource needs both dimensions
    //    even). Those rows are not part of the frame and are not copied.
    // Together these are what made an earlier attempt at this readback appear to
    // place the chroma plane one row late; the actual cause was the shader's
    // chroma block addressing, and separating the two is what found it.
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
        stagingTexture_ = createReadbackStaging(device_.Get(), outputWidth_, resourceHeight_);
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
                                bool sampleSourceTexture) {
    lastUploadUs_ = 0;
    lastDispatchUs_ = 0;
    lastReadbackUs_ = 0;
    lastBytesOut_ = 0;
    lastPackTextureOnly_ = false;
    // Cleared with the value it describes, so a pack that returns before the
    // timing block cannot leave `lastDispatchWasMeasured()` true over a
    // lastDispatchUs_ of 0 - a zero reported as measured is the one reading this
    // class must never produce.
    lastGpuSampleResolved_ = false;

    if (!ready_) {
        return false;
    }
    // The immediate context is shared with the capture thread's Spout receive
    // (see contextMutex()), and every stage below submits on it - the copy, the
    // dispatch, the readback's copy and both Maps. Held for the whole pack so the
    // two threads never interleave commands on one context.
    std::lock_guard<std::mutex> contextLock(contextMutex_);
    if (sourceTexture == nullptr) {
        // The kernel's readability contract, asked of the same function the
        // kernel asks, so the two paths accept and refuse exactly the same
        // frames rather than drifting apart.
        if (!detail::isReadableBgraBuffer(bgra, srcSize, width, height, srcStride)) {
            return false;
        }
    }
    // The kernel's geometry ceiling as well, so a frame it refuses is refused
    // here too instead of overflowing the shader's 32-bit arithmetic.
    if (width > (1 << 23) || height > (1 << 23)) {
        return false;
    }
    // The output base geometry: the caller's when the scale is in use, and the
    // source's own when it is not, so every identity path is unchanged.
    const int outputBaseWidth = scaleToBaseWidth > 0 ? scaleToBaseWidth : width;
    const int outputBaseHeight = scaleToBaseHeight > 0 ? scaleToBaseHeight : height;
    if (outputBaseWidth > (1 << 23) || outputBaseHeight > (1 << 23)) {
        return false;
    }

    const int64_t uploadStart = steadyNowUs();
    // The stride the buffer has to hold is the caller's stride on the frame
    // overload and the source texture's own row pitch on the texture overload.
    // It is needed BEFORE the buffer is created, because a buffer sized for
    // tight rows would be overrun by a padded stride.
    const std::size_t bufferStride =
        sourceTexture != nullptr ? textureRowPitch(sourceTexture) : srcStride;
    if (bufferStride == 0) {
        return false;
    }
    if (!ensureOutputFor(width, height, bufferStride, outputBaseWidth, outputBaseHeight)) {
        return false;
    }
    // Which surface this pack writes, decided before the dispatch because the
    // dispatch binds the active slot's views.
    //
    // A texture-only pack is a hand-off, and consecutive hand-offs alternate between
    // the pool's two surfaces - the transform may still be reading the one it was
    // given while the next frame is dispatched. The safety of that reuse is ENFORCED
    // by the encoder (VideoEncoder::acceptsPackedNv12Texture refuses a hand-off until
    // the previous submission has produced its packet); the pool only bounds the
    // window. A host-byte pack never touches either of them: it writes the separate
    // kBytePackSlot allocation, because the frame after a miss is exactly when the
    // transform may still be reading a handed-over surface.
    //
    // The hand-off toggle is written against the SLOT NUMBER, not as a bit flip.
    // `^= 1` reads as "the other one of two" only while the slot is 0 or 1; after a
    // byte pack (slot 2) it walks 2 -> 3 -> 2, and 3 resolves to the PRIMARY hand-off
    // surface while 2 resolves to the byte surface - so a flip would hand the byte
    // surface over on every second hand-off and the next host pack would then write
    // the surface just handed over. Written out, the two invariants are explicit:
    // a hand-off selects only slot 0 or slot 1, a byte pack selects only slot 2.
    if (nv12Out != nullptr) {
        activeOutputSlot_ = kBytePackSlot;
    } else {
        activeOutputSlot_ = (activeOutputSlot_ == 1) ? 0 : 1;
    }
    const bool timing = timingQueriesReady_;
    // The upload is a CPU-side copy into the source buffer, timed on the host. On
    // the resident path there is no upload at all: the dispatch reads the source
    // texture where it lies, and the only host work before the dispatch is the
    // view it reads through, which is timed here so lastUploadUs() keeps meaning
    // "host work before the dispatch".
    if (sampleSourceTexture) {
        if (!createResidentView(sourceTexture)) {
            return false;
        }
    } else if (sourceTexture != nullptr) {
        // The staging overload supplies its own bytes, so its stride is the
        // staging pitch, not the caller's - the caller has no stride to offer.
        if (!uploadTexture(sourceTexture, width, height)) {
            return false;
        }
    } else if (!uploadPixels(bgra, width, height, srcStride)) {
        return false;
    }
    lastUploadUs_ = steadyNowUs() - uploadStart;

    // The interval spans the dispatch on the GPU: opened before it and closed
    // immediately after it is submitted. Its two ends are both GPU timestamps,
    // so what it reports is the dispatch's execution; an interval opened and
    // closed around the CPU dispatch CALL alone measures command submission,
    // which on this class of hardware rounds to zero and reads as "instant"
    // rather than as "not measured".
    // lastDispatchUs_ is cleared at the top of every pack; the previous frame's
    // interval is resolved here, BEFORE this frame's is opened, so the read never
    // lands between a Begin and its End (D3D11 answers that with
    // DXGI_ERROR_INVALID_CALL and the query never reports again - measured).
    if (timing) {
        resolvePreviousGpuPhase();
        openGpuPhaseInterval();
    }
    dispatchPacking(association, sampleSourceTexture);
    if (timing) {
        closeGpuPhaseInterval();
    }
    // The readback is timed on the CPU, which is where its 6.2 MB copy per
    // 1080p frame actually happens: the copy and the Map are both host-visible
    // costs and neither is a GPU interval. Its blocking Map is also what
    // guarantees the interval just closed has executed by the time the next frame
    // resolves it.
    //
    // A texture-only pack has no readback at all: the dispatch's output stays in
    // the pooled texture and goes straight to the encoder as a surface. The byte
    // count is still reported, from the geometry, so the caller's size invariant
    // keeps meaning what it meant.
    if (nv12Out == nullptr) {
        lastBytesOut_ = packedBytes_;
        lastPackTextureOnly_ = true;
        return true;
    }
    const int64_t readbackStart = steadyNowUs();
    if (!readbackOutput()) {
        return false;
    }
    lastReadbackUs_ = steadyNowUs() - readbackStart;

    // The only place the caller's buffer is touched, and only after every stage
    // has succeeded. A failure above leaves it exactly as the caller left it, so
    // a fallback to the CPU pass cannot ship a half-filled frame.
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
                      dstBaseWidth, dstBaseHeight, /*sampleSourceTexture=*/true);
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

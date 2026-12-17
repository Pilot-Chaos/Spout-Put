#include "versus/receiver/sbs_unpacker.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace versus::receiver {

namespace {

// One compute dispatch: the packed frame in, straight BGRA out. The arithmetic is the reference's,
// term for term, in floating point; the constants are the BT.601 inverse taps the sender's encoder
// used, applied to sRGB-encoded codes (nothing is linearised anywhere).
const char *const kUnpackShaderSource = R"HLSL(
cbuffer UnpackConstants : register(b0) {
    int packedWidth;
    int displayWidth;
    int displayHeight;
    int splitColumn;
    int bitDepth;       // 8 or 10
    int limitedRange;   // 0 or 1
    int layout;         // 0 = SBS 2W x H, 1 = opaque W x H
    int flags;          // 1 = coalesced 1x4 column strip, 2 = gain 1 / lift 0
    float gain;
    float lift;
    // Pre-scaled taps: the matrix and the range offset folded into /255, so the store feeds the
    // UNORM rounding directly. The host picks the set from (limitedRange, matrix).
    float lumaScale;
    float lumaOffset;
    float uBlue;
    float vRed;
    float uGreen;
    float vGreen;
    float alphaBias;
    float invAlphaRange;
    float pad0;
    float pad1;
};

// Integer plane views (R8_UINT/R8G8_UINT for NV12, R16_UINT/R16G16_UINT for P010) preserve exact
// integer codes directly without UNORM->floor(sample*255+0.5) roundtrips.
Texture2DArray<uint> lumaPlane : register(t0);
Texture2DArray<uint2> chromaPlane : register(t1);
RWTexture2D<float4> outputBgra : register(u0);

// 8-bit-equivalent luma: the 10-bit limited codes (64..940) map onto 16..235, which is the space the
// taps are defined for. A frame the encoder shifted from 8 bits inverts exactly.
float lumaCode8(uint sample) {
    if (bitDepth == 8) {
        return (float)sample;
    }
    const float code10 = (float)(sample >> 6);
    return limitedRange != 0 ? (code10 - 64.0) * (219.0 / 876.0) + 16.0
                             : code10 * (255.0 / 1023.0);
}

// 8-bit-equivalent chroma: the 10-bit neutral is 512 and one 8-bit step is four codes.
float chromaCode8(uint sample) {
    if (bitDepth == 8) {
        return (float)sample;
    }
    const float code10 = (float)(sample >> 6);
    return (code10 - 512.0) * 0.25 + 128.0;
}

// Alpha for one colour/mask pair. gain 1 / lift 0 (flag 2) is the default: the coverage curve is
// multiplied by zero there, so skipping it is bit-identical, not an approximation.
float pixelAlpha(int maskColumn, int y) {
    const float mask = lumaCode8(lumaPlane.Load(int4(maskColumn, y, 0, 0)));
    const float alpha0 = saturate((mask - alphaBias) * invAlphaRange);
    if ((flags & 2) != 0) {
        return alpha0;
    }
    const float t = saturate(alpha0 / 0.25);
    const float coverage = t * t * (3.0 - 2.0 * t);
    return saturate(alpha0 * gain + lift * coverage);
}

// One output pixel: colour at colourColumn, alpha from the mask half (or 1 for opaque).
void writePixel(int x, int y, int colourColumn, uint2 chroma) {
    const float u = chromaCode8(chroma.x) - 128.0;
    const float v = chromaCode8(chroma.y) - 128.0;

    float alpha = 1.0;
    if (layout == 0) {
        const int maskColumn = min(x + splitColumn, packedWidth - 1);
        alpha = pixelAlpha(maskColumn, y);
        if (alpha <= 0.0) {
            // Straight alpha: a fully transparent pixel is black, never the colour underneath.
            outputBgra[int2(x, y)] = float4(0.0, 0.0, 0.0, 0.0);
            return;
        }
    }

    const float luma = lumaCode8(lumaPlane.Load(int4(colourColumn, y, 0, 0)));
    const float base = luma * lumaScale + lumaOffset;
    outputBgra[int2(x, y)] = float4(saturate(base + v * vRed),
                                    saturate(base - v * vGreen - u * uGreen),
                                    saturate(base + u * uBlue), alpha);
}

[numthreads(32, 4, 1)]
void UnpackSbs(uint3 id : SV_DispatchThreadID) {
    const int x = (int)id.x;
    const int y = (int)id.y;
    if (x >= displayWidth || y >= displayHeight) {
        return;
    }
    const int colourColumn = layout != 0 ? x : min(x, splitColumn - 1);
    const uint2 chroma = chromaPlane.Load(int4(colourColumn >> 1, y >> 1, 0, 0));
    writePixel(x, y, colourColumn, chroma);
}

void emitLoadedPixel(int x, int y, uint maskC, uint lumaC, float rC, float gC, float bC) {
    const float alpha = saturate(((float)maskC - alphaBias) * invAlphaRange);
    if (alpha <= 0.0) {
        outputBgra[int2(x, y)] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    const float base = (float)lumaC * lumaScale + lumaOffset;
    outputBgra[int2(x, y)] = float4(saturate(base + rC),
                                    saturate(base + gC),
                                    saturate(base + bC), alpha);
}

// Coalesced 1x4 column-strip fast path for standard 8-bit SBS (split 0.5, even dimensions,
// gain 1 / lift 0). Issues both chroma pairs and all four color/mask loads upfront so the
// GPU hides texture latency, shares one chroma fetch + UV math across each vertical pair, and
// retains 100%-coalesced full-width row stores without shared-memory barriers.
[numthreads(16, 8, 1)]
void UnpackSbsStrip(uint3 id : SV_DispatchThreadID) {
    const int x = (int)id.x;
    const int yBase = (int)id.y * 4;
    if (x >= displayWidth || yBase >= displayHeight) {
        return;
    }
    const int cx = x >> 1;
    const int cy = yBase >> 1;
    const int maskX = x + splitColumn;
    const bool hasBottom = (yBase + 2) < displayHeight;

    const uint2 rawC0 = chromaPlane.Load(int4(cx, cy, 0, 0));
    const uint m0 = lumaPlane.Load(int4(maskX, yBase, 0, 0));
    const uint l0 = lumaPlane.Load(int4(x, yBase, 0, 0));
    const uint m1 = lumaPlane.Load(int4(maskX, yBase + 1, 0, 0));
    const uint l1 = lumaPlane.Load(int4(x, yBase + 1, 0, 0));

    uint2 rawC1 = uint2(128, 128);
    uint m2 = 0, l2 = 0, m3 = 0, l3 = 0;
    if (hasBottom) {
        rawC1 = chromaPlane.Load(int4(cx, cy + 1, 0, 0));
        m2 = lumaPlane.Load(int4(maskX, yBase + 2, 0, 0));
        l2 = lumaPlane.Load(int4(x, yBase + 2, 0, 0));
        m3 = lumaPlane.Load(int4(maskX, yBase + 3, 0, 0));
        l3 = lumaPlane.Load(int4(x, yBase + 3, 0, 0));
    }

    const float u0 = (float)rawC0.x - 128.0;
    const float v0 = (float)rawC0.y - 128.0;
    const float r0 = v0 * vRed;
    const float g0 = -v0 * vGreen - u0 * uGreen;
    const float b0 = u0 * uBlue;
    emitLoadedPixel(x, yBase, m0, l0, r0, g0, b0);
    emitLoadedPixel(x, yBase + 1, m1, l1, r0, g0, b0);

    if (hasBottom) {
        const float u1 = (float)rawC1.x - 128.0;
        const float v1 = (float)rawC1.y - 128.0;
        const float r1 = v1 * vRed;
        const float g1 = -v1 * vGreen - u1 * uGreen;
        const float b1 = u1 * uBlue;
        emitLoadedPixel(x, yBase + 2, m2, l2, r1, g1, b1);
        emitLoadedPixel(x, yBase + 3, m3, l3, r1, g1, b1);
    }
}

)HLSL";

// Bit 0: coalesced 1x4 column-strip fast path (split 0.5, even 8-bit SBS, gain 1 / lift 0).
// Bit 1: gain 1 / lift 0, so the coverage curve is multiplied by zero and can be skipped exactly.
enum UnpackFlags : int {
    StripBlocks = 1,
    SimpleAlpha = 2,
};

struct UnpackConstants {
    int packedWidth = 0;
    int displayWidth = 0;
    int displayHeight = 0;
    int splitColumn = 0;
    int bitDepth = 8;
    int limitedRange = 1;
    int layout = 0;
    int flags = 0;
    float gain = 1.0f;
    float lift = 0.0f;
    float lumaScale = 1.0f;
    float lumaOffset = 0.0f;
    float uBlue = 0.0f;
    float vRed = 0.0f;
    float uGreen = 0.0f;
    float vGreen = 0.0f;
    float alphaBias = 16.0f;
    float invAlphaRange = 1.0f / 219.0f;
    float pad0 = 0.0f;
    float pad1 = 0.0f;
};
static_assert(sizeof(UnpackConstants) == 80, "the cbuffer is five float4 rows");

// The BT.601 inverse taps and the limited-range offset folded into the /255 the UNORM store expects.
// Doing that division on the host removes a divide per channel from every pixel.
void fillCoefficients(UnpackConstants &constants, bool limitedRange)
{
    if (limitedRange) {
        constants.lumaScale = static_cast<float>(1.164383 / 255.0);
        constants.lumaOffset = static_cast<float>(-16.0 * 1.164383 / 255.0);
        constants.uBlue = static_cast<float>(2.017232 / 255.0);
        constants.vRed = static_cast<float>(1.596027 / 255.0);
        constants.uGreen = static_cast<float>(0.391762 / 255.0);
        constants.vGreen = static_cast<float>(0.812968 / 255.0);
        constants.alphaBias = 16.0f;
        constants.invAlphaRange = static_cast<float>(1.0 / 219.0);
    } else {
        constants.lumaScale = static_cast<float>(1.0 / 255.0);
        constants.lumaOffset = 0.0f;
        constants.uBlue = static_cast<float>(1.772 / 255.0);
        constants.vRed = static_cast<float>(1.402 / 255.0);
        constants.uGreen = static_cast<float>(0.344136 / 255.0);
        constants.vGreen = static_cast<float>(0.714136 / 255.0);
        constants.alphaBias = 0.0f;
        constants.invAlphaRange = static_cast<float>(1.0 / 255.0);
    }
}


// The HRESULT in an error string, so a view that D3D11 refused names why (E_INVALIDARG for a missing
// bind flag, DXGI_ERROR_DEVICE_REMOVED for a lost device) instead of a bare "failed".
std::string hexHresult(HRESULT hr)
{
    char text[16]{};
    std::snprintf(text, sizeof(text), "%08X", static_cast<unsigned int>(hr));
    return text;
}

DXGI_FORMAT lumaFormat(UnpackBitDepth bitDepth)
{
    return bitDepth == UnpackBitDepth::Ten ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R8_UINT;
}

DXGI_FORMAT chromaFormat(UnpackBitDepth bitDepth)
{
    return bitDepth == UnpackBitDepth::Ten ? DXGI_FORMAT_R16G16_UINT : DXGI_FORMAT_R8G8_UINT;
}

DXGI_FORMAT packedFormat(UnpackBitDepth bitDepth)
{
    return bitDepth == UnpackBitDepth::Ten ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
}

}  // namespace

// Field-by-field, not memcmp: the struct has no padding today, but comparing object representation
// is exactly the kind of thing that breaks silently when a member is added.
bool sameConstants(const UnpackConstants &left, const UnpackConstants &right)
{
    return left.packedWidth == right.packedWidth && left.displayWidth == right.displayWidth &&
           left.displayHeight == right.displayHeight && left.splitColumn == right.splitColumn &&
           left.bitDepth == right.bitDepth && left.limitedRange == right.limitedRange &&
           left.layout == right.layout && left.flags == right.flags && left.gain == right.gain &&
           left.lift == right.lift && left.lumaScale == right.lumaScale &&
           left.lumaOffset == right.lumaOffset && left.uBlue == right.uBlue &&
           left.vRed == right.vRed && left.uGreen == right.uGreen && left.vGreen == right.vGreen &&
           left.alphaBias == right.alphaBias && left.invAlphaRange == right.invAlphaRange;
}

bool unpackGeometryFits(const D3D11_TEXTURE2D_DESC &desc, const UnpackGeometry &geometry,
                        UnpackBitDepth bitDepth, UINT slice)
{
    // The frame must be a 2W x H SBS frame. Coded padding is a property of the texture, not of the
    // geometry: a 1080-row frame fits a 1088-row surface, but a geometry whose display height is
    // shorter than its packed height is a different layout and is refused.
    if (sbsGeometryError(geometry.layout, geometry.packedWidth, geometry.packedHeight,
                         geometry.displayWidth, geometry.displayHeight) != nullptr) {
        return false;
    }
    if (desc.Format != packedFormat(bitDepth)) {
        return false;
    }
    // Exactly one slice is addressed: a plain 2D texture is ArraySize 1 (slice 0 only), and a
    // decoder's array texture must name the live picture rather than defaulting to 0.
    if (slice >= desc.ArraySize) {
        return false;
    }
    if (static_cast<int>(desc.Width) < geometry.packedWidth ||
        static_cast<int>(desc.Height) < geometry.packedHeight) {
        return false;
    }
    // Padding rows are normal: a 360-line source decodes into 368 or 384 rows on this host, and the
    // pass writes only displayHeight of them.
    return true;
}

struct SbsUnpacker::Impl {
    // Borrowed, not owned: the worker creates the device and outlives this object. The context is
    // AddRef'd by GetImmediateContext and released with the ComPtr.
    ID3D11Device *device = nullptr;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> stripShader;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants;
    bool ready = false;
    std::string lastError;

    // Plane views for one texture slice. Holding the texture is the owner check: while the entry
    // lives the texture cannot be freed, so the same pointer cannot come back as a different
    // resource and the key (pointer, slice, depth) is unambiguous.
    struct InputViews {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        UINT slice = 0;
        UnpackBitDepth depth = UnpackBitDepth::Eight;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> luma;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> chroma;
    };
    struct OutputView {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    };

    // Decoder array pools allocate 20+ slices in flight while output cycles a 3-texture ring plus one.
    static constexpr std::size_t kInputCacheCapacity = 32;
    static constexpr std::size_t kOutputCacheCapacity = 4;
    std::vector<InputViews> inputCache;
    std::vector<OutputView> outputCache;

    // The 80-byte payload the constant buffer already holds. Uploading identical bytes every frame
    // is a Map/Unmap pair the GPU does not need.
    UnpackConstants uploaded;
    bool uploadedValid = false;

    UnpackStats stats;

    InputViews *viewsFor(ID3D11Texture2D *texture, UINT slice, UnpackBitDepth depth)
    {
        for (InputViews &entry : inputCache) {
            if (entry.texture.Get() == texture && entry.slice == slice && entry.depth == depth) {
                ++stats.viewCacheHits;
                return &entry;
            }
        }
        if (inputCache.size() >= kInputCacheCapacity) {
            inputCache.erase(inputCache.begin());
        }
        inputCache.emplace_back();
        InputViews &entry = inputCache.back();
        entry.texture = texture;
        entry.slice = slice;
        entry.depth = depth;

        // The plane views are the documented D3D11 way to address NV12/P010 planes: an R8/R16 luma
        // view and an R8G8/R16G16 chroma view, because an SRV cannot take the packed format itself.
        // TEXTURE2DARRAY pinned to one slice works for both a 2D texture (ArraySize 1) and the
        // decoder's array, which is what removes the per-frame copy.
        D3D11_SHADER_RESOURCE_VIEW_DESC lumaDesc{};
        lumaDesc.Format = lumaFormat(depth);
        lumaDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        lumaDesc.Texture2DArray.MostDetailedMip = 0;
        lumaDesc.Texture2DArray.MipLevels = 1;
        lumaDesc.Texture2DArray.FirstArraySlice = slice;
        lumaDesc.Texture2DArray.ArraySize = 1;
        if (const HRESULT hr = device->CreateShaderResourceView(texture, &lumaDesc,
                                                                entry.luma.GetAddressOf());
            FAILED(hr)) {
            inputCache.pop_back();
            lastError = "luma SRV creation failed (0x" + hexHresult(hr) + ")";
            return nullptr;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC chromaDesc{};
        chromaDesc.Format = chromaFormat(depth);
        chromaDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        chromaDesc.Texture2DArray.MostDetailedMip = 0;
        chromaDesc.Texture2DArray.MipLevels = 1;
        chromaDesc.Texture2DArray.FirstArraySlice = slice;
        chromaDesc.Texture2DArray.ArraySize = 1;
        if (const HRESULT hr = device->CreateShaderResourceView(texture, &chromaDesc,
                                                                entry.chroma.GetAddressOf());
            FAILED(hr)) {
            inputCache.pop_back();
            lastError = "chroma SRV creation failed (0x" + hexHresult(hr) + ")";
            return nullptr;
        }
        stats.viewsCreated += 2;
        return &entry;
    }

    OutputView *uavFor(ID3D11Texture2D *texture)
    {
        for (OutputView &entry : outputCache) {
            if (entry.texture.Get() == texture) {
                ++stats.viewCacheHits;
                return &entry;
            }
        }
        if (outputCache.size() >= kOutputCacheCapacity) {
            outputCache.erase(outputCache.begin());
        }
        outputCache.emplace_back();
        OutputView &entry = outputCache.back();
        entry.texture = texture;
        D3D11_UNORDERED_ACCESS_VIEW_DESC outputDesc{};
        outputDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        outputDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        if (const HRESULT hr = device->CreateUnorderedAccessView(texture, &outputDesc,
                                                                entry.uav.GetAddressOf());
            FAILED(hr)) {
            outputCache.pop_back();
            lastError = "output UAV creation failed (0x" + hexHresult(hr) + ")";
            return nullptr;
        }
        ++stats.viewsCreated;
        return &entry;
    }
};

SbsUnpacker::SbsUnpacker() : d_(std::make_unique<Impl>()) {}

SbsUnpacker::~SbsUnpacker() = default;

bool SbsUnpacker::init(ID3D11Device *workerDevice)
{
    if (workerDevice == nullptr) {
        d_->lastError = "no device";
        return false;
    }
    if (d_->device != nullptr) {
        if (d_->device != workerDevice) {
            d_->lastError = "already bound to another device";
            return false;
        }
        return d_->ready;
    }

    d_->device = workerDevice;
    workerDevice->GetImmediateContext(d_->context.GetAddressOf());
    if (d_->context == nullptr) {
        d_->lastError = "no immediate context";
        d_->device = nullptr;
        return false;
    }

    const auto compileKernel = [&](const char *entry,
                                   Microsoft::WRL::ComPtr<ID3D11ComputeShader> &target) {
        Microsoft::WRL::ComPtr<ID3DBlob> bytecode;
        Microsoft::WRL::ComPtr<ID3DBlob> errors;
        const HRESULT compiled = D3DCompile(
            kUnpackShaderSource, std::strlen(kUnpackShaderSource), "sbs_unpack.hlsl", nullptr,
            nullptr, entry, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
            bytecode.GetAddressOf(), errors.GetAddressOf());
        if (FAILED(compiled) || bytecode == nullptr) {
            d_->lastError = std::string("shader compile failed for ") + entry;
            return false;
        }
        if (FAILED(d_->device->CreateComputeShader(bytecode->GetBufferPointer(),
                                                   bytecode->GetBufferSize(), nullptr,
                                                   target.GetAddressOf()))) {
            d_->lastError = std::string("compute shader creation failed for ") + entry;
            return false;
        }
        return true;
    };
    if (!compileKernel("UnpackSbs", d_->shader) ||
        !compileKernel("UnpackSbsStrip", d_->stripShader)) {
        return false;
    }

    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(UnpackConstants);
    buffer.Usage = D3D11_USAGE_DYNAMIC;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(d_->device->CreateBuffer(&buffer, nullptr, d_->constants.GetAddressOf()))) {
        d_->lastError = "constant buffer creation failed";
        return false;
    }
    d_->ready = true;
    d_->lastError.clear();
    return true;
}

bool SbsUnpacker::available() const
{
    return d_->ready;
}

ID3D11Device *SbsUnpacker::device() const
{
    return d_->device;
}

const std::string &SbsUnpacker::lastError() const
{
    return d_->lastError;
}

bool SbsUnpacker::unpack(ID3D11Texture2D *packed, const UnpackGeometry &geometry,
                         UnpackBitDepth bitDepth, const UnpackParams &params,
                         ID3D11Texture2D *outputBgra)
{
    return unpack(packed, 0, geometry, bitDepth, params, outputBgra);
}

bool SbsUnpacker::unpack(ID3D11Texture2D *packed, UINT packedSlice, const UnpackGeometry &geometry,
                         UnpackBitDepth bitDepth, const UnpackParams &params,
                         ID3D11Texture2D *outputBgra)
{
    if (!d_->ready) {
        if (d_->lastError.empty()) {
            d_->lastError = "not initialised";
        }
        return false;
    }
    if (packed == nullptr || outputBgra == nullptr) {
        d_->lastError = "null texture";
        return false;
    }
    if (const char *geometryError = sbsGeometryError(geometry.layout, geometry.packedWidth,
                                                     geometry.packedHeight, geometry.displayWidth,
                                                     geometry.displayHeight);
        geometryError != nullptr) {
        d_->lastError = geometryError;
        return false;
    }

    // Both textures must live on the device init() was given. A texture from another device cannot
    // be viewed at all - D3D11 rejects the SRV/UAV - and the honest answer is a named refusal rather
    // than a silent failure or a device of our own.
    {
        Microsoft::WRL::ComPtr<ID3D11Device> packedOwner;
        Microsoft::WRL::ComPtr<ID3D11Device> outputOwner;
        packed->GetDevice(packedOwner.GetAddressOf());
        outputBgra->GetDevice(outputOwner.GetAddressOf());
        if (packedOwner.Get() != d_->device || outputOwner.Get() != d_->device) {
            d_->lastError = "foreign device texture";
            return false;
        }
    }

    D3D11_TEXTURE2D_DESC packedDesc{};
    packed->GetDesc(&packedDesc);
    if (packedSlice >= packedDesc.ArraySize) {
        d_->lastError = "slice " + std::to_string(packedSlice) + " is outside a texture with " +
                        std::to_string(packedDesc.ArraySize) + " slice(s)";
        return false;
    }
    if (!unpackGeometryFits(packedDesc, geometry, bitDepth, packedSlice)) {
        d_->lastError = "geometry does not fit the packed texture";
        return false;
    }

    // The dispatch writes through a UAV, so the output must be at least the displayed size and in
    // the format the shader stores. An undersized output still gets a UAV and the out-of-range
    // writes are dropped by D3D11, so without this check a partial frame would report success.
    D3D11_TEXTURE2D_DESC outputDesc{};
    outputBgra->GetDesc(&outputDesc);
    if (outputDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
        static_cast<int>(outputDesc.Width) < geometry.displayWidth ||
        static_cast<int>(outputDesc.Height) < geometry.displayHeight) {
        d_->lastError = "output texture is not B8G8R8A8_UNORM at least " +
                        std::to_string(geometry.displayWidth) + "x" +
                        std::to_string(geometry.displayHeight);
        return false;
    }

    // Views are cached per (texture, slice, depth) and per output texture; the entry holds the
    // resource, which is also the owner check.
    Impl::InputViews *input = d_->viewsFor(packed, packedSlice, bitDepth);
    if (input == nullptr) {
        return false;
    }
    Impl::OutputView *output = d_->uavFor(outputBgra);
    if (output == nullptr) {
        return false;
    }

    UnpackConstants constants;
    constants.packedWidth = geometry.packedWidth;
    constants.displayWidth = geometry.displayWidth;
    constants.displayHeight = geometry.displayHeight;
    constants.splitColumn = unpackSplitColumn(params.split, geometry.packedWidth);
    constants.bitDepth = bitDepth == UnpackBitDepth::Ten ? 10 : 8;
    constants.limitedRange = params.limitedRange ? 1 : 0;
    constants.layout = geometry.layout == UnpackLayout::Opaque ? 1 : 0;
    constants.gain = static_cast<float>(params.gain);
    constants.lift = static_cast<float>(params.lift);
    fillCoefficients(constants, params.limitedRange);

    const bool simpleAlpha = params.gain == 1.0 && params.lift == 0.0;
    const bool stripFastPath =
        bitDepth == UnpackBitDepth::Eight && geometry.layout == UnpackLayout::SideBySide &&
        simpleAlpha && constants.splitColumn == geometry.displayWidth &&
        (geometry.displayWidth % 2) == 0 && (geometry.displayHeight % 2) == 0;
    constants.flags = (stripFastPath ? StripBlocks : 0) | (simpleAlpha ? SimpleAlpha : 0);

    // The buffer is DYNAMIC, so it keeps its contents between dispatches: only a payload that
    // actually changed needs the Map(WRITE_DISCARD)/Unmap pair.
    if (!d_->uploadedValid || !sameConstants(d_->uploaded, constants)) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(d_->context->Map(d_->constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            d_->lastError = "constant buffer map failed";
            return false;
        }
        std::memcpy(mapped.pData, &constants, sizeof(constants));
        d_->context->Unmap(d_->constants.Get(), 0);
        d_->uploaded = constants;
        d_->uploadedValid = true;
        ++d_->stats.constantUploads;
    }

    ID3D11ShaderResourceView *views[2] = {input->luma.Get(), input->chroma.Get()};
    ID3D11UnorderedAccessView *uavs[1] = {output->uav.Get()};
    ID3D11ComputeShader *kernel = stripFastPath ? d_->stripShader.Get() : d_->shader.Get();
    const UINT groupsX =
        stripFastPath ? (static_cast<UINT>(geometry.displayWidth) + 15u) / 16u
                      : (static_cast<UINT>(geometry.displayWidth) + 31u) / 32u;
    const UINT groupsY =
        stripFastPath ? (static_cast<UINT>((geometry.displayHeight + 3) / 4) + 7u) / 8u
                      : (static_cast<UINT>(geometry.displayHeight) + 3u) / 4u;
    d_->context->CSSetShader(kernel, nullptr, 0);
    d_->context->CSSetConstantBuffers(0, 1, d_->constants.GetAddressOf());
    d_->context->CSSetShaderResources(0, 2, views);
    d_->context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    d_->context->Dispatch(groupsX, groupsY, 1);
    ++d_->stats.dispatches;
    if (stripFastPath) {
        ++d_->stats.stripDispatches;
    } else {
        ++d_->stats.perPixelDispatches;
    }
    if (simpleAlpha) {
        ++d_->stats.simpleAlphaDispatches;
    }

    // Unbind before anything reads the output or the packed texture back: a still-bound UAV makes
    // the next SRV or CopyResource on the same resource return E_INVALIDARG.
    ID3D11ShaderResourceView *noViews[2] = {nullptr, nullptr};
    ID3D11UnorderedAccessView *noUavs[1] = {nullptr};
    d_->context->CSSetShaderResources(0, 2, noViews);
    d_->context->CSSetUnorderedAccessViews(0, 1, noUavs, nullptr);
    d_->context->CSSetShader(nullptr, nullptr, 0);
    d_->lastError.clear();
    return true;
}

UnpackStats SbsUnpacker::stats() const
{
    return d_->stats;
}

void SbsUnpacker::resetStats()
{
    d_->stats = {};
}

void SbsUnpacker::clearViewCache()
{
    d_->inputCache.clear();
    d_->outputCache.clear();
}
bool SbsUnpacker::unpackToBgra(const std::vector<std::uint8_t> &bytes,
                               const UnpackGeometry &geometry, UnpackBitDepth bitDepth,
                               const UnpackParams &params, std::vector<std::uint8_t> &bgraOut)
{
    if (!d_->ready) {
        if (d_->lastError.empty()) {
            d_->lastError = "not initialised";
        }
        return false;
    }
    if (bytes.empty()) {
        d_->lastError = "no packed bytes";
        return false;
    }
    if (const char *geometryIssue = sbsGeometryError(geometry.layout, geometry.packedWidth,
                                                     geometry.packedHeight, geometry.displayWidth,
                                                     geometry.displayHeight)) {
        d_->lastError = geometryIssue;
        return false;
    }
    const std::size_t sampleBytes = bitDepth == UnpackBitDepth::Ten ? 2u : 1u;
    const std::size_t lumaBytes =
        static_cast<std::size_t>(geometry.packedWidth) * static_cast<std::size_t>(geometry.packedHeight) * sampleBytes;
    // 4:2:0 chroma: one interleaved U,V pair per column, so a chroma row is packedWidth *
    // sampleBytes bytes (2 bytes per pair for NV12, 4 for P010) and there are ceil(height/2) of
    // them. A tight decoder buffer is exactly this size; requiring twice it rejected every valid
    // one.
    const std::size_t chromaBytes =
        static_cast<std::size_t>(geometry.packedWidth) * sampleBytes *
        static_cast<std::size_t>((geometry.packedHeight + 1) / 2);
    if (bytes.size() < lumaBytes + chromaBytes) {
        d_->lastError = "packed bytes smaller than the geometry";
        return false;
    }

    D3D11_TEXTURE2D_DESC packedDesc{};
    packedDesc.Width = static_cast<UINT>(geometry.packedWidth);
    packedDesc.Height = static_cast<UINT>(geometry.packedHeight);
    packedDesc.MipLevels = 1;
    packedDesc.ArraySize = 1;
    packedDesc.Format = packedFormat(bitDepth);
    packedDesc.SampleDesc.Count = 1;
    packedDesc.Usage = D3D11_USAGE_DEFAULT;
    packedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = bytes.data();
    init.SysMemPitch = static_cast<UINT>(geometry.packedWidth * sampleBytes);

    Microsoft::WRL::ComPtr<ID3D11Texture2D> packed;
    if (const HRESULT hr = d_->device->CreateTexture2D(&packedDesc, &init, packed.GetAddressOf());
        FAILED(hr)) {
        d_->lastError = "packed texture creation failed (0x" + hexHresult(hr) + ")";
        return false;
    }

    D3D11_TEXTURE2D_DESC outputDesc{};
    outputDesc.Width = static_cast<UINT>(geometry.displayWidth);
    outputDesc.Height = static_cast<UINT>(geometry.displayHeight);
    outputDesc.MipLevels = 1;
    outputDesc.ArraySize = 1;
    outputDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    outputDesc.SampleDesc.Count = 1;
    outputDesc.Usage = D3D11_USAGE_DEFAULT;
    outputDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> output;
    if (const HRESULT hr = d_->device->CreateTexture2D(&outputDesc, nullptr, output.GetAddressOf());
        FAILED(hr)) {
        d_->lastError = "output texture creation failed (0x" + hexHresult(hr) + ")";
        return false;
    }

    if (!unpack(packed.Get(), geometry, bitDepth, params, output.Get())) {
        return false;
    }

    D3D11_TEXTURE2D_DESC stagingDesc = outputDesc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (const HRESULT hr = d_->device->CreateTexture2D(&stagingDesc, nullptr, staging.GetAddressOf());
        FAILED(hr)) {
        d_->lastError = "readback staging texture creation failed (0x" + hexHresult(hr) + ")";
        return false;
    }
    d_->context->CopyResource(staging.Get(), output.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (const HRESULT hr = d_->context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        FAILED(hr)) {
        d_->lastError = "readback Map failed (0x" + hexHresult(hr) + ")";
        return false;
    }
    // The staging row pitch is not the frame's: it is whatever the driver chose, so it is read from
    // the mapping rather than assumed to be 4 * width.
    std::vector<std::uint8_t> result(static_cast<std::size_t>(geometry.displayWidth) *
                                     static_cast<std::size_t>(geometry.displayHeight) * 4u);
    const auto *source = static_cast<const std::uint8_t *>(mapped.pData);
    for (int y = 0; y < geometry.displayHeight; ++y) {
        std::memcpy(result.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(geometry.displayWidth) * 4u,
                    source + static_cast<std::size_t>(y) * mapped.RowPitch,
                    static_cast<std::size_t>(geometry.displayWidth) * 4u);
    }
    d_->context->Unmap(staging.Get(), 0);
    bgraOut = std::move(result);
    return true;
}

}  // namespace versus::receiver

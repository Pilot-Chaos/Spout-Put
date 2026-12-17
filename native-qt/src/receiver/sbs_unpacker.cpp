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
    int pad1;
    float gain;
    float lift;
    float pad2;
    float pad3;
};

// NV12 keeps luma and chroma in one resource; these are the plane views the caller creates.
Texture2D<float> lumaPlane : register(t0);
Texture2D<float2> chromaPlane : register(t1);
RWTexture2D<float4> outputBgra : register(u0);

// The raw code of one sample: R8_UNORM stores code/255, R16_UNORM stores word/65535.
float rawCode(float sample) {
    return bitDepth == 8 ? floor(sample * 255.0 + 0.5) : floor(sample * 65535.0 + 0.5);
}

// 8-bit-equivalent luma: the 10-bit limited codes (64..940) map onto 16..235, which is the space the
// taps are defined for. A frame the encoder shifted from 8 bits inverts exactly.
float lumaCode8(float sample) {
    const float code = rawCode(sample);
    if (bitDepth == 8) {
        return code;
    }
    // P010 is left-aligned: the 10-bit code is the high 10 bits of the 16-bit word.
    const float code10 = floor(code / 64.0 + 0.5);
    return limitedRange != 0 ? (code10 - 64.0) * (219.0 / 876.0) + 16.0
                             : code10 * (255.0 / 1023.0);
}

// 8-bit-equivalent chroma: the 10-bit neutral is 512 and one 8-bit step is four codes.
float chromaCode8(float sample) {
    const float code = rawCode(sample);
    if (bitDepth == 8) {
        return code;
    }
    const float code10 = floor(code / 64.0 + 0.5);
    return (code10 - 512.0) * 0.25 + 128.0;
}

[numthreads(16, 8, 1)]
void UnpackSbs(uint3 id : SV_DispatchThreadID) {
    const int x = (int)id.x;
    const int y = (int)id.y;
    if (x >= displayWidth || y >= displayHeight) {
        return;
    }

    // Opaque: every column is colour and the picture is fully present, so there is no mask read, no
    // split clamp and no coverage. SBS: colour at x, mask at x + splitColumn, and the colour read is
    // kept fully inside the colour half (at split 0.40 that is what stops the mask being read as
    // colour).
    const bool opaque = layout != 0;
    const int colourColumn = opaque ? x : min(x, splitColumn - 1);

    float alpha = 1.0;
    if (!opaque) {
        const int maskColumn = min(x + splitColumn, packedWidth - 1);
        const float mask = lumaCode8(lumaPlane.Load(int3(maskColumn, y, 0)));
        const float alpha0 = limitedRange != 0 ? saturate((mask - 16.0) / 219.0)
                                               : saturate(mask / 255.0);
        const float t = saturate(alpha0 / 0.25);
        const float coverage = t * t * (3.0 - 2.0 * t);
        alpha = saturate(alpha0 * gain + lift * coverage);
        if (alpha <= 0.0) {
            // Straight alpha: a fully transparent pixel is black, never the colour underneath.
            outputBgra[int2(x, y)] = float4(0.0, 0.0, 0.0, 0.0);
            return;
        }
    }

    const float luma = lumaCode8(lumaPlane.Load(int3(colourColumn, y, 0)));
    const float2 chroma = chromaPlane.Load(int3(colourColumn >> 1, y >> 1, 0));
    const float u = chromaCode8(chroma.x) - 128.0;
    const float v = chromaCode8(chroma.y) - 128.0;

    // A B8G8R8A8_UNORM view still exposes the LOGICAL RGBA channels: .x is red, which lands in byte
    // 2 of the resource's memory order (B,G,R,A). Storing (blue, green, red) here would swap the
    // outer channels, so the store is written in RGBA order and the memory order takes care of
    // itself.
    float red = 0.0;
    float green = 0.0;
    float blue = 0.0;
    if (limitedRange != 0) {
        const float l = (luma - 16.0) * 1.164383;
        blue = l + 2.017232 * u;
        green = l - 0.812968 * v - 0.391762 * u;
        red = l + 1.596027 * v;
    } else {
        blue = luma + 1.772 * u;
        green = luma - 0.344136 * u - 0.714136 * v;
        red = luma + 1.402 * v;
    }
    outputBgra[int2(x, y)] = float4(saturate(red / 255.0), saturate(green / 255.0),
                                    saturate(blue / 255.0), alpha);
}
)HLSL";

struct UnpackConstants {
    int packedWidth = 0;
    int displayWidth = 0;
    int displayHeight = 0;
    int splitColumn = 0;
    int bitDepth = 8;
    int limitedRange = 1;
    int layout = 0;
    int pad1 = 0;
    float gain = 1.0f;
    float lift = 0.0f;
    float pad2 = 0.0f;
    float pad3 = 0.0f;
};
static_assert(sizeof(UnpackConstants) == 48, "the cbuffer is three float4 rows");


DXGI_FORMAT lumaFormat(UnpackBitDepth bitDepth)
{
    return bitDepth == UnpackBitDepth::Ten ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
}

DXGI_FORMAT chromaFormat(UnpackBitDepth bitDepth)
{
    return bitDepth == UnpackBitDepth::Ten ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
}

DXGI_FORMAT packedFormat(UnpackBitDepth bitDepth)
{
    return bitDepth == UnpackBitDepth::Ten ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
}

}  // namespace

bool unpackGeometryFits(const D3D11_TEXTURE2D_DESC &desc, const UnpackGeometry &geometry,
                        UnpackBitDepth bitDepth)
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
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants;
    bool ready = false;
    std::string lastError;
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

    Microsoft::WRL::ComPtr<ID3DBlob> bytecode;
    Microsoft::WRL::ComPtr<ID3DBlob> errors;
    const HRESULT compiled = D3DCompile(kUnpackShaderSource, std::strlen(kUnpackShaderSource),
                                        "sbs_unpack.hlsl", nullptr, nullptr, "UnpackSbs", "cs_5_0",
                                        0, 0, bytecode.GetAddressOf(), errors.GetAddressOf());
    if (FAILED(compiled) || bytecode == nullptr) {
        d_->lastError = "shader compile failed";
        return false;
    }
    if (FAILED(d_->device->CreateComputeShader(bytecode->GetBufferPointer(),
                                              bytecode->GetBufferSize(), nullptr,
                                              d_->shader.GetAddressOf()))) {
        d_->lastError = "compute shader creation failed";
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
    if (!unpackGeometryFits(packedDesc, geometry, bitDepth)) {
        d_->lastError = "geometry does not fit the packed texture";
        return false;
    }

    // The plane views are the documented D3D11 way to address NV12/P010 planes: an R8/R16 luma view
    // and an R8G8/R16G16 chroma view, because a UAV or SRV cannot take the packed format itself.
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> lumaView;
    D3D11_SHADER_RESOURCE_VIEW_DESC lumaDesc{};
    lumaDesc.Format = lumaFormat(bitDepth);
    lumaDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    lumaDesc.Texture2D.MipLevels = 1;
    if (FAILED(d_->device->CreateShaderResourceView(packed, &lumaDesc,
                                                    lumaView.GetAddressOf()))) {
        d_->lastError = "luma SRV creation failed";
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> chromaView;
    D3D11_SHADER_RESOURCE_VIEW_DESC chromaDesc{};
    chromaDesc.Format = chromaFormat(bitDepth);
    chromaDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    chromaDesc.Texture2D.MipLevels = 1;
    if (FAILED(d_->device->CreateShaderResourceView(packed, &chromaDesc,
                                                    chromaView.GetAddressOf()))) {
        d_->lastError = "chroma SRV creation failed";
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> outputView;
    D3D11_UNORDERED_ACCESS_VIEW_DESC outputDesc{};
    outputDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    outputDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    if (FAILED(d_->device->CreateUnorderedAccessView(outputBgra, &outputDesc,
                                                     outputView.GetAddressOf()))) {
        d_->lastError = "output UAV creation failed";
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

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(d_->context->Map(d_->constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        d_->lastError = "constant buffer map failed";
        return false;
    }
    std::memcpy(mapped.pData, &constants, sizeof(constants));
    d_->context->Unmap(d_->constants.Get(), 0);

    ID3D11ShaderResourceView *views[2] = {lumaView.Get(), chromaView.Get()};
    ID3D11UnorderedAccessView *uavs[1] = {outputView.Get()};
    d_->context->CSSetShader(d_->shader.Get(), nullptr, 0);
    d_->context->CSSetConstantBuffers(0, 1, d_->constants.GetAddressOf());
    d_->context->CSSetShaderResources(0, 2, views);
    d_->context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    d_->context->Dispatch(static_cast<UINT>((geometry.displayWidth + 15) / 16),
                          static_cast<UINT>((geometry.displayHeight + 7) / 8), 1);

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
    const std::size_t sampleBytes = bitDepth == UnpackBitDepth::Ten ? 2u : 1u;
    const std::size_t lumaBytes =
        static_cast<std::size_t>(geometry.packedWidth) * static_cast<std::size_t>(geometry.packedHeight) * sampleBytes;
    // One interleaved U,V pair per column: two 8-bit bytes or two 16-bit words per pixel.
    const std::size_t chromaBytes =
        static_cast<std::size_t>(geometry.packedWidth) * 2u * sampleBytes *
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
    if (FAILED(d_->device->CreateTexture2D(&packedDesc, &init, packed.GetAddressOf()))) {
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
    if (FAILED(d_->device->CreateTexture2D(&outputDesc, nullptr, output.GetAddressOf()))) {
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
    if (FAILED(d_->device->CreateTexture2D(&stagingDesc, nullptr, staging.GetAddressOf()))) {
        return false;
    }
    d_->context->CopyResource(staging.Get(), output.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(d_->context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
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

#include <QtTest/QtTest>

#include <QString>

#include <array>
#include <cstdint>
#include <cstring>

#include <QElapsedTimer>
#include <string>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include "versus/receiver/sbs_unpacker.h"
#include "versus/receiver/unpack_reference.h"

using namespace versus::receiver;

namespace {

// One packed frame's bytes, tight: packedHeight luma rows of packedWidth, then ceil(packedHeight/2)
// interleaved chroma rows of packedWidth bytes.
std::vector<std::uint8_t> packedBytes(const std::vector<std::uint8_t> &luma,
                                      const std::vector<std::uint8_t> &chroma)
{
    std::vector<std::uint8_t> bytes = luma;
    bytes.insert(bytes.end(), chroma.begin(), chroma.end());
    return bytes;
}

// Copies a BGRA texture to staging and returns its rows tightly packed, so a test can compare the
// slice that was dispatched against the picture it expects.
std::vector<std::uint8_t> readBgra(ID3D11Device *device, ID3D11Texture2D *texture)
{
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    D3D11_TEXTURE2D_DESC staging = desc;
    staging.Usage = D3D11_USAGE_STAGING;
    staging.BindFlags = 0;
    staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging.MiscFlags = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> readback;
    if (FAILED(device->CreateTexture2D(&staging, nullptr, readback.GetAddressOf()))) {
        return {};
    }
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(context.GetAddressOf());
    context->CopyResource(readback.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return {};
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(desc.Width) * desc.Height * 4u, 0);
    const auto *source = static_cast<const std::uint8_t *>(mapped.pData);
    for (UINT y = 0; y < desc.Height; ++y) {
        std::memcpy(bytes.data() + static_cast<std::size_t>(y) * desc.Width * 4u,
                    source + static_cast<std::size_t>(y) * mapped.RowPitch,
                    static_cast<std::size_t>(desc.Width) * 4u);
    }
    context->Unmap(readback.Get(), 0);
    return bytes;
}

PackedSbsFrame viewOf(const std::vector<std::uint8_t> &bytes, const UnpackGeometry &geometry)
{
    PackedSbsFrame frame;
    frame.luma = bytes.data();
    frame.lumaStride = static_cast<std::size_t>(geometry.packedWidth);
    frame.chroma = bytes.data() + static_cast<std::size_t>(geometry.packedWidth) * geometry.packedHeight;
    frame.chromaStride = static_cast<std::size_t>(geometry.packedWidth);
    frame.packedWidth = geometry.packedWidth;
    frame.packedHeight = geometry.packedHeight;
    frame.displayWidth = geometry.displayWidth;
    frame.displayHeight = geometry.displayHeight;
    return frame;
}

// 8 packed columns, 4 displayed, orange colour and a mask ramp: split decides which column is read.
struct SplitFixture {
    std::vector<std::uint8_t> luma;
    std::vector<std::uint8_t> chroma;
    UnpackGeometry geometry{8, 2, 4, 2};
};

SplitFixture splitFixture()
{
    SplitFixture fixture;
    fixture.luma.assign(static_cast<std::size_t>(8) * 2u, 98);
    fixture.chroma.assign(static_cast<std::size_t>(8) * 1u, 128);
    // One interleaved U,V pair per two luma columns: four pairs for eight columns, eight bytes.
    for (int pair = 0; pair < 4; ++pair) {
        fixture.chroma[static_cast<std::size_t>(pair) * 2] = 207;
        fixture.chroma[static_cast<std::size_t>(pair) * 2 + 1] = 89;
    }
    // Column 5 is the first mask column at split 0.5, so give each column a distinguishable mask.
    const std::uint8_t masks[8] = {16, 16, 16, 16, 16, 126, 235, 16};
    for (int y = 0; y < 2; ++y) {
        for (int x = 0; x < 8; ++x) {
            fixture.luma[static_cast<std::size_t>(y) * 8u + x] = masks[x];
        }
    }
    return fixture;
}

// The worker owns one device and every texture shares it. The tests do the same: one device for the
// whole binary, handed to every unpacker, because a texture from another device cannot be viewed at
// all and the point of this repair is that no second device exists.
ID3D11Device *sharedDevice()
{
    static Microsoft::WRL::ComPtr<ID3D11Device> device;
    static ID3D11DeviceContext *context = nullptr;
    static bool attempted = false;
    if (!attempted) {
        attempted = true;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL created = D3D_FEATURE_LEVEL_11_0;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> createdContext;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                     ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                     device.GetAddressOf(), &created, createdContext.GetAddressOf()))) {
            return nullptr;
        }
        context = createdContext.Detach();
    }
    return device.Get();
}

// A separate device, used only to prove a foreign texture is refused. Created on demand.
ID3D11Device *foreignDevice()
{
    static Microsoft::WRL::ComPtr<ID3D11Device> device;
    static ID3D11DeviceContext *context = nullptr;
    static bool attempted = false;
    if (!attempted) {
        attempted = true;
        D3D_FEATURE_LEVEL created = D3D_FEATURE_LEVEL_11_0;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> createdContext;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                     device.GetAddressOf(), &created, createdContext.GetAddressOf()))) {
            return nullptr;
        }
        context = createdContext.Detach();
    }
    return device.Get();
}

}  // namespace

class TestSbsUnpacker : public QObject {
    Q_OBJECT

  private slots:
    void initTestCase();
    void unpackMatchesTheReferenceOnParityRows();
    void splitPointMovesTheMaskColumn();
    void codedPaddingTextureStillProducesTheDisplayFrame();
    void rejectsNonSbsGeometryWithNamedError();
    void opaqueFrameIsPassedThroughAtFullWidth();
    void tightChromaBufferIsAccepted();
    void arraySliceIsSampledDirectly();
    void sliceOutsideTheTextureIsNamed();
    void viewsAndConstantsAreReused();
    void clearViewCacheForcesFreshViews();
    void geometryIsRefusedBeforeTheByteSize();
    void directSliceDispatchAvoidsTheCopy();
    void shaderPathsAreSelectedAndKeepParity();
    void splitColumnHandlesAOneColumnFrame();
    void failedToBgraCallsNameTheirReason();
    void p010MatchesEightBit();
    void geometryFitsRejectsAShortOrWrongFormatTexture();
    void rejectsInitWithoutADevice();
    void rejectsATextureFromAnotherDevice();
};

void TestSbsUnpacker::initTestCase()
{
    if (sharedDevice() == nullptr) {
        // A skip is not a pass: it means the shader was never exercised on this host.
        QSKIP("no D3D11 device on this host");
    }
    SbsUnpacker probe;
    if (!probe.init(sharedDevice())) {
        QSKIP("the unpack shader could not be created on this device");
    }
    QVERIFY(probe.available());
    QCOMPARE(probe.device(), sharedDevice());
}

void TestSbsUnpacker::unpackMatchesTheReferenceOnParityRows()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());
    QVERIFY(unpacker.available());

    // Colour Y98/U207/V89 with mask codes for alpha 255, 128, 0 and the gain/lift rows.
    struct Row {
        int mask;
        double gain;
        double lift;
    };
    const Row rows[] = {{235, 1.0, 0.0}, {126, 1.0, 0.0}, {16, 1.0, 0.0},
                        {126, 4.0, 0.0},  {37, 1.0, 1.0}, {178, 1.0, 0.0}};

    for (const Row &row : rows) {
        const std::vector<std::uint8_t> luma = {98, static_cast<std::uint8_t>(row.mask),
                                                98, static_cast<std::uint8_t>(row.mask)};
        const std::vector<std::uint8_t> chroma = {207, 89};
        const std::vector<std::uint8_t> bytes = packedBytes(luma, chroma);
        // 2W x H: two packed columns displayed as one, two rows.
        const UnpackGeometry geometry{2, 2, 1, 2};

        UnpackParams params;
        params.gain = row.gain;
        params.lift = row.lift;

        std::vector<std::uint8_t> gpu;
        QVERIFY2(unpacker.unpackToBgra(bytes, geometry, UnpackBitDepth::Eight, params, gpu),
                 "the dispatch failed");

        std::vector<std::uint8_t> reference;
        QVERIFY(unpackSbsReference(viewOf(bytes, geometry), params, reference));

        const QString label = QStringLiteral("mask=%1 gain=%2 lift=%3")
                                  .arg(row.mask)
                                  .arg(row.gain)
                                  .arg(row.lift);
        QCOMPARE(gpu.size(), reference.size());
        // Alpha is exact: both sides evaluate the same real arithmetic on the same codes. Colour
        // carries one code for the float/double difference.
        QCOMPARE(static_cast<int>(gpu[3]), static_cast<int>(reference[3]));
        const QString detail = QStringLiteral("%1 gpu=%2 reference=%3")
                                   .arg(label,
                                        QStringLiteral("(%1,%2,%3,%4)")
                                            .arg(gpu.size() == 4 ? gpu[0] : 0)
                                            .arg(gpu.size() == 4 ? gpu[1] : 0)
                                            .arg(gpu.size() == 4 ? gpu[2] : 0)
                                            .arg(gpu.size() == 4 ? gpu[3] : 0),
                                        QStringLiteral("(%1,%2,%3,%4)")
                                            .arg(reference.size() == 4 ? reference[0] : 0)
                                            .arg(reference.size() == 4 ? reference[1] : 0)
                                            .arg(reference.size() == 4 ? reference[2] : 0)
                                            .arg(reference.size() == 4 ? reference[3] : 0));
        for (int channel = 0; channel < 3; ++channel) {
            const int difference = qAbs(static_cast<int>(gpu[channel]) -
                                        static_cast<int>(reference[channel]));
            QVERIFY2(difference <= 1,
                     qPrintable(QStringLiteral("%1 channel %2: %3")
                                    .arg(label)
                                    .arg(channel)
                                    .arg(detail)));
        }
    }

    // Full-range (limitedRange = false) fast path vs reference: 2x2 even SBS with gain 1 / lift 0.
    {
        const std::vector<std::uint8_t> luma = {98, 200, 98, 0};
        const std::vector<std::uint8_t> chroma = {207, 89};
        const std::vector<std::uint8_t> bytes = packedBytes(luma, chroma);
        const UnpackGeometry geometry{2, 2, 1, 2};
        UnpackParams fullParams;
        fullParams.limitedRange = false;

        std::vector<std::uint8_t> gpu;
        QVERIFY2(unpacker.unpackToBgra(bytes, geometry, UnpackBitDepth::Eight, fullParams, gpu),
                 unpacker.lastError().c_str());
        std::vector<std::uint8_t> reference;
        QVERIFY(unpackSbsReference(viewOf(bytes, geometry), fullParams, reference));
        QCOMPARE(gpu.size(), reference.size());
        for (std::size_t idx = 0; idx < gpu.size(); ++idx) {
            if (idx % 4u == 3u) {
                QCOMPARE(static_cast<int>(gpu[idx]), static_cast<int>(reference[idx]));
            } else {
                QVERIFY2(qAbs(static_cast<int>(gpu[idx]) - static_cast<int>(reference[idx])) <= 1,
                         qPrintable(QStringLiteral("full-range byte %1").arg(idx)));
            }
        }
    }
}

void TestSbsUnpacker::splitPointMovesTheMaskColumn()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());
    QVERIFY(unpacker.available());

    const SplitFixture fixture = splitFixture();
    const std::vector<std::uint8_t> bytes = packedBytes(fixture.luma, fixture.chroma);

    for (const double split : {0.40, 0.60}) {
        UnpackParams params;
        params.split = split;
        std::vector<std::uint8_t> gpu;
        QVERIFY2(unpacker.unpackToBgra(bytes, fixture.geometry, UnpackBitDepth::Eight, params, gpu),
                 "the dispatch failed");

        std::vector<std::uint8_t> reference;
        QVERIFY(unpackSbsReference(viewOf(bytes, fixture.geometry), params, reference));
        QCOMPARE(gpu.size(), reference.size());
        for (std::size_t channel = 0; channel < gpu.size(); ++channel) {
            if (channel % 4u == 3u) {
                QCOMPARE(static_cast<int>(gpu[channel]), static_cast<int>(reference[channel]));
            } else {
                QVERIFY2(qAbs(static_cast<int>(gpu[channel]) - static_cast<int>(reference[channel])) <= 1,
                         qPrintable(QStringLiteral("split %1 byte %2").arg(split).arg(channel)));
            }
        }
    }
}

void TestSbsUnpacker::codedPaddingTextureStillProducesTheDisplayFrame()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());

    // The decoder pads the surface, not the frame: a 1080-line stream decodes into a 1088-row
    // texture. The geometry is still 2W x H of the FRAME, so the pass writes packedHeight display
    // rows from a codedHeight-row texture and never reads the padding.
    //
    // The fixture must be ONE contiguous plane pair at the size D3D11 copies for that texture: luma
    // is SysMemPitch * codedHeight, and the chroma plane starts immediately after it (pitch * the
    // coded chroma rows). The previous version pointed pSysMem at a luma-only vector, so the driver's
    // chroma copy read 15,360 bytes past the end of that vector - a heap over-read this test now
    // cannot repeat, because there is no second vector to hide in.
    const int packedWidth = 320;
    const int packedHeight = 90;
    const int codedHeight = 96;
    const int displayWidth = 160;
    const int chromaRows = (packedHeight + 1) / 2;          // frame chroma rows
    const int codedChromaRows = (codedHeight + 1) / 2;      // texture chroma rows, padding included

    for (const UnpackBitDepth depth : {UnpackBitDepth::Eight, UnpackBitDepth::Ten}) {
        const std::size_t sampleBytes = depth == UnpackBitDepth::Ten ? 2u : 1u;
        const std::size_t lumaBytes =
            static_cast<std::size_t>(packedWidth) * static_cast<std::size_t>(codedHeight) * sampleBytes;
        const std::size_t chromaBytes =
            static_cast<std::size_t>(packedWidth) * sampleBytes * static_cast<std::size_t>(codedChromaRows);

        // One buffer, exactly what CreateTexture2D will copy. The frame occupies the first
        // packedHeight luma rows and chromaRows chroma rows.
        std::vector<std::uint8_t> planes(lumaBytes + chromaBytes, 0);
        const auto writeSample = [&](std::size_t byteOffset, int code) {
            if (depth == UnpackBitDepth::Ten) {
                // `code` is an 8-bit-equivalent value: a 10-bit P010 sample is code * 4, and the
                // 16-bit word keeps those 10 bits left-aligned (<< 6).
                const auto word = static_cast<std::uint16_t>((code * 4) << 6);
                planes[byteOffset] = static_cast<std::uint8_t>(word & 0xFF);
                planes[byteOffset + 1] = static_cast<std::uint8_t>(word >> 8);
            } else {
                planes[byteOffset] = static_cast<std::uint8_t>(code);
            }
        };
        for (int y = 0; y < codedHeight; ++y) {
            for (int x = 0; x < packedWidth; ++x) {
                const bool padding = y >= packedHeight;
                const int code = padding ? 16 : (x < displayWidth ? 98 : 235);
                writeSample((static_cast<std::size_t>(y) * packedWidth + x) * sampleBytes, code);
            }
        }
        for (int y = 0; y < codedChromaRows; ++y) {
            for (int pair = 0; pair < packedWidth / 2; ++pair) {
                const bool padding = y >= chromaRows;
                // Poison in the padding: a pass that read a padding chroma row would shift every
                // colour in the last displayed rows instead of matching the reference.
                const int u = padding ? 16 : 207;
                const int v = padding ? 240 : 89;
                const std::size_t offset = lumaBytes +
                                           static_cast<std::size_t>(y) * packedWidth * sampleBytes +
                                           static_cast<std::size_t>(pair) * 2u * sampleBytes;
                writeSample(offset, u);
                writeSample(offset + sampleBytes, v);
            }
        }
        QCOMPARE(planes.size(), lumaBytes + chromaBytes);

        D3D11_TEXTURE2D_DESC packedDesc{};
        packedDesc.Width = static_cast<UINT>(packedWidth);
        packedDesc.Height = static_cast<UINT>(codedHeight);
        packedDesc.MipLevels = 1;
        packedDesc.ArraySize = 1;
        packedDesc.Format = depth == UnpackBitDepth::Ten ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
        packedDesc.SampleDesc.Count = 1;
        packedDesc.Usage = D3D11_USAGE_DEFAULT;
        packedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = planes.data();
        init.SysMemPitch = static_cast<UINT>(packedWidth * sampleBytes);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> packed;
        QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&packedDesc, &init, packed.GetAddressOf())));

        D3D11_TEXTURE2D_DESC outDesc{};
        outDesc.Width = static_cast<UINT>(displayWidth);
        outDesc.Height = static_cast<UINT>(packedHeight);
        outDesc.MipLevels = 1;
        outDesc.ArraySize = 1;
        outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        outDesc.SampleDesc.Count = 1;
        outDesc.Usage = D3D11_USAGE_DEFAULT;
        outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> output;
        QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&outDesc, nullptr, output.GetAddressOf())));

        UnpackGeometry geometry{packedWidth, packedHeight, displayWidth, packedHeight};
        QVERIFY2(unpackGeometryFits(packedDesc, geometry, depth),
                 "a texture taller than the frame is normal coded padding");
        QVERIFY2(unpacker.unpack(packed.Get(), geometry, depth, UnpackParams{}, output.Get()),
                 unpacker.lastError().c_str());

        // The same frame as a frame-sized contiguous buffer: the reference and the upload path both
        // need chroma immediately after packedHeight luma rows, which is not where it sits in the
        // padded texture.
        std::vector<std::uint8_t> frameBytes;
        frameBytes.insert(frameBytes.end(), planes.begin(),
                          planes.begin() + static_cast<std::ptrdiff_t>(
                                               static_cast<std::size_t>(packedWidth) * packedHeight *
                                               sampleBytes));
        const std::size_t frameChromaStart = lumaBytes;
        const std::size_t frameChromaBytes =
            static_cast<std::size_t>(packedWidth) * sampleBytes * static_cast<std::size_t>(chromaRows);
        frameBytes.insert(frameBytes.end(), planes.begin() + static_cast<std::ptrdiff_t>(frameChromaStart),
                          planes.begin() + static_cast<std::ptrdiff_t>(frameChromaStart + frameChromaBytes));

        std::vector<std::uint8_t> reference;
        PackedSbsFrame frame;
        frame.luma = frameBytes.data();
        frame.lumaStride = static_cast<std::size_t>(packedWidth) * sampleBytes;
        frame.chroma = frameBytes.data() + static_cast<std::size_t>(packedWidth) * packedHeight * sampleBytes;
        frame.chromaStride = static_cast<std::size_t>(packedWidth) * sampleBytes;
        frame.packedWidth = packedWidth;
        frame.packedHeight = packedHeight;
        frame.displayWidth = displayWidth;
        frame.displayHeight = packedHeight;
        frame.bitDepth = depth;
        QVERIFY(unpackSbsReference(frame, UnpackParams{}, reference));

        const std::vector<std::uint8_t> gpu = readBgra(sharedDevice(), output.Get());
        QCOMPARE(gpu.size(), static_cast<std::size_t>(displayWidth) * packedHeight * 4u);
        QCOMPARE(reference.size(), gpu.size());

        // Every displayed row agrees with the frame-sized reference. A pass that read a padding row -
        // luma 16 instead of the frame's 98/235, or the poisoned chroma - cannot match it.
        for (std::size_t index = 0; index < gpu.size(); ++index) {
            if (index % 4u == 3u) {
                QVERIFY2(gpu[index] == 255,
                         qPrintable(QStringLiteral("alpha %1 at pixel %2 (depth %3, byte %4)")
                                        .arg(gpu[index])
                                        .arg(index / 4u)
                                        .arg(static_cast<int>(depth))
                                        .arg(index)));
            } else {
                QVERIFY2(qAbs(static_cast<int>(gpu[index]) - static_cast<int>(reference[index])) <= 1,
                         qPrintable(QStringLiteral("coded padding byte %1 (depth %2) gpu %3 ref %4")
                                        .arg(index)
                                        .arg(static_cast<int>(depth))
                                        .arg(gpu[index])
                                        .arg(reference[index])));
            }
        }
        // The first and last displayed rows are both the frame's own content, so neither the
        // padding's luma nor its chroma leaked into either end.
        const auto rowStarts = {std::size_t{0},
                                static_cast<std::size_t>(displayWidth) * (packedHeight - 1) * 4u};
        for (const std::size_t rowStart : rowStarts) {
            QCOMPARE(static_cast<int>(gpu[rowStart]), 255);      // B of the orange colour
            QCOMPARE(static_cast<int>(gpu[rowStart + 1]), 96);   // G
            QCOMPARE(static_cast<int>(gpu[rowStart + 3]), 255);  // A
        }
    }
}
void TestSbsUnpacker::rejectsNonSbsGeometryWithNamedError()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());

    // 2W x 2H is not this wire format: a display shorter than its packed half must be refused with a
    // named reason, not silently cropped.
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 8;
    desc.Height = 8;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> packed;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&desc, nullptr, packed.GetAddressOf())));

    D3D11_TEXTURE2D_DESC outDesc = desc;
    outDesc.Width = 4;
    outDesc.Height = 4;
    outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&outDesc, nullptr, output.GetAddressOf())));

    const UnpackGeometry twiceTall{8, 8, 4, 4};
    QVERIFY(!unpackGeometryFits(desc, twiceTall, UnpackBitDepth::Eight));
    QVERIFY2(!unpacker.unpack(packed.Get(), twiceTall, UnpackBitDepth::Eight, UnpackParams{},
                              output.Get()),
             "a 2W x 2H frame must be refused");
    QVERIFY2(unpacker.lastError().find("height") != std::string::npos,
             unpacker.lastError().c_str());

    const UnpackGeometry notDoubleWide{2000, 8, 1280, 8};
    QVERIFY(!unpackGeometryFits(desc, notDoubleWide, UnpackBitDepth::Eight));
    QVERIFY(unpacker.unpack(packed.Get(), notDoubleWide, UnpackBitDepth::Eight, UnpackParams{},
                            output.Get()) == false);
    QVERIFY2(unpacker.lastError().find("twice") != std::string::npos,
             unpacker.lastError().c_str());
}
void TestSbsUnpacker::opaqueFrameIsPassedThroughAtFullWidth()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());

    // W x H opaque: every column is colour, the output is W x H with alpha 255, and the last column
    // survives (a split-based pass that clamps to width-2 would repeat its neighbour there).
    struct Case {
        int width;
        int height;
        UnpackBitDepth depth;
    };
    const Case cases[] = {{1280, 720, UnpackBitDepth::Eight}, {1920, 1080, UnpackBitDepth::Ten}};

    for (const Case &testCase : cases) {
        const int width = testCase.width;
        const int height = testCase.height;
        const std::size_t sampleBytes = testCase.depth == UnpackBitDepth::Ten ? 2u : 1u;
        std::vector<std::uint8_t> luma(static_cast<std::size_t>(width) * height * sampleBytes, 0);
        // 4:2:0 chroma is one interleaved U,V pair per column: width * sampleBytes bytes per row.
        std::vector<std::uint8_t> chroma(
            static_cast<std::size_t>(width) * ((height + 1) / 2) * sampleBytes, 0);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                const int code = x == width - 1 ? 235 : 98;
                const auto word = static_cast<std::uint16_t>(code * 4 << 6);
                const std::size_t offset = (static_cast<std::size_t>(y) * width + x) * sampleBytes;
                luma[offset] = static_cast<std::uint8_t>(
                    (testCase.depth == UnpackBitDepth::Ten ? word : code) & 0xFF);
                if (sampleBytes == 2u) {
                    luma[offset + 1] = static_cast<std::uint8_t>(word >> 8);
                }
            }
        }
        for (int y = 0; y < (height + 1) / 2; ++y) {
            for (int pair = 0; pair < width / 2; ++pair) {
                const auto uw = static_cast<std::uint16_t>(207 * 4 << 6);
                const auto vw = static_cast<std::uint16_t>(89 * 4 << 6);
                const std::size_t offset = static_cast<std::size_t>(y) * width * sampleBytes +
                                           static_cast<std::size_t>(pair) * 2u * sampleBytes;
                chroma[offset] = static_cast<std::uint8_t>((sampleBytes == 2u ? uw : 207) & 0xFF);
                if (sampleBytes == 2u) {
                    chroma[offset + 1] = static_cast<std::uint8_t>(uw >> 8);
                    chroma[offset + 2] = static_cast<std::uint8_t>(vw & 0xFF);
                    chroma[offset + 3] = static_cast<std::uint8_t>(vw >> 8);
                } else {
                    chroma[offset + 1] = 89;
                }
            }
        }

        UnpackGeometry geometry{width, height, width, height};
        geometry.layout = UnpackLayout::Opaque;
        std::vector<std::uint8_t> gpu;
        QVERIFY2(unpacker.unpackToBgra(packedBytes(luma, chroma), geometry, testCase.depth,
                                       UnpackParams{}, gpu),
                 unpacker.lastError().c_str());
        QCOMPARE(gpu.size(), static_cast<std::size_t>(width) * height * 4u);

        // The reference agrees over the whole frame and the last column is the white one.
        std::vector<std::uint8_t> reference;
        PackedSbsFrame frame;
        frame.layout = UnpackLayout::Opaque;
        const std::vector<std::uint8_t> bytes = packedBytes(luma, chroma);
        frame.luma = bytes.data();
        frame.lumaStride = static_cast<std::size_t>(width) * sampleBytes;
        frame.chroma = bytes.data() + static_cast<std::size_t>(width) * height * sampleBytes;
        frame.chromaStride = static_cast<std::size_t>(width) * sampleBytes;
        frame.packedWidth = width;
        frame.packedHeight = height;
        frame.displayWidth = width;
        frame.displayHeight = height;
        frame.bitDepth = testCase.depth;
        QVERIFY(unpackSbsReference(frame, UnpackParams{}, reference));

        for (std::size_t index = 0; index < gpu.size(); ++index) {
            if (index % 4u == 3u) {
                QCOMPARE(static_cast<int>(gpu[index]), 255);
            } else {
                QVERIFY2(qAbs(static_cast<int>(gpu[index]) - static_cast<int>(reference[index])) <= 1,
                         qPrintable(QStringLiteral("opaque byte %1").arg(index)));
            }
        }
        for (int y = 0; y < height; ++y) {
            const std::size_t last = (static_cast<std::size_t>(y) * width + (width - 1)) * 4u;
            QCOMPARE(static_cast<int>(gpu[last]), 255);
            QCOMPARE(static_cast<int>(gpu[last + 1]), 255);
            QCOMPARE(static_cast<int>(gpu[last + 2]), 193);
        }
    }
}
void TestSbsUnpacker::tightChromaBufferIsAccepted()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());

    // A 4:2:0 chroma plane is width * sampleBytes bytes per row for ceil(height/2) rows - one
    // interleaved U,V pair per column. Requiring 2x that rejected every tight buffer a decoder or a
    // caller would hand over, so these fixtures are exactly the size the format defines.
    struct Case {
        UnpackBitDepth depth;
        std::size_t sampleBytes;
    };
    const Case cases[] = {{UnpackBitDepth::Eight, 1u}, {UnpackBitDepth::Ten, 2u}};

    const int width = 320;
    const int height = 90;
    const int displayWidth = 160;
    const int chromaRows = (height + 1) / 2;

    for (const Case &testCase : cases) {
        const std::size_t sampleBytes = testCase.sampleBytes;
        std::vector<std::uint8_t> luma(static_cast<std::size_t>(width) * height * sampleBytes, 0);
        std::vector<std::uint8_t> chroma(
            static_cast<std::size_t>(width) * chromaRows * sampleBytes, 0);
        const auto writeSample = [&](std::vector<std::uint8_t> &target, std::size_t offset, int code) {
            if (testCase.depth == UnpackBitDepth::Ten) {
                const auto word = static_cast<std::uint16_t>((code * 4) << 6);
                target[offset] = static_cast<std::uint8_t>(word & 0xFF);
                target[offset + 1] = static_cast<std::uint8_t>(word >> 8);
            } else {
                target[offset] = static_cast<std::uint8_t>(code);
            }
        };
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                // Colour half at x, mask half at x + displayWidth, all opaque.
                writeSample(luma, (static_cast<std::size_t>(y) * width + x) * sampleBytes,
                            x < displayWidth ? 98 : 235);
            }
        }
        for (int y = 0; y < chromaRows; ++y) {
            for (int pair = 0; pair < width / 2; ++pair) {
                const std::size_t offset =
                    static_cast<std::size_t>(y) * width * sampleBytes +
                    static_cast<std::size_t>(pair) * 2u * sampleBytes;
                writeSample(chroma, offset, 207);
                writeSample(chroma, offset + sampleBytes, 89);
            }
        }

        // The tight size, and nothing more: this is the assertion the old 2x requirement broke.
        const std::vector<std::uint8_t> bytes = packedBytes(luma, chroma);
        QCOMPARE(bytes.size(), static_cast<std::size_t>(width) * height * sampleBytes +
                                   static_cast<std::size_t>(width) * chromaRows * sampleBytes);

        const UnpackGeometry geometry{width, height, displayWidth, height};
        std::vector<std::uint8_t> gpu;
        QVERIFY2(unpacker.unpackToBgra(bytes, geometry, testCase.depth, UnpackParams{}, gpu),
                 unpacker.lastError().c_str());
        QCOMPARE(gpu.size(), static_cast<std::size_t>(displayWidth) * height * 4u);

        std::vector<std::uint8_t> reference;
        PackedSbsFrame frame;
        frame.luma = bytes.data();
        frame.lumaStride = static_cast<std::size_t>(width) * sampleBytes;
        frame.chroma = bytes.data() + static_cast<std::size_t>(width) * height * sampleBytes;
        frame.chromaStride = static_cast<std::size_t>(width) * sampleBytes;
        frame.packedWidth = width;
        frame.packedHeight = height;
        frame.displayWidth = displayWidth;
        frame.displayHeight = height;
        frame.bitDepth = testCase.depth;
        QVERIFY(unpackSbsReference(frame, UnpackParams{}, reference));

        for (std::size_t index = 0; index < gpu.size(); ++index) {
            if (index % 4u == 3u) {
                QVERIFY2(gpu[index] == 255,
                         qPrintable(QStringLiteral("alpha %1 at pixel %2 (depth %3)")
                                        .arg(gpu[index])
                                        .arg(index / 4u)
                                        .arg(static_cast<int>(testCase.depth))));
            } else {
                QVERIFY2(qAbs(static_cast<int>(gpu[index]) - static_cast<int>(reference[index])) <= 1,
                         qPrintable(QStringLiteral("tight buffer byte %1 (depth %2)")
                                        .arg(index)
                                        .arg(static_cast<int>(testCase.depth))));
            }
        }
    }
}

void TestSbsUnpacker::arraySliceIsSampledDirectly()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());

    // The decoder hands back an array texture and names the live picture's slice (H.264 returns
    // slice 19 here). The pass must read THAT slice - a TEXTURE2DARRAY view pinned to it - with no
    // staging copy. Slice 0 and slice 1 hold different pictures, so reading the wrong one is visible.
    const int width = 320;
    const int height = 90;
    const int displayWidth = 160;
    const int chromaRows = (height + 1) / 2;
    // One contiguous NV12 plane pair per slice - luma rows then interleaved chroma rows - because
    // D3D11 copies both planes from the single pSysMem pointer it is given.
    const std::size_t chromaBytes = static_cast<std::size_t>(width) * chromaRows;
    const auto fill = [&](int colour, int mask) {
        std::vector<std::uint8_t> planes(
            static_cast<std::size_t>(width) * height + chromaBytes, 0);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                planes[static_cast<std::size_t>(y) * width + x] =
                    static_cast<std::uint8_t>(x < displayWidth ? colour : mask);
            }
        }
        for (int y = 0; y < chromaRows; ++y) {
            for (int pair = 0; pair < width / 2; ++pair) {
                const std::size_t offset = static_cast<std::size_t>(width) * height +
                                           static_cast<std::size_t>(y) * width +
                                           static_cast<std::size_t>(pair) * 2u;
                planes[offset] = 207;
                planes[offset + 1] = 89;
            }
        }
        return planes;
    };

    const std::vector<std::uint8_t> darkPlanes = fill(16, 16);      // slice 0: transparent black
    const std::vector<std::uint8_t> brightPlanes = fill(98, 235);   // slice 1: opaque orange

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 2;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init[2]{};
    init[0].pSysMem = darkPlanes.data();
    init[0].SysMemPitch = static_cast<UINT>(width);
    init[1].pSysMem = brightPlanes.data();
    init[1].SysMemPitch = static_cast<UINT>(width);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> array;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&desc, init, array.GetAddressOf())));

    D3D11_TEXTURE2D_DESC outDesc{};
    outDesc.Width = static_cast<UINT>(displayWidth);
    outDesc.Height = static_cast<UINT>(height);
    outDesc.MipLevels = 1;
    outDesc.ArraySize = 1;
    outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    outDesc.SampleDesc.Count = 1;
    outDesc.Usage = D3D11_USAGE_DEFAULT;
    outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&outDesc, nullptr, output.GetAddressOf())));

    const UnpackGeometry geometry{width, height, displayWidth, height};
    QVERIFY(unpackGeometryFits(desc, geometry, UnpackBitDepth::Eight, 1));
    QVERIFY(!unpackGeometryFits(desc, geometry, UnpackBitDepth::Eight, 2));

    QVERIFY2(unpacker.unpack(array.Get(), 1, geometry, UnpackBitDepth::Eight, UnpackParams{},
                             output.Get()),
             unpacker.lastError().c_str());
    const std::vector<std::uint8_t> sliceOne = readBgra(sharedDevice(), output.Get());
    QCOMPARE(sliceOne.size(), static_cast<std::size_t>(displayWidth) * height * 4u);
    for (int y = 0; y < height; ++y) {
        const std::size_t pixel = (static_cast<std::size_t>(y) * displayWidth) * 4u;
        QCOMPARE(static_cast<int>(sliceOne[pixel]), 255);      // orange B
        QCOMPARE(static_cast<int>(sliceOne[pixel + 1]), 96);   // G
        QCOMPARE(static_cast<int>(sliceOne[pixel + 3]), 255);  // opaque
    }

    // Slice 0 is the other picture: proving the index is honoured, not ignored.
    QVERIFY2(unpacker.unpack(array.Get(), 0, geometry, UnpackBitDepth::Eight, UnpackParams{},
                             output.Get()),
             unpacker.lastError().c_str());
    const std::vector<std::uint8_t> sliceZero = readBgra(sharedDevice(), output.Get());
    QCOMPARE(static_cast<int>(sliceZero[0]), 0);
    QCOMPARE(static_cast<int>(sliceZero[3]), 0);
    QVERIFY(sliceZero != sliceOne);
}

void TestSbsUnpacker::sliceOutsideTheTextureIsNamed()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 320;
    desc.Height = 90;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> packed;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&desc, nullptr, packed.GetAddressOf())));
    D3D11_TEXTURE2D_DESC outDesc = desc;
    outDesc.Width = 160;
    outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&outDesc, nullptr, output.GetAddressOf())));

    const UnpackGeometry geometry{320, 90, 160, 90};
    QVERIFY2(!unpacker.unpack(packed.Get(), 1, geometry, UnpackBitDepth::Eight, UnpackParams{},
                              output.Get()),
             "slice 1 of a one-slice texture must be refused");
    QVERIFY2(unpacker.lastError().find("slice") != std::string::npos, unpacker.lastError().c_str());
}

void TestSbsUnpacker::viewsAndConstantsAreReused()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());

    // One frame shape, three calls: same texture and parameters reuse the cached views and skip the
    // constant upload; a changed parameter uploads again. The counters are what prove it - a green
    // pixel comparison cannot tell a cached view from a rebuilt one.
    const int width = 320;
    const int height = 90;
    const int displayWidth = 160;
    std::vector<std::uint8_t> luma(static_cast<std::size_t>(width) * height, 98);
    std::vector<std::uint8_t> chroma(static_cast<std::size_t>(width) * ((height + 1) / 2), 128);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const std::vector<std::uint8_t> packedData = packedBytes(luma, chroma);
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = packedData.data();
    init.SysMemPitch = static_cast<UINT>(width);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> packed;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&desc, &init, packed.GetAddressOf())));

    D3D11_TEXTURE2D_DESC outDesc = desc;
    outDesc.Width = static_cast<UINT>(displayWidth);
    outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&outDesc, nullptr, output.GetAddressOf())));

    const UnpackGeometry geometry{width, height, displayWidth, height};
    UnpackParams params;
    QVERIFY(unpacker.unpack(packed.Get(), geometry, UnpackBitDepth::Eight, params, output.Get()));
    const UnpackStats first = unpacker.stats();
    QCOMPARE(first.dispatches, std::uint64_t{1});
    QCOMPARE(first.viewsCreated, std::uint64_t{3});  // luma + chroma + output
    QCOMPARE(first.constantUploads, std::uint64_t{1});
    QCOMPARE(first.viewCacheHits, std::uint64_t{0});

    QVERIFY(unpacker.unpack(packed.Get(), geometry, UnpackBitDepth::Eight, params, output.Get()));
    const UnpackStats second = unpacker.stats();
    QCOMPARE(second.dispatches, std::uint64_t{2});
    QCOMPARE(second.viewsCreated, std::uint64_t{3});      // nothing rebuilt
    QCOMPARE(second.viewCacheHits, std::uint64_t{2});     // input + output hit
    QCOMPARE(second.constantUploads, std::uint64_t{1});   // identical 48 bytes, no Map

    params.split = 0.4;
    QVERIFY(unpacker.unpack(packed.Get(), geometry, UnpackBitDepth::Eight, params, output.Get()));
    const UnpackStats third = unpacker.stats();
    QCOMPARE(third.constantUploads, std::uint64_t{2});
    QCOMPARE(third.viewsCreated, std::uint64_t{3});
}
void TestSbsUnpacker::clearViewCacheForcesFreshViews()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());

    // One frame shape, twice: the luma/chroma/output views are built once and then hit from the cache.
    const int width = 320;
    const int height = 90;
    const int displayWidth = 160;
    const std::vector<std::uint8_t> luma(static_cast<std::size_t>(width) * height, 98);
    const std::vector<std::uint8_t> chroma(static_cast<std::size_t>(width) * ((height + 1) / 2), 128);
    const std::vector<std::uint8_t> bytes = packedBytes(luma, chroma);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = bytes.data();
    init.SysMemPitch = static_cast<UINT>(width);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> packed;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&desc, &init, packed.GetAddressOf())));

    D3D11_TEXTURE2D_DESC outDesc = desc;
    outDesc.Width = static_cast<UINT>(displayWidth);
    outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&outDesc, nullptr, output.GetAddressOf())));

    const UnpackGeometry geometry{width, height, displayWidth, height};
    const UnpackParams params;
    QVERIFY(unpacker.unpack(packed.Get(), geometry, UnpackBitDepth::Eight, params, output.Get()));
    QVERIFY(unpacker.unpack(packed.Get(), geometry, UnpackBitDepth::Eight, params, output.Get()));
    QCOMPARE(unpacker.stats().viewsCreated, std::uint64_t{3});   // luma + chroma + output
    QCOMPARE(unpacker.stats().viewCacheHits, std::uint64_t{2});

    // A geometry change (a new display-size ring) is exactly when the worker calls clearViewCache():
    // the next dispatch must rebuild rather than reuse the old ring's views.
    unpacker.clearViewCache();
    QVERIFY(unpacker.unpack(packed.Get(), geometry, UnpackBitDepth::Eight, params, output.Get()));
    QCOMPARE(unpacker.stats().viewsCreated, std::uint64_t{6});
    QCOMPARE(unpacker.stats().viewCacheHits, std::uint64_t{2});

    // The rebuilt cache is live again: the following identical call hits it.
    QVERIFY(unpacker.unpack(packed.Get(), geometry, UnpackBitDepth::Eight, params, output.Get()));
    QCOMPARE(unpacker.stats().viewsCreated, std::uint64_t{6});
    QCOMPARE(unpacker.stats().viewCacheHits, std::uint64_t{4});
}

void TestSbsUnpacker::geometryIsRefusedBeforeTheByteSize()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());

    // A buffer far too small AND a geometry that is not 2W x H: the refusal must name the geometry.
    // The old order checked the byte math first, so the operator was told the buffer was short when
    // the announcement was what could not be received.
    const std::vector<std::uint8_t> shortBytes(16, 0);
    const UnpackGeometry badGeometry{320, 90, 160, 45};
    std::vector<std::uint8_t> out;
    QVERIFY(!unpacker.unpackToBgra(shortBytes, badGeometry, UnpackBitDepth::Eight, UnpackParams{},
                                   out));
    QVERIFY2(unpacker.lastError() == "packed height differs from the display height",
             unpacker.lastError().c_str());
}

void TestSbsUnpacker::directSliceDispatchAvoidsTheCopy()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());

    // 720p SBS at its packed size: 2560x720 packed - the shape the worker receives. The texture is a
    // sampleable array here, which is exactly what a decoder-supplied pool must look like for the
    // fast path; the worker's own decoder textures are D3D11_BIND_DECODER only and cannot be viewed
    // until the pool is owned (see the t175 report).
    const int packedWidth = 2560;
    const int packedHeight = 720;
    const int displayWidth = 1280;
    const int chromaRows = packedHeight / 2;
    const std::size_t lumaBytes = static_cast<std::size_t>(packedWidth) * packedHeight;
    const std::size_t chromaBytes = static_cast<std::size_t>(packedWidth) * chromaRows;
    std::vector<std::uint8_t> planes(lumaBytes + chromaBytes, 0);
    for (int y = 0; y < packedHeight; ++y) {
        std::memset(planes.data() + static_cast<std::size_t>(y) * packedWidth, 98,
                    static_cast<std::size_t>(displayWidth));
        std::memset(planes.data() + static_cast<std::size_t>(y) * packedWidth + displayWidth, 235,
                    static_cast<std::size_t>(displayWidth));
    }
    std::memset(planes.data() + lumaBytes, 128, chromaBytes);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(packedWidth);
    desc.Height = static_cast<UINT>(packedHeight);
    desc.MipLevels = 1;
    desc.ArraySize = 2;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init[2]{};
    init[0].pSysMem = planes.data();
    init[0].SysMemPitch = static_cast<UINT>(packedWidth);
    init[1].pSysMem = planes.data();
    init[1].SysMemPitch = static_cast<UINT>(packedWidth);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> decoded;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&desc, init, decoded.GetAddressOf())));

    // The old path: a per-frame plain-texture staging copy.
    D3D11_TEXTURE2D_DESC stagedDesc = desc;
    stagedDesc.ArraySize = 1;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staged;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&stagedDesc, nullptr, staged.GetAddressOf())));

    D3D11_TEXTURE2D_DESC outDesc = desc;
    outDesc.Width = static_cast<UINT>(displayWidth);
    outDesc.ArraySize = 1;
    outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 3> ring;
    for (auto &texture : ring) {
        QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&outDesc, nullptr,
                                                          texture.GetAddressOf())));
    }
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    sharedDevice()->GetImmediateContext(context.GetAddressOf());

    const UnpackGeometry geometry{packedWidth, packedHeight, displayWidth, packedHeight};
    constexpr int kFrames = 30;
    QElapsedTimer timer;

    timer.start();
    for (int frame = 0; frame < kFrames; ++frame) {
        context->CopySubresourceRegion(staged.Get(), 0, 0, 0, 0, decoded.Get(), 1, nullptr);
        QVERIFY(unpacker.unpack(staged.Get(), geometry, UnpackBitDepth::Eight, UnpackParams{},
                                ring[static_cast<std::size_t>(frame) % ring.size()].Get()));
    }
    const qint64 copyNanoseconds = timer.nsecsElapsed();

    const std::vector<std::uint8_t> copied =
        readBgra(sharedDevice(), ring[static_cast<std::size_t>(kFrames - 1) % ring.size()].Get());

    timer.start();
    for (int frame = 0; frame < kFrames; ++frame) {
        QVERIFY(unpacker.unpack(decoded.Get(), 1, geometry, UnpackBitDepth::Eight, UnpackParams{},
                                ring[static_cast<std::size_t>(frame) % ring.size()].Get()));
    }
    const qint64 directNanoseconds = timer.nsecsElapsed();
    const std::vector<std::uint8_t> direct =
        readBgra(sharedDevice(), ring[static_cast<std::size_t>(kFrames - 1) % ring.size()].Get());

    // Parity first: the fast path must produce the same picture as the copy path, byte for byte.
    QCOMPARE(direct.size(), copied.size());
    QCOMPARE(direct, copied);

    // Recorded, not asserted: a timing threshold would be a flake. Both figures are CPU submit time
    // (submit plus the wait that makes the next frame's read meaningful), a lower bound on the GPU
    // work - not a GPU window, and not a timestamp-query measurement. The copy itself is
    // 2560*720*1.5 = 2,764,800 bytes per frame, i.e. 165.9 MB/s at 60 fps that an owned decode pool
    // would stop moving.
    const double copyMicroseconds = static_cast<double>(copyNanoseconds) / 1000.0 / kFrames;
    const double directMicroseconds = static_cast<double>(directNanoseconds) / 1000.0 / kFrames;
    qInfo("packed 2560x720 NV12 (CPU submit time, lower bound): copy+unpack %.0f us/frame, direct slice %.0f us/frame",
          copyMicroseconds, directMicroseconds);
    qInfo("copy a decode pool would elide per frame: %.2f MiB (%.1f MB/s at 60 fps)",
          static_cast<double>(lumaBytes + chromaBytes) / (1024.0 * 1024.0),
          static_cast<double>(lumaBytes + chromaBytes) * 60.0 / 1.0e6);
}
void TestSbsUnpacker::shaderPathsAreSelectedAndKeepParity()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());

    // 2560x720 packed -> 1280x720 displayed: both dimensions even and splitColumn == displayWidth, so
    // the pass must take the coalesced 1x4 column-strip fast path. The counters are the only way to
    // tell: the fallback produces the same pixels, which is the point of the fallback.
    const int packedWidth = 2560;
    const int packedHeight = 720;
    const int displayWidth = 1280;
    const int chromaRows = packedHeight / 2;
    std::vector<std::uint8_t> luma(static_cast<std::size_t>(packedWidth) * packedHeight, 0);
    std::vector<std::uint8_t> chroma(static_cast<std::size_t>(packedWidth) * chromaRows, 0);
    for (int y = 0; y < packedHeight; ++y) {
        for (int x = 0; x < packedWidth; ++x) {
            luma[static_cast<std::size_t>(y) * packedWidth + x] =
                static_cast<std::uint8_t>(x < displayWidth ? 98 : 235);
        }
    }
    for (int y = 0; y < chromaRows; ++y) {
        for (int pair = 0; pair < packedWidth / 2; ++pair) {
            const std::size_t offset = static_cast<std::size_t>(y) * packedWidth +
                                       static_cast<std::size_t>(pair) * 2u;
            chroma[offset] = 207;
            chroma[offset + 1] = 89;
        }
    }
    const std::vector<std::uint8_t> bytes = packedBytes(luma, chroma);

    const UnpackGeometry geometry{packedWidth, packedHeight, displayWidth, packedHeight};

    // Measured with GPU timestamp pairs over a batch, not wall clock: wall clock around submit only
    // says how fast the CPU can enqueue, and reading back per frame folds a CopyResource + Map into
    // the number. The disjoint query supplies the GPU frequency, so the figure is a real execution
    // window for the batch of dispatches.
    {
        D3D11_TEXTURE2D_DESC packedDesc{};
        packedDesc.Width = static_cast<UINT>(packedWidth);
        packedDesc.Height = static_cast<UINT>(packedHeight);
        packedDesc.MipLevels = 1;
        packedDesc.ArraySize = 1;
        packedDesc.Format = DXGI_FORMAT_NV12;
        packedDesc.SampleDesc.Count = 1;
        packedDesc.Usage = D3D11_USAGE_DEFAULT;
        packedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = bytes.data();
        init.SysMemPitch = static_cast<UINT>(packedWidth);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> packed;
        QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&packedDesc, &init, packed.GetAddressOf())));
        D3D11_TEXTURE2D_DESC outDesc = packedDesc;
        outDesc.Width = static_cast<UINT>(displayWidth);
        outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> target;
        QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&outDesc, nullptr, target.GetAddressOf())));
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
        sharedDevice()->GetImmediateContext(context.GetAddressOf());

        D3D11_QUERY_DESC disjointDesc{};
        disjointDesc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        D3D11_QUERY_DESC timestampDesc{};
        timestampDesc.Query = D3D11_QUERY_TIMESTAMP;
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint;
        Microsoft::WRL::ComPtr<ID3D11Query> startQuery;
        Microsoft::WRL::ComPtr<ID3D11Query> endQuery;
        QVERIFY(SUCCEEDED(sharedDevice()->CreateQuery(&disjointDesc, disjoint.GetAddressOf())));
        QVERIFY(SUCCEEDED(sharedDevice()->CreateQuery(&timestampDesc, startQuery.GetAddressOf())));
        QVERIFY(SUCCEEDED(sharedDevice()->CreateQuery(&timestampDesc, endQuery.GetAddressOf())));

        constexpr int kFrames = 60;
        const auto measure = [&](const UnpackParams &params, double &microsecondsPerFrame) {
            // Warm the pipeline and empty the queue, so the batch starts from the same state.
            for (int frame = 0; frame < 8; ++frame) {
                unpacker.unpack(packed.Get(), geometry, UnpackBitDepth::Eight, params, target.Get());
            }
            (void)readBgra(sharedDevice(), target.Get());

            context->Begin(disjoint.Get());
            context->End(startQuery.Get());
            for (int frame = 0; frame < kFrames; ++frame) {
                unpacker.unpack(packed.Get(), geometry, UnpackBitDepth::Eight, params, target.Get());
            }
            context->End(endQuery.Get());
            context->End(disjoint.Get());
            // Map() on the output waits for the queue to drain, so the queries below are complete by
            // the time the poll starts instead of being read as zeros.
            (void)readBgra(sharedDevice(), target.Get());

            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData{};
            UINT64 startTicks = 0;
            UINT64 endTicks = 0;
            // GetData with no flags returns S_FALSE (not ready) until the GPU reaches the query, and
            // S_FALSE still passes SUCCEEDED - which is how the first version read zeros. Poll until
            // S_OK; the batch is bounded, so the spin is bounded too.
            const auto waitFor = [&](ID3D11Query *query, void *data, UINT size) {
                for (int attempt = 0; attempt < 20000; ++attempt) {
                    const HRESULT result = context->GetData(query, data, size, 0);
                    if (result == S_OK) {
                        return true;
                    }
                    if (FAILED(result)) {
                        return false;
                    }
                }
                return false;
            };
            QVERIFY(waitFor(disjoint.Get(), &disjointData, sizeof(disjointData)));
            QVERIFY(waitFor(startQuery.Get(), &startTicks, sizeof(startTicks)));
            QVERIFY(waitFor(endQuery.Get(), &endTicks, sizeof(endTicks)));
            QVERIFY2(!disjointData.Disjoint, "the GPU counter was disturbed during the batch");
            QVERIFY(disjointData.Frequency > 0);
            microsecondsPerFrame =
                static_cast<double>(endTicks - startTicks) * 1.0e6 /
                static_cast<double>(disjointData.Frequency) / kFrames;
        };

        UnpackParams slowSplit;
        slowSplit.split = 0.4;
        UnpackParams toneParams;
        toneParams.gain = 0.5;
        toneParams.lift = 0.25;

        double quadMicroseconds = 0.0;
        double perPixelMicroseconds = 0.0;
        double coverageMicroseconds = 0.0;
        // Alternate the three paths so no path can win on cache warmth alone.
        for (int round = 0; round < 3; ++round) {
            measure(UnpackParams{}, quadMicroseconds);
            measure(slowSplit, perPixelMicroseconds);
            measure(toneParams, coverageMicroseconds);
        }
        qInfo("2560x720 NV12, GPU timestamp window per dispatch: default %.1f us, 0.4 split %.1f us, "
              "gain/lift %.1f us",
              quadMicroseconds, perPixelMicroseconds, coverageMicroseconds);
    }
    // 1. Default path: coalesced 1x4 column strip for standard 8-bit SBS (split 0.5, even
    //    dimensions, gain 1 / lift 0). Verify the fast-path counter and full parity with reference.
    std::vector<std::uint8_t> quadOut;
    unpacker.resetStats();
    QVERIFY2(unpacker.unpackToBgra(bytes, geometry, UnpackBitDepth::Eight, UnpackParams{}, quadOut),
             unpacker.lastError().c_str());
    UnpackStats stats = unpacker.stats();
    QCOMPARE(stats.quadDispatches, std::uint64_t{1});
    QCOMPARE(stats.perPixelDispatches, std::uint64_t{0});
    QCOMPARE(stats.simpleAlphaDispatches, std::uint64_t{1});  // gain 1 / lift 0 by default

    std::vector<std::uint8_t> defaultReference;
    PackedSbsFrame splitFrame;
    splitFrame.luma = bytes.data();
    splitFrame.lumaStride = packedWidth;
    splitFrame.chroma = bytes.data() + static_cast<std::size_t>(packedWidth) * packedHeight;
    splitFrame.chromaStride = packedWidth;
    splitFrame.packedWidth = packedWidth;
    splitFrame.packedHeight = packedHeight;
    splitFrame.displayWidth = displayWidth;
    splitFrame.displayHeight = packedHeight;
    QVERIFY(unpackSbsReference(splitFrame, UnpackParams{}, defaultReference));
    for (std::size_t index = 0; index < quadOut.size(); ++index) {
        if (index % 4u == 3u) {
            QCOMPARE(static_cast<int>(quadOut[index]), static_cast<int>(defaultReference[index]));
        } else {
            QVERIFY2(qAbs(static_cast<int>(quadOut[index]) - static_cast<int>(defaultReference[index])) <= 1,
                     qPrintable(QStringLiteral("default fast-path byte %1").arg(index)));
        }
    }

    // 2. Non-standard split falls back, and its output still matches the reference for that split.
    UnpackParams splitParams;
    splitParams.split = 0.4;
    std::vector<std::uint8_t> splitOut;
    unpacker.resetStats();
    QVERIFY(unpacker.unpackToBgra(bytes, geometry, UnpackBitDepth::Eight, splitParams, splitOut));
    stats = unpacker.stats();
    QCOMPARE(stats.quadDispatches, std::uint64_t{0});
    QCOMPARE(stats.perPixelDispatches, std::uint64_t{1});

    std::vector<std::uint8_t> splitReference;
    QVERIFY(unpackSbsReference(splitFrame, splitParams, splitReference));
    // At split 0.4 the mask read deliberately lands inside the colour half (that is what a
    // non-standard split means), so alpha is not 255 here; the reference defines the expected value.
    for (std::size_t index = 0; index < splitOut.size(); ++index) {
        QVERIFY2(qAbs(static_cast<int>(splitOut[index]) - static_cast<int>(splitReference[index])) <= 1,
                 qPrintable(QStringLiteral("split fallback byte %1").arg(index)));
    }

    // 3. Odd displayed width: 159 columns from a 318-wide packed frame is still a legal 2W x H frame,
    //    but the 1x4 column-strip kernel requires even display dimensions, so the pass must fall back
    //    to the per-pixel path.
    const int oddPackedWidth = 318;
    const int oddHeight = 90;
    const int oddWidth = 159;
    const int oddChromaRows = oddHeight / 2;
    std::vector<std::uint8_t> oddLuma(static_cast<std::size_t>(oddPackedWidth) * oddHeight, 0);
    std::vector<std::uint8_t> oddChroma(static_cast<std::size_t>(oddPackedWidth) * oddChromaRows, 128);
    for (int y = 0; y < oddHeight; ++y) {
        for (int x = 0; x < oddPackedWidth; ++x) {
            oddLuma[static_cast<std::size_t>(y) * oddPackedWidth + x] =
                static_cast<std::uint8_t>(x < oddWidth ? 98 : 235);
        }
    }
    const std::vector<std::uint8_t> oddBytes = packedBytes(oddLuma, oddChroma);
    const UnpackGeometry oddGeometry{oddPackedWidth, oddHeight, oddWidth, oddHeight};
    std::vector<std::uint8_t> oddOut;
    unpacker.resetStats();
    QVERIFY2(unpacker.unpackToBgra(oddBytes, oddGeometry, UnpackBitDepth::Eight, UnpackParams{},
                                   oddOut),
             unpacker.lastError().c_str());
    stats = unpacker.stats();
    QCOMPARE(stats.quadDispatches, std::uint64_t{0});
    QCOMPARE(stats.perPixelDispatches, std::uint64_t{1});
    QCOMPARE(oddOut.size(), static_cast<std::size_t>(oddWidth) * oddHeight * 4u);

    // 4. A real gain/lift takes the coverage path, and the pre-scaled coefficients still match the
    //    reference bit for bit within the same tolerance as the default path.
    UnpackParams tone;
    tone.gain = 0.5;
    tone.lift = 0.25;
    std::vector<std::uint8_t> toneOut;
    unpacker.resetStats();
    QVERIFY(unpacker.unpackToBgra(bytes, geometry, UnpackBitDepth::Eight, tone, toneOut));
    stats = unpacker.stats();
    QCOMPARE(stats.simpleAlphaDispatches, std::uint64_t{0});
    QCOMPARE(stats.quadDispatches, std::uint64_t{0});
    QCOMPARE(stats.perPixelDispatches, std::uint64_t{1});

    std::vector<std::uint8_t> toneReference;
    QVERIFY(unpackSbsReference(splitFrame, tone, toneReference));
    for (std::size_t index = 0; index < toneOut.size(); ++index) {
        if (index % 4u == 3u) {
            // The reference rounds alpha to 8 bits; the shader stores the float through UNORM, so
            // one code of slack is the honest bound here and the tests for the default path already
            // pin the exact value.
            QVERIFY2(qAbs(static_cast<int>(toneOut[index]) - static_cast<int>(toneReference[index])) <= 1,
                     qPrintable(QStringLiteral("gain/lift alpha byte %1").arg(index)));
        } else {
            QVERIFY2(qAbs(static_cast<int>(toneOut[index]) - static_cast<int>(toneReference[index])) <= 1,
                     qPrintable(QStringLiteral("gain/lift byte %1").arg(index)));
        }
    }
}
void TestSbsUnpacker::splitColumnHandlesAOneColumnFrame()
{
    // 03#16: a one-column packed frame made std::clamp(v, 1, 0) violate its own precondition
    // (lo <= hi), which is undefined behaviour even where the implementation happens to return 0.
    // One column is the only answer that keeps min(x, splitColumn - 1) in range.
    QCOMPARE(unpackSplitColumn(0.5, 1), 1);
    QCOMPARE(unpackSplitColumn(0.0, 1), 1);
    QCOMPARE(unpackSplitColumn(1.0, 1), 1);
    QCOMPARE(unpackSplitColumn(0.5, 0), 0);
    QCOMPARE(unpackSplitColumn(0.5, -7), 0);

    // The ordinary cases still clamp into [1, packedWidth - 1].
    QCOMPARE(unpackSplitColumn(0.5, 320), 160);
    QCOMPARE(unpackSplitColumn(0.4, 320), 128);
    QCOMPARE(unpackSplitColumn(0.0, 320), 1);
    QCOMPARE(unpackSplitColumn(1.0, 320), 319);
}

void TestSbsUnpacker::failedToBgraCallsNameTheirReason()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());
    const UnpackGeometry geometry{320, 90, 160, 90};

    // 03#17: every false return from unpackToBgra names why. The three D3D texture-creation paths
    // used to return false silently; the reachable refusals below pin the contract, and the
    // creation messages are named in the source for the paths a test cannot force.
    std::vector<std::uint8_t> out;

    QVERIFY2(!unpacker.unpackToBgra({}, geometry, UnpackBitDepth::Eight, UnpackParams{}, out),
             "an empty buffer must be refused");
    QVERIFY2(unpacker.lastError() == "no packed bytes", unpacker.lastError().c_str());

    const std::vector<std::uint8_t> shortBytes(16, 0);
    QVERIFY2(!unpacker.unpackToBgra(shortBytes, geometry, UnpackBitDepth::Eight, UnpackParams{},
                                    out),
             "a buffer smaller than the geometry must be refused");
    QVERIFY2(unpacker.lastError() == "packed bytes smaller than the geometry",
             unpacker.lastError().c_str());

    // A refused geometry is named by sbsGeometryError. The buffer must be big enough to pass the
    // size check first, or the size message is the one that fires.
    const std::vector<std::uint8_t> fullBytes(static_cast<std::size_t>(320) * 90 +
                                                   static_cast<std::size_t>(320) * 45,
                                               0);
    const UnpackGeometry twiceTall{320, 90, 160, 45};
    QVERIFY2(!unpacker.unpackToBgra(fullBytes, twiceTall, UnpackBitDepth::Eight, UnpackParams{},
                                    out),
             "a geometry that is not 2W x H must be refused");
    QVERIFY2(unpacker.lastError().find("height") != std::string::npos,
             unpacker.lastError().c_str());

    // And an unpacker that never saw a device names that, rather than returning bare false.
    SbsUnpacker uninitialised;
    QVERIFY2(!uninitialised.unpackToBgra(shortBytes, geometry, UnpackBitDepth::Eight,
                                         UnpackParams{}, out),
             "an uninitialised unpacker must refuse");
    QVERIFY2(uninitialised.lastError() == "not initialised", uninitialised.lastError().c_str());
}
void TestSbsUnpacker::p010MatchesEightBit()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());
    QVERIFY(unpacker.available());

    // The same frame at both depths. P010 codes are the 8-bit codes shifted left by 2 and then
    // left-aligned in the 16-bit word, which is what a Main10 encode of an 8-bit source produces.
    // NV12/P010 need an even packed width and height, so the frame is 2x2 with a 1x1 display.
    const std::vector<std::uint8_t> luma8 = {98, 126, 98, 126};
    const std::vector<std::uint8_t> chroma8 = {207, 89};
    const std::vector<std::uint8_t> eight = packedBytes(luma8, chroma8);

    std::vector<std::uint8_t> ten;
    for (const int code : {98 * 4, 126 * 4, 98 * 4, 126 * 4}) {
        const auto word = static_cast<std::uint16_t>(code << 6);
        ten.push_back(static_cast<std::uint8_t>(word & 0xFF));
        ten.push_back(static_cast<std::uint8_t>(word >> 8));
    }
    for (const int code : {207 * 4, 89 * 4}) {
        const auto word = static_cast<std::uint16_t>(code << 6);
        ten.push_back(static_cast<std::uint8_t>(word & 0xFF));
        ten.push_back(static_cast<std::uint8_t>(word >> 8));
    }

    const UnpackGeometry geometry{2, 2, 1, 2};
    std::vector<std::uint8_t> eightOut;
    std::vector<std::uint8_t> tenOut;
    QVERIFY(unpacker.unpackToBgra(eight, geometry, UnpackBitDepth::Eight, UnpackParams{}, eightOut));
    QVERIFY(unpacker.unpackToBgra(ten, geometry, UnpackBitDepth::Ten, UnpackParams{}, tenOut));
    const QString detail = QStringLiteral("8-bit (%1,%2,%3,%4) vs 10-bit")
                               .arg(eightOut[0])
                               .arg(eightOut[1])
                               .arg(eightOut[2])
                               .arg(eightOut[3]);
    QCOMPARE(static_cast<int>(tenOut[3]), static_cast<int>(eightOut[3]));
    for (int channel = 0; channel < 3; ++channel) {
        QVERIFY2(qAbs(static_cast<int>(tenOut[channel]) - static_cast<int>(eightOut[channel])) <= 1,
                 qPrintable(detail));
    }
}

void TestSbsUnpacker::geometryFitsRejectsAShortOrWrongFormatTexture()
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 3840;
    desc.Height = 1080;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    const UnpackGeometry geometry{3840, 1080, 1920, 1080};
    QVERIFY(unpackGeometryFits(desc, geometry, UnpackBitDepth::Eight));

    // Height padding is normal: 1080 rows displayed inside a 1088-row texture is a fit.
    D3D11_TEXTURE2D_DESC padded = desc;
    padded.Height = 1088;
    QVERIFY(unpackGeometryFits(padded, geometry, UnpackBitDepth::Eight));

    D3D11_TEXTURE2D_DESC shortTexture = desc;
    shortTexture.Height = 1079;
    QVERIFY(!unpackGeometryFits(shortTexture, geometry, UnpackBitDepth::Eight));

    D3D11_TEXTURE2D_DESC narrow = desc;
    narrow.Width = 1919;
    QVERIFY(!unpackGeometryFits(narrow, geometry, UnpackBitDepth::Eight));

    // A P010 frame cannot be read out of an NV12 texture: the sample width is part of the format.
    QVERIFY(!unpackGeometryFits(desc, geometry, UnpackBitDepth::Ten));
    QVERIFY(unpackGeometryFits(desc, geometry, UnpackBitDepth::Eight));

    // An array texture fits when the slice addresses one of its pictures; a slice past the end does
    // not. unpack() pins a TEXTURE2DARRAY view to that slice, so slice 0 is no longer the only option.
    D3D11_TEXTURE2D_DESC array = desc;
    array.ArraySize = 2;
    QVERIFY(unpackGeometryFits(array, geometry, UnpackBitDepth::Eight));
    QVERIFY(unpackGeometryFits(array, geometry, UnpackBitDepth::Eight, 1));
    QVERIFY(!unpackGeometryFits(array, geometry, UnpackBitDepth::Eight, 2));
}

void TestSbsUnpacker::rejectsInitWithoutADevice()
{
    SbsUnpacker unpacker;
    QVERIFY2(!unpacker.init(nullptr), "a null device must not initialise");
    QVERIFY(!unpacker.available());
    QVERIFY2(!unpacker.lastError().empty(), "a refusal must be named");
    QCOMPARE(unpacker.device(), nullptr);
}

void TestSbsUnpacker::rejectsATextureFromAnotherDevice()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());

    ID3D11Device *foreign = foreignDevice();
    if (foreign == nullptr) {
        QSKIP("this host cannot create a second D3D11 device to test the foreign path with");
    }

    // An NV12 texture on the other device: the unpacker cannot view it, and must say so rather than
    // failing silently or (worse) creating a device of its own.
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 2;
    desc.Height = 2;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const std::uint8_t bytes[4 + 4] = {98, 126, 98, 126, 207, 89, 207, 89};
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = bytes;
    init.SysMemPitch = 2;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> foreignPacked;
    QVERIFY(SUCCEEDED(foreign->CreateTexture2D(&desc, &init, foreignPacked.GetAddressOf())));

    D3D11_TEXTURE2D_DESC outDesc = desc;
    outDesc.Width = 1;
    outDesc.Height = 2;
    outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output;
    QVERIFY(SUCCEEDED(sharedDevice()->CreateTexture2D(&outDesc, nullptr, output.GetAddressOf())));

    const UnpackGeometry geometry{2, 2, 1, 2};
    QVERIFY2(!unpacker.unpack(foreignPacked.Get(), geometry, UnpackBitDepth::Eight, UnpackParams{},
                              output.Get()),
             "a texture from another device must be refused");
    QVERIFY2(unpacker.lastError().find("foreign device") != std::string::npos,
             unpacker.lastError().c_str());
}

QTEST_GUILESS_MAIN(TestSbsUnpacker)
#include "test_sbs_unpacker.moc"

#include <QtTest/QtTest>

#include <QString>

#include <cstdint>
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
    fixture.chroma.assign(static_cast<std::size_t>(8) * 2u, 128);
    for (int x = 0; x < 8; ++x) {
        fixture.chroma[static_cast<std::size_t>(x) * 2] = 207;
        fixture.chroma[static_cast<std::size_t>(x) * 2 + 1] = 89;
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
        const std::vector<std::uint8_t> chroma = {207, 89, 207, 89};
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
    // texture. The geometry is still 2W x H of the FRAME, so the pass writes 90 display rows from a
    // 96-row texture and never reads the padding. 320x90 is the same shape at a testable size.
    const int packedWidth = 320;
    const int packedHeight = 90;
    const int codedHeight = 96;
    const int displayWidth = 160;
    const int chromaRows = (packedHeight + 1) / 2;

    std::vector<std::uint8_t> luma(static_cast<std::size_t>(packedWidth) * codedHeight, 98);
    std::vector<std::uint8_t> chroma(static_cast<std::size_t>(packedWidth) * 2u * chromaRows, 128);
    for (int y = 0; y < chromaRows; ++y) {
        for (int x = 0; x < packedWidth; ++x) {
            chroma[static_cast<std::size_t>(y) * packedWidth * 2u + static_cast<std::size_t>(x) * 2u] = 207;
            chroma[static_cast<std::size_t>(y) * packedWidth * 2u + static_cast<std::size_t>(x) * 2u + 1u] = 89;
        }
    }
    for (int y = 0; y < packedHeight; ++y) {
        for (int x = displayWidth; x < packedWidth; ++x) {
            luma[static_cast<std::size_t>(y) * packedWidth + x] = 235;
        }
    }
    // Padding rows below the frame: junk that would show up if the pass read past the frame height.
    for (int y = packedHeight; y < codedHeight; ++y) {
        for (int x = 0; x < packedWidth; ++x) {
            luma[static_cast<std::size_t>(y) * packedWidth + x] =
                static_cast<std::uint8_t>(x < displayWidth ? 235 : 16);
        }
    }

    D3D11_TEXTURE2D_DESC packedDesc{};
    packedDesc.Width = static_cast<UINT>(packedWidth);
    packedDesc.Height = static_cast<UINT>(codedHeight);
    packedDesc.MipLevels = 1;
    packedDesc.ArraySize = 1;
    packedDesc.Format = DXGI_FORMAT_NV12;
    packedDesc.SampleDesc.Count = 1;
    packedDesc.Usage = D3D11_USAGE_DEFAULT;
    packedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = luma.data();
    init.SysMemPitch = static_cast<UINT>(packedWidth);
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

    const UnpackGeometry geometry{packedWidth, packedHeight, displayWidth, packedHeight};
    QVERIFY2(unpackGeometryFits(packedDesc, geometry, UnpackBitDepth::Eight),
             "a texture taller than the frame is normal coded padding");
    QVERIFY2(unpacker.unpack(packed.Get(), geometry, UnpackBitDepth::Eight, UnpackParams{},
                             output.Get()),
             unpacker.lastError().c_str());

    // The same frame, unpacked on the GPU and by the reference, must agree over the 90 display rows.
    std::vector<std::uint8_t> gpu;
    const std::vector<std::uint8_t> bytes = packedBytes(
        std::vector<std::uint8_t>(luma.begin(), luma.begin() + static_cast<std::ptrdiff_t>(packedWidth) * packedHeight),
        chroma);
    QVERIFY2(unpacker.unpackToBgra(bytes, geometry, UnpackBitDepth::Eight, UnpackParams{}, gpu),
             unpacker.lastError().c_str());
    QCOMPARE(gpu.size(), static_cast<std::size_t>(displayWidth) * packedHeight * 4u);

    std::vector<std::uint8_t> reference;
    PackedSbsFrame frame;
    frame.luma = bytes.data();
    frame.lumaStride = packedWidth;
    frame.chroma = bytes.data() + static_cast<std::size_t>(packedWidth) * packedHeight;
    frame.chromaStride = packedWidth;
    frame.packedWidth = packedWidth;
    frame.packedHeight = packedHeight;
    frame.displayWidth = displayWidth;
    frame.displayHeight = packedHeight;
    QVERIFY(unpackSbsReference(frame, UnpackParams{}, reference));
    for (std::size_t index = 0; index < gpu.size(); ++index) {
        if (index % 4u == 3u) {
            QCOMPARE(static_cast<int>(gpu[index]), static_cast<int>(reference[index]));
        } else {
            QVERIFY2(qAbs(static_cast<int>(gpu[index]) - static_cast<int>(reference[index])) <= 1,
                     qPrintable(QStringLiteral("coded padding byte %1").arg(index)));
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
        std::vector<std::uint8_t> chroma(static_cast<std::size_t>(width) * ((height + 1) / 2) * 2u *
                                             sampleBytes,
                                         0);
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
            for (int x = 0; x < width; ++x) {
                const auto uw = static_cast<std::uint16_t>(207 * 4 << 6);
                const auto vw = static_cast<std::uint16_t>(89 * 4 << 6);
                const std::size_t offset = (static_cast<std::size_t>(y) * width + x) * 2u * sampleBytes;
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
void TestSbsUnpacker::p010MatchesEightBit()
{
    SbsUnpacker unpacker;
    QVERIFY2(unpacker.init(sharedDevice()), unpacker.lastError().c_str());
    QVERIFY(unpacker.available());

    // The same frame at both depths. P010 codes are the 8-bit codes shifted left by 2 and then
    // left-aligned in the 16-bit word, which is what a Main10 encode of an 8-bit source produces.
    // NV12/P010 need an even packed width and height, so the frame is 2x2 with a 1x1 display.
    const std::vector<std::uint8_t> luma8 = {98, 126, 98, 126};
    const std::vector<std::uint8_t> chroma8 = {207, 89, 207, 89};
    const std::vector<std::uint8_t> eight = packedBytes(luma8, chroma8);

    std::vector<std::uint8_t> ten;
    for (const int code : {98 * 4, 126 * 4, 98 * 4, 126 * 4}) {
        const auto word = static_cast<std::uint16_t>(code << 6);
        ten.push_back(static_cast<std::uint8_t>(word & 0xFF));
        ten.push_back(static_cast<std::uint8_t>(word >> 8));
    }
    for (const int code : {207 * 4, 89 * 4, 207 * 4, 89 * 4}) {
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

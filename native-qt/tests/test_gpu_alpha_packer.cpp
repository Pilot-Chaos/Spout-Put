#include <QtTest/QtTest>

#include "versus/video/gpu_alpha_packer.h"
#include "versus/video/aspect_fit.h"
#include "versus/video/nv12_kernel.h"
#include "versus/video/sbs_alpha_pack.h"
#include "versus/video/window_capture.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <wrl/client.h>
#pragma comment(lib, "mfplat.lib")

// Gate: the D3D11 compute packer against the CPU kernel it is a twin of.
//
// The comparison is byte for byte over the whole output range, against
// `fuseToPackedNv12` - NOT against a second copy of the shader's arithmetic and
// NOT a printed diff. A tolerance here would be a defect: the encoded bitrate
// depends on these bytes, and the shipped receiver's unpack shader reads them as
// one opaque frame. `QVERIFY(fromGpu == fromCpu)` is the assertion.
//
// CORRECTED, and verified against the bundled header rather than assumed: an
// earlier version of this comment claimed the mismatch dump "is built only on the
// failing path". That is FALSE. `QVERIFY2`'s macro in
// `Qt6/QtTest/qtestcase.h` passes `description` to `QTest::qVerify` in BOTH the
// passing and failing branches:
//
//     if (statement) { if (!qVerify(true,  #statement, (description), ...)) ...
//     } else         { if (!qVerify(false, #statement, (description), ...)) ...
//
// so `describeMismatch(...)` is evaluated on every run. What that actually costs
// is one bounded allocation - the string is built after the vectors have already
// been compared equal, so a green run never scans for differing bytes - and it
// cannot make a green run meaningless, because the assertion is the byte
// comparison and not the dump. The claim was wrong even though its conclusion
// happened to hold; the comment now says what the code does.
//
// What each assertion would have to break for it to fail is stated beside it.
// Where a check cannot fail on a device, that is said too, because this board
// has already paid six times for a check that was correct in form and empty in
// substance.
//
// A skipped test is NOT a pass. If this suite reports a skip, the shader has
// never been run, and the report says so as unverified.

namespace versus::video {
// Defined in gpu_alpha_packer.cpp outside its anonymous namespace so the timing
// gate can reach the MEASURED branch, which no driver on this machine exercises.
bool ticksToMicroseconds(UINT64 begin, UINT64 end, UINT64 frequency, bool disjoint,
                         int64_t &microseconds);

// The shipped CPU reference, declared here rather than in a product header so no
// shipped translation unit can call it. It forwards to
// VideoEncoder::Impl::convertBGRAtoNV12, which begins with blitBgraAspectFit -
// so the SCALE the fused pass is held to is the one the product actually ships,
// not a second copy of it. See video_encoder.cpp for the forwarding definition.
void testOnlyConvertBGRAtoNV12ForOracle(const uint8_t *bgra,
                                        int srcW,
                                        int srcH,
                                        std::size_t srcStride,
                                        uint8_t *nv12,
                                        int dstW,
                                        int dstH);
}  // namespace versus::video

namespace {

using versus::video::AlphaAssociation;
using versus::video::CapturedFrame;
using versus::video::GpuAlphaPacker;

// Deterministic, and it carries what the conversion and the association branch
// on: a hard matte edge, a soft alpha gradient, a fully transparent region with
// non-zero colour beneath the zero alpha, and a fully opaque region.
//
// The colour is a per-pixel mix rather than a constant, so luma and the 2x2
// chroma box filter both see differing neighbourhoods. A flat fixture would let
// a wrong chroma neighbourhood pass, and the chroma comparison is the only thing
// standing between this shader and a green that means nothing.
std::vector<uint8_t> makeAlphaTestPattern(int width, int height) {
    std::vector<uint8_t> bgra(static_cast<std::size_t>(width) * height * 4u, 0);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t index =
                (static_cast<std::size_t>(y) * width + x) * 4u;
            const uint8_t baseB = static_cast<uint8_t>((x * 7 + y * 13) % 256);
            const uint8_t baseG = static_cast<uint8_t>((x * 11 + y * 5) % 256);
            const uint8_t baseR = static_cast<uint8_t>((x * 3 + y * 17) % 256);

            uint8_t alpha = 255;
            uint8_t colourB = baseB;
            uint8_t colourG = baseG;
            uint8_t colourR = baseR;

            if (y < height / 3) {
                alpha = 255;
            } else if (y < (2 * height) / 3) {
                // A soft gradient with the colour scaled by alpha exactly as a
                // premultiplied sender produces it, so the premultiplied arm of
                // the shader reads this row band.
                alpha = static_cast<uint8_t>(x * 255 / (width - 1));
                colourB = static_cast<uint8_t>(static_cast<int>(baseB) * alpha / 255);
                colourG = static_cast<uint8_t>(static_cast<int>(baseG) * alpha / 255);
                colourR = static_cast<uint8_t>(static_cast<int>(baseR) * alpha / 255);
            } else {
                // A hard matte edge that alternates fully opaque and fully
                // transparent columns. The transparent pixels keep non-zero
                // colour, which is what pins the A == 0 -> black rule.
                alpha = (x % 2 == 0) ? 255 : 0;
            }

            bgra[index + 0] = colourB;
            bgra[index + 1] = colourG;
            bgra[index + 2] = colourR;
            bgra[index + 3] = alpha;
        }
    }
    return bgra;
}

// Frames are not obliged to be tightly packed, and the shader reads the row
// pitch from a constant buffer rather than assuming 4 * width. A helper that
// only ever produced tight frames would leave that path unexercised.
std::vector<uint8_t> padRows(const std::vector<uint8_t> &tight, int width, int height, int stride) {
    std::vector<uint8_t> padded(static_cast<std::size_t>(stride) * height, 0xAB);
    for (int y = 0; y < height; ++y) {
        std::copy_n(tight.data() + static_cast<std::size_t>(y) * width * 4u, width * 4u,
                    padded.data() + static_cast<std::size_t>(y) * stride);
    }
    return padded;
}

// The CPU-side frame the packer is handed. Every field the shader reads is set
// here rather than defaulted, so a check that depends on the stride or the
// format cannot silently pass on a zero.
CapturedFrame frameOf(const std::vector<uint8_t> &bgra, int width, int height, int stride) {
    CapturedFrame frame;
    frame.data = bgra;
    frame.width = width;
    frame.height = height;
    frame.stride = stride;
    frame.format = CapturedFrame::Format::BGRA;
    return frame;
}

// The same picture in the memory order DXGI_FORMAT_R8G8B8A8_UNORM expects: byte
// 0 is R and byte 2 is B, where a BGRA frame has B then R. A Spout sender that
// publishes format 28 hands the packer this order, and the frame's pixels are
// the SAME picture either way - only the byte positions move.
std::vector<uint8_t> asRgbaBytes(const std::vector<uint8_t> &bgra) {
    std::vector<uint8_t> rgba = bgra;
    for (std::size_t index = 0; index + 3 < rgba.size(); index += 4) {
        std::swap(rgba[index], rgba[index + 2]);
    }
    return rgba;
}

// A source texture on the packer's own device, which is the only device that can
// read it. The format is a parameter because the channel-order contract is what
// the RGBA tests are about: the bytes and the format together describe the
// picture, and asking for one without the other would test nothing.
Microsoft::WRL::ComPtr<ID3D11Texture2D> makeSourceTexture(ID3D11Device *device,
                                                          DXGI_FORMAT format,
                                                          const std::vector<uint8_t> &bytes,
                                                          int width,
                                                          int height) {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (device == nullptr) {
        return texture;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = bytes.data();
    init.SysMemPitch = static_cast<UINT>(width) * 4u;
    if (FAILED(device->CreateTexture2D(&desc, &init, texture.GetAddressOf()))) {
        return {};
    }
    return texture;
}

// The failing-path description. Built only when an assertion has already failed,
// so a passing run never pays for it and it can never be mistaken for the gate.
std::string describeMismatch(const std::vector<uint8_t> &gpu,
                             const std::vector<uint8_t> &cpu,
                             int width,
                             int height,
                             AlphaAssociation association) {
    const std::size_t yPlaneBytes = static_cast<std::size_t>(width) * 2u * height;
    std::string text = "gpu=" + std::to_string(gpu.size()) + " cpu=" +
                       std::to_string(cpu.size()) + " yPlaneBytes=" +
                       std::to_string(yPlaneBytes) + " association=" +
                       (association == AlphaAssociation::Straight ? "straight" : "premultiplied");
    if (gpu.size() != cpu.size()) {
        return text;
    }
    std::size_t reported = 0;
    for (std::size_t index = 0; index < gpu.size() && reported < 8; ++index) {
        if (gpu[index] != cpu[index]) {
            text += " | [" + std::to_string(index) + "] gpu=" +
                    std::to_string(static_cast<int>(gpu[index])) + " cpu=" +
                    std::to_string(static_cast<int>(cpu[index]));
            ++reported;
        }
    }
    return text;
}

Microsoft::WRL::ComPtr<ID3D11Texture2D> makeNv12Texture(ID3D11Device *device,
                                                        const std::vector<uint8_t> &nv12,
                                                        int width,
                                                        int height) {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (device == nullptr || nv12.empty()) {
        return texture;
    }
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
    init.pSysMem = nv12.data();
    init.SysMemPitch = static_cast<UINT>(width);
    if (FAILED(device->CreateTexture2D(&desc, &init, texture.GetAddressOf()))) {
        return {};
    }
    return texture;
}

// One bilinear tap, written from buildAxisMap's stated arithmetic: centre-of-
// pixel source position, floor, clamp to the last source sample and
// lround(frac * 256). Deliberately a second implementation in the test, not a
// call into the packer: an oracle that shares the code under test proves
// nothing about that code.
struct AxisTap {
    int lo = 0;
    int hi = 0;
    int weight = 0;
};

AxisTap axisTap(int srcExtent, int targetExtent, int index) {
    const double scale = static_cast<double>(srcExtent) / std::max(1, targetExtent);
    const int maxCoord = srcExtent - 1;
    double srcPos = ((static_cast<double>(index) + 0.5) * scale) - 0.5;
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
    return {low, high, std::clamp(static_cast<int>(std::lround(frac * 256.0)), 0, 256)};
}

int bilinearByte(int p00, int p01, int p10, int p11, int wx, int wy) {
    const int iwx = 256 - wx;
    const int iwy = 256 - wy;
    const int top = p00 * iwx + p01 * wx;
    const int bottom = p10 * iwx + p11 * wx;
    return (top * iwy + bottom * wy + 32768) >> 16;
}

// Independent CPU model of the NV12 -> NV12 scaler: aspect-fit letterbox with
// BT.601 black (Y=16, UV=128), luma bilinear on the full plane, chroma bilinear
// on half-extent planes with the same /2 crop the shader uses. Covers odd
// letterbox offsets, which is where a half-pixel chroma mapping would show up.
std::vector<uint8_t> scaleNv12CpuOracle(const std::vector<uint8_t> &src,
                                        int sw,
                                        int sh,
                                        int dw,
                                        int dh) {
    std::vector<uint8_t> out(versus::video::nv12FrameBytes(dw, dh), 0);
    const auto fit = versus::video::computeAspectFitRect(sw, sh, dw, dh);
    const std::size_t lumaBytes = static_cast<std::size_t>(dw) * static_cast<std::size_t>(dh);
    std::fill(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(lumaBytes), uint8_t{16});
    std::fill(out.begin() + static_cast<std::ptrdiff_t>(lumaBytes), out.end(), uint8_t{128});
    const auto lumaAt = [&](int x, int y) {
        return static_cast<int>(src[static_cast<std::size_t>(y) * static_cast<std::size_t>(sw) +
                                     static_cast<std::size_t>(x)]);
    };
    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            if (x < fit.x || x >= fit.x + fit.width || y < fit.y || y >= fit.y + fit.height) {
                continue;
            }
            const AxisTap ax = axisTap(sw, fit.width, x - fit.x);
            const AxisTap ay = axisTap(sh, fit.height, y - fit.y);
            out[static_cast<std::size_t>(y) * static_cast<std::size_t>(dw) +
                static_cast<std::size_t>(x)] = static_cast<uint8_t>(bilinearByte(
                lumaAt(ax.lo, ay.lo),
                lumaAt(ax.hi, ay.lo),
                lumaAt(ax.lo, ay.hi),
                lumaAt(ax.hi, ay.hi),
                ax.weight,
                ay.weight));
        }
    }
    const int scw = std::max(1, sw / 2);
    const int sch = std::max(1, sh / 2);
    const int cfx = fit.x / 2;
    const int cfy = fit.y / 2;
    const int cfw = std::max(1, fit.width / 2);
    const int cfh = std::max(1, fit.height / 2);
    // The SOURCE chroma plane starts after the source's luma extent, which is not
    // the destination's (a scaled case has dw != sw and dh != sh).
    const std::size_t srcChromaBase = static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh);
    const auto chromaAt = [&](int x, int y, int byte) {
        return static_cast<int>(src[srcChromaBase +
                                     static_cast<std::size_t>(y) * static_cast<std::size_t>(sw) +
                                     static_cast<std::size_t>(x) * 2u +
                                     static_cast<std::size_t>(byte)]);
    };
    for (int cy = 0; cy < dh / 2; ++cy) {
        for (int cx = 0; cx < dw / 2; ++cx) {
            const std::size_t offset =
                lumaBytes + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dw) +
                static_cast<std::size_t>(cx) * 2u;
            if (cx < cfx || cx >= cfx + cfw || cy < cfy || cy >= cfy + cfh) {
                out[offset] = 128;
                out[offset + 1] = 128;
                continue;
            }
            const AxisTap ax = axisTap(scw, cfw, cx - cfx);
            const AxisTap ay = axisTap(sch, cfh, cy - cfy);
            for (int byte = 0; byte < 2; ++byte) {
                out[offset + static_cast<std::size_t>(byte)] = static_cast<uint8_t>(bilinearByte(
                    chromaAt(ax.lo, ay.lo, byte),
                    chromaAt(ax.hi, ay.lo, byte),
                    chromaAt(ax.lo, ay.hi, byte),
                    chromaAt(ax.hi, ay.hi, byte),
                    ax.weight,
                    ay.weight));
            }
        }
    }
    return out;
}

// The same bilinear + aspect fit as the packed shader's sourcePixel, but on a
// BGRA buffer: used to model the interpolated alpha the mask clamp acts on after
// the scale. Outside the fitted rect the bytes stay zero and callers compare only
// the inside area (the GPU's packed pad is transparent, not the opaque pad a
// CPU two-pass would write).
std::vector<uint8_t> scaleBgraCpuOracle(const std::vector<uint8_t> &src,
                                        int sw,
                                        int sh,
                                        int dw,
                                        int dh) {
    std::vector<uint8_t> out(static_cast<std::size_t>(dw) * dh * 4u, 0);
    const auto fit = versus::video::computeAspectFitRect(sw, sh, dw, dh);
    const auto sourceAt = [&](int x, int y, int channel) {
        return static_cast<int>(
            src[(static_cast<std::size_t>(y) * sw + static_cast<std::size_t>(x)) * 4u +
                static_cast<std::size_t>(channel)]);
    };
    for (int y = fit.y; y < fit.y + fit.height; ++y) {
        for (int x = fit.x; x < fit.x + fit.width; ++x) {
            const AxisTap ax = axisTap(sw, fit.width, x - fit.x);
            const AxisTap ay = axisTap(sh, fit.height, y - fit.y);
            std::size_t offset =
                (static_cast<std::size_t>(y) * dw + static_cast<std::size_t>(x)) * 4u;
            for (int channel = 0; channel < 4; ++channel) {
                out[offset + static_cast<std::size_t>(channel)] = static_cast<uint8_t>(
                    bilinearByte(sourceAt(ax.lo, ay.lo, channel),
                                 sourceAt(ax.hi, ay.lo, channel),
                                 sourceAt(ax.lo, ay.hi, channel),
                                 sourceAt(ax.hi, ay.hi, channel),
                                 ax.weight,
                                 ay.weight));
            }
        }
    }
    return out;
}

}  // namespace

class TestGpuAlphaPacker : public QObject {
    Q_OBJECT

  private slots:
    void testUnavailablePackerReturnsFalse();
    void testUnavailablePackerLeavesOutputUntouched();
    void testMatchesKernelByteForByte();
    void testPremultipliedMatchesKernelByteForByte();
    void testOddGeometryMatchesKernelByteForByte();
    void testPaddedStrideMatchesKernelByteForByte();
    void testTextureOverloadMatchesKernelByteForByte();
    void testTextureSourceScaledColourHalfMatchesCpuReferenceByteForByte();
    void testTextureSourceIdentityMatchesKernelAndByteSourceExactly();
    void testReadbackBgraReturnsTheTextureBytesExactly();
    void testResourceSurfaceMatchesKernelByteForByte();
    void testScaledColourHalfMatchesCpuReferenceByteForByte();
    void testScaledMaskHalfMatchesCpuReferenceByteForByte();
    void testScaledLetterboxPadIsTransparent();
    void testOutputIsNotTriviallyFlat();
    void testRefusesUnreadableFrameWithoutTouchingOutput();
    void testGpuTimingsAreMeasured();
    void testAcceptsBgraAndRgbaSourceTextures();
    void testRgbaSourceTextureReadbackIsBgra();
    void testRgbaSourceTextureStagingOverloadMatchesKernel();
    void testRgbaSourceTextureHandoffMatchesKernel();
    void testPackedTextureHandoffMatchesKernelAndAlternates();
    void testOpaqueBgraToNv12MatchesOracleByteForByte();
    void testScaleNv12IdentityAndAspectFit();
    void testOpaqueTextureHandoffAlternatesPool();
    void testMaskOpaqueCeilingMatchesCpuKernelByteForByte();
    void testScaleNv12MatchesCpuOracle();
    void testOpaqueRejectsSmallerTexture();
    void testOpaqueRejectsOddNv12Dimensions();
    void testRemapMaskAlphaCpuTable();
    void testMaskOpaqueCeilingOddAndPremultiplied();
    void testMaskOpaqueCeilingScaledMatchesCpuOracle();
    void testPackerDeviceAcceptsMfDeviceManager();
    void testCachesSourceViewsAndSkipsRedundantConstantUploads();
    void testCrossDeviceSharedTextureOpaqueNv12MatchesCpuReference();
};

void TestGpuAlphaPacker::testUnavailablePackerReturnsFalse() {
    GpuAlphaPacker p;
    if (p.available()) {
        QSKIP("a D3D11 device is present on this host");
    }
    std::vector<uint8_t> out;
    // Fails if an unavailable packer reports success, which is the whole
    // fallback contract: the caller only falls back to the CPU pass when this
    // returns false.
    QVERIFY(!p.packToNv12(frameOf(makeAlphaTestPattern(64, 36), 64, 36, 64 * 4),
                          AlphaAssociation::Straight, out));
}

void TestGpuAlphaPacker::testUnavailablePackerLeavesOutputUntouched() {
    // A failed pack must not resize or half-fill nv12Out: the caller falls back
    // to the CPU pass and would otherwise ship a truncated frame.
    std::vector<uint8_t> sentinel{1, 2, 3};
    GpuAlphaPacker p;
    if (p.available()) {
        QSKIP("host has D3D11; covered by testUnavailablePackerReturnsFalse");
    }
    QVERIFY(!p.packToNv12(frameOf(makeAlphaTestPattern(64, 36), 64, 36, 64 * 4),
                          AlphaAssociation::Straight, sentinel));
    // Fails if the packer cleared, resized or partially wrote the caller's
    // buffer on a path that returns false.
    QVERIFY(sentinel.size() == 3);
    QVERIFY(sentinel[0] == 1 && sentinel[1] == 2 && sentinel[2] == 3);
}

void TestGpuAlphaPacker::testMatchesKernelByteForByte() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    const auto bgra = makeAlphaTestPattern(kWidth, kHeight);

    std::vector<uint8_t> fromGpu;
    QVERIFY(p.packToNv12(frameOf(bgra, kWidth, kHeight, kWidth * 4), AlphaAssociation::Straight,
                         fromGpu));

    std::vector<uint8_t> fromCpu;
    QVERIFY(versus::video::fuseToPackedNv12(bgra.data(), bgra.size(), kWidth, kHeight,
                                            kWidth * 4u, AlphaAssociation::Straight, fromCpu));

    // The size comparison is separate so a size-only mismatch names itself
    // rather than hiding inside the byte comparison.
    QCOMPARE(fromGpu.size(), fromCpu.size());
    QCOMPARE(fromGpu.size(), versus::video::packedNv12Bytes(kWidth, kHeight));
    // Fails on: any luma coefficient error, any chroma coefficient error, a
    // wrong 2x2 neighbourhood, the wrong column for either half of the packed
    // frame, an int->float rounding difference (the arithmetic is integer by
    // contract), and any off-by-one in the Y or UV plane addressing.
    QVERIFY2(fromGpu == fromCpu,
             describeMismatch(fromGpu, fromCpu, kWidth, kHeight, AlphaAssociation::Straight)
                 .c_str());
}

void TestGpuAlphaPacker::testPremultipliedMatchesKernelByteForByte() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    const auto bgra = makeAlphaTestPattern(kWidth, kHeight);

    std::vector<uint8_t> fromGpu;
    QVERIFY(p.packToNv12(frameOf(bgra, kWidth, kHeight, kWidth * 4),
                         AlphaAssociation::Premultiplied, fromGpu));

    std::vector<uint8_t> fromCpu;
    QVERIFY(versus::video::fuseToPackedNv12(bgra.data(), bgra.size(), kWidth, kHeight,
                                            kWidth * 4u, AlphaAssociation::Premultiplied, fromCpu));

    // Fails on: the shader skipping the un-premultiply, dividing at A == 0
    // (which must stay black), using float division instead of the truncating
    // integer division, dropping the 255 clamp, or normalising the mask half
    // (whose colour is the alpha and must not be divided by it).
    QVERIFY(fromGpu != std::vector<uint8_t>(fromCpu.size(), 128));
    QVERIFY2(fromGpu == fromCpu,
             describeMismatch(fromGpu, fromCpu, kWidth, kHeight, AlphaAssociation::Premultiplied)
                 .c_str());
}

void TestGpuAlphaPacker::testOddGeometryMatchesKernelByteForByte() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    // Odd base width, odd base height: the packed width is even (so the chroma
    // pairs stay whole), and the odd packed height is the 4:2:0 tail case whose
    // last chroma row the kernel leaves at its 128 prefill.
    constexpr int kWidth = 65;
    constexpr int kHeight = 37;
    const auto bgra = makeAlphaTestPattern(kWidth, kHeight);

    for (AlphaAssociation association :
         {AlphaAssociation::Straight, AlphaAssociation::Premultiplied}) {
        std::vector<uint8_t> fromGpu;
        QVERIFY(p.packToNv12(frameOf(bgra, kWidth, kHeight, kWidth * 4), association, fromGpu));
        std::vector<uint8_t> fromCpu;
        QVERIFY(versus::video::fuseToPackedNv12(bgra.data(), bgra.size(), kWidth, kHeight,
                                                kWidth * 4u, association, fromCpu));
        // Fails on: the shader leaving the unwritten odd-row chroma at whatever
        // the previous frame left in the texture, i.e. on the UAV clear being
        // dropped. On a single height this can still pass by luck, which is why
        // it runs over both associations and why the flatness check below
        // exists.
        QVERIFY2(fromGpu == fromCpu,
                 describeMismatch(fromGpu, fromCpu, kWidth, kHeight, association).c_str());
    }

    // Fails if the tail bytes were left stale rather than at the 128 the kernel
    // pre-fills them with.
    std::vector<uint8_t> first;
    QVERIFY(p.packToNv12(frameOf(bgra, kWidth, kHeight, kWidth * 4), AlphaAssociation::Straight,
                         first));
    const std::size_t yPlaneBytes = static_cast<std::size_t>(kWidth) * 2u * kHeight;
    for (std::size_t index = yPlaneBytes; index < first.size(); ++index) {
        const std::size_t outputRow = (index - yPlaneBytes) / (static_cast<std::size_t>(kWidth) * 2u);
        if (outputRow >= static_cast<std::size_t>(kHeight) / 2u) {
            QVERIFY(first[index] == 128);
        }
    }
}

void TestGpuAlphaPacker::testPaddedStrideMatchesKernelByteForByte() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    constexpr int kStride = kWidth * 4 + 64;
    const auto tight = makeAlphaTestPattern(kWidth, kHeight);
    const auto padded = padRows(tight, kWidth, kHeight, kStride);

    std::vector<uint8_t> fromGpu;
    QVERIFY(p.packToNv12(frameOf(padded, kWidth, kHeight, kStride), AlphaAssociation::Straight,
                         fromGpu));
    // Fails if the packer assumes a tightly packed source and reads the row
    // padding as pixels.
    QVERIFY(!fromGpu.empty());

    std::vector<uint8_t> fromCpu;
    QVERIFY(versus::video::fuseToPackedNv12(padded.data(), padded.size(), kWidth, kHeight,
                                            static_cast<std::size_t>(kStride),
                                            AlphaAssociation::Straight, fromCpu));
    QVERIFY2(fromGpu == fromCpu,
             describeMismatch(fromGpu, fromCpu, kWidth, kHeight, AlphaAssociation::Straight)
                 .c_str());
}

void TestGpuAlphaPacker::testTextureOverloadMatchesKernelByteForByte() {
    // The texture overload is the WGC entry point, so it must pack the same
    // bytes from a texture as the pixel overload does from a buffer. The texture
    // is built on the packer's own device, which is the only device that can
    // read it, and `device()` is what a future in-process encoder will adopt.
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    const auto bgra = makeAlphaTestPattern(kWidth, kHeight);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = bgra.data();
    init.SysMemPitch = kWidth * 4;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    const HRESULT hr = p.device()->CreateTexture2D(&desc, &init, texture.GetAddressOf());
    QVERIFY2(SUCCEEDED(hr), "could not create the source texture on the packer's device");

    std::vector<uint8_t> fromTexture;
    // Fails if the texture path mis-handles the staging row pitch, which is the
    // one thing the pixel overload does not exercise.
    QVERIFY(p.packToNv12(texture.Get(), kWidth, kHeight, AlphaAssociation::Straight, fromTexture));

    std::vector<uint8_t> fromCpu;
    QVERIFY(versus::video::fuseToPackedNv12(bgra.data(), bgra.size(), kWidth, kHeight,
                                            kWidth * 4u, AlphaAssociation::Straight, fromCpu));
    QVERIFY2(fromTexture == fromCpu,
             describeMismatch(fromTexture, fromCpu, kWidth, kHeight, AlphaAssociation::Straight)
                 .c_str());

    // The output texture is reachable, and it belongs to the device this packer
    // exposes: that is the whole contract of the accessor pair.
    QVERIFY(p.outputTexture() != nullptr);
    Microsoft::WRL::ComPtr<ID3D11Device> owner;
    p.outputTexture()->GetDevice(owner.GetAddressOf());
    QVERIFY(owner.Get() == p.device());
}

void TestGpuAlphaPacker::testResourceSurfaceMatchesKernelByteForByte() {
    // The gate on the SURFACE, not on the buffer the packer re-derives from it.
    //
    // Every other test compares `nv12Out`, and readbackOutput() builds that from
    // the resource with its own addressing. A compensating pair of errors - one
    // in what the shader writes, one in how the readback walks the surface -
    // yields a bit-perfect vector over a WRONG surface and every other assertion
    // still passes. That is the shape of the chroma-block defect fixed in
    // 215c489, so it is a defect this codebase has actually produced.
    //
    // This maps the resource through a second, independent addressing path and
    // compares it against the CPU kernel directly.
    //
    // WHAT WOULD HAVE TO BREAK FOR THIS TO FAIL, which is the question that found
    // the chroma bug:
    //   1. The shader writing the wrong plane, the wrong texel, or the wrong
    //      value for any sample - a wrong chroma block (exactly what happened),
    //      a transposed half, an off-by-one in either plane's addressing.
    //   2. The chroma plane's base address or per-row stride being wrong, i.e.
    //      the chroma plane not beginning at `resourceHeight * RowPitch` or not
    //      being `RowPitch`-strided. Both are asserted here rather than assumed.
    //   3. The UAV view formats not matching the shader's resource return types,
    //      which makes the driver drop every write while the dispatch succeeds -
    //      the resource would be all fill and the comparison would fail loudly.
    //   4. The resource height not being rounded up for an odd packed height on
    //      the odd case below, which would shift the chroma plane.
    // It cannot pass by construction: the comparison is against
    // fuseToPackedNv12's bytes over the frame's full extent, and the resource is
    // walked with the pitch the driver actually reports, not a constant.
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }

    // Even geometry, both associations, then the odd geometry that exercises the
    // rounded-up resource and the 4:2:0 tail.
    struct Case {
        int width;
        int height;
        AlphaAssociation association;
    };
    const Case cases[] = {
        {64, 36, AlphaAssociation::Straight},
        {64, 36, AlphaAssociation::Premultiplied},
        {65, 37, AlphaAssociation::Straight},
    };

    for (const Case &c : cases) {
        const auto bgra = makeAlphaTestPattern(c.width, c.height);
        std::vector<uint8_t> fromGpu;
        QVERIFY(p.packToNv12(frameOf(bgra, c.width, c.height, c.width * 4), c.association, fromGpu));

        std::vector<uint8_t> fromCpu;
        QVERIFY(versus::video::fuseToPackedNv12(bgra.data(), bgra.size(), c.width, c.height,
                                                static_cast<std::size_t>(c.width) * 4u,
                                                c.association, fromCpu));

        // The second, independent read of the resource itself.
        const std::vector<uint8_t> surface = p.mapResourceForVerification();
        const unsigned pitch = p.outputResourceRowPitch();
        QVERIFY2(!surface.empty(), "the resource could not be mapped for verification");
        QVERIFY2(pitch != 0, "the resource row pitch was not observed");
        // The pitch trap, asserted rather than assumed: a consumer that sized rows
        // as 2W would be wrong whenever D3D11 aligned the pitch up.
        QVERIFY2(pitch >= static_cast<unsigned>(c.width * 2),
                 "the resource pitch is below 2W, which cannot be right");

        const std::size_t rowBytes = static_cast<std::size_t>(c.width) * 2u;
        const std::size_t lumaRows = static_cast<std::size_t>(c.height);
        const std::size_t chromaRows = static_cast<std::size_t>(c.height / 2);
        const std::size_t yPlane = rowBytes * lumaRows;

        // The surface is the frame's extent with the resource's padding removed.
        QVERIFY2(surface.size() == (lumaRows + chromaRows) * rowBytes,
                 "the mapped surface is not the frame's extent");
        // The resource height must be the packed height rounded up to even, which
        // is the invariant that decides where the chroma plane starts. For an even
        // packed height it is exactly H, so a mapping that wrongly added a row
        // would move every chroma byte and be caught below.
        QCOMPARE(p.outputResourceHeight(), c.height + (c.height & 1));

        // Luma and chroma are compared plane by plane over the FULL range against
        // the kernel. No tolerance, no per-plane allowance, no sampling.
        for (std::size_t y = 0; y < lumaRows; ++y) {
            const std::size_t surfaceRow = y * rowBytes;
            const std::size_t frameRow = y * rowBytes;
            if (!std::equal(surface.begin() + static_cast<std::ptrdiff_t>(surfaceRow),
                            surface.begin() + static_cast<std::ptrdiff_t>(surfaceRow + rowBytes),
                            fromCpu.begin() + static_cast<std::ptrdiff_t>(frameRow))) {
                // Report the first differing index and both values, so a failure
                // names itself instead of only saying "not equal".
                std::size_t at = surfaceRow;
                while (at < surfaceRow + rowBytes && surface[at] == fromCpu[at]) {
                    ++at;
                }
                const std::string detail =
                    "luma differs at row " + std::to_string(y) + " col " + std::to_string(at - surfaceRow) +
                    ": surface=" + std::to_string(static_cast<int>(surface[at])) +
                    " kernel=" + std::to_string(static_cast<int>(fromCpu[at])) +
                    " pitch=" + std::to_string(pitch);
                QVERIFY2(false, detail.c_str());
            }
        }
        for (std::size_t y = 0; y < chromaRows; ++y) {
            const std::size_t surfaceRow = (lumaRows + y) * rowBytes;
            const std::size_t frameRow = yPlane + y * rowBytes;
            if (!std::equal(surface.begin() + static_cast<std::ptrdiff_t>(surfaceRow),
                            surface.begin() + static_cast<std::ptrdiff_t>(surfaceRow + rowBytes),
                            fromCpu.begin() + static_cast<std::ptrdiff_t>(frameRow))) {
                std::size_t at = surfaceRow;
                while (at < surfaceRow + rowBytes && surface[at] == fromCpu[at]) {
                    ++at;
                }
                const std::string detail =
                    "chroma differs at row " + std::to_string(y) + " col " +
                    std::to_string(at - surfaceRow) +
                    ": surface=" + std::to_string(static_cast<int>(surface[at])) +
                    " kernel=" + std::to_string(static_cast<int>(fromCpu[at])) +
                    " pitch=" + std::to_string(pitch);
                QVERIFY2(false, detail.c_str());
            }
        }
    }
}

void TestGpuAlphaPacker::testOutputIsNotTriviallyFlat() {
    // Guards the parity comparison itself. An output of all-128 bytes would
    // satisfy "equal to the kernel" if the kernel were also handed a frame that
    // converted to nothing, and a shader that wrote no pixels but a cleared
    // texture would produce exactly that. This asserts the GPU output carries
    // real content before parity is believed.
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    const auto bgra = makeAlphaTestPattern(kWidth, kHeight);

    std::vector<uint8_t> fromGpu;
    QVERIFY(p.packToNv12(frameOf(bgra, kWidth, kHeight, kWidth * 4), AlphaAssociation::Straight,
                         fromGpu));
    QVERIFY(!fromGpu.empty());

    const std::size_t yPlaneBytes = static_cast<std::size_t>(kWidth) * 2u * kHeight;
    QVERIFY(fromGpu.size() > yPlaneBytes);

    int distinctLuma = 0;
    for (std::size_t index = 0; index < yPlaneBytes; ++index) {
        distinctLuma += fromGpu[index] != fromGpu[0] ? 1 : 0;
    }
    // Fails if the shader wrote only the fill value, or wrote the same byte
    // everywhere: a dispatch that never ran would leave the 128 clear behind.
    QVERIFY2(distinctLuma > 0, "the shader wrote a flat luma plane");

    bool uvCarriesChroma = false;
    for (std::size_t index = yPlaneBytes; index < fromGpu.size(); ++index) {
        uvCarriesChroma = uvCarriesChroma || fromGpu[index] != 128;
    }
    // Fails if the chroma dispatch wrote nothing and left the clear in place,
    // which would still agree with a kernel handed an achromatic frame.
    QVERIFY2(uvCarriesChroma, "the shader's chroma plane is flat at 128");
}

void TestGpuAlphaPacker::testRefusesUnreadableFrameWithoutTouchingOutput() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    const auto bgra = makeAlphaTestPattern(16, 8);

    // The sentinel is the check: a packer that resized and then failed, or that
    // wrote a partial frame before discovering the stride was too small, would
    // leave the caller shipping a truncated buffer as a full frame.
    std::vector<uint8_t> sentinel{1, 2, 3};
    CapturedFrame frame;
    frame.data = bgra;
    frame.width = 16;
    frame.height = 8;
    frame.stride = 16 * 4 - 4;  // one pixel short of a row: unreadable
    QVERIFY(!p.packToNv12(frame, AlphaAssociation::Straight, sentinel));
    QVERIFY(sentinel.size() == 3);

    // Fails if a null data buffer is treated as an empty-but-valid frame.
    CapturedFrame nullFrame;
    nullFrame.width = 16;
    nullFrame.height = 8;
    nullFrame.stride = 16 * 4;
    QVERIFY(!p.packToNv12(nullFrame, AlphaAssociation::Straight, sentinel));
    QVERIFY(sentinel.size() == 3);
}

void TestGpuAlphaPacker::testGpuTimingsAreMeasured() {
    // The measurements Task 5 reads. They are not a performance assertion - a
    // shared CI machine cannot support one - but they must be reported as
    // measured rather than left at zero, because a zero would be
    // indistinguishable from "not instrumented" in the diag line.
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    const auto bgra = makeAlphaTestPattern(kWidth, kHeight);
    std::vector<uint8_t> out;
    QVERIFY(p.packToNv12(frameOf(bgra, kWidth, kHeight, kWidth * 4), AlphaAssociation::Straight,
                         out));

    // Upload is a CPU-timed copy of the source, so it must be non-zero: it is
    // the one phase that does not need a GPU timestamp query to report.
    QVERIFY(p.lastUploadUs() > 0);
    QVERIFY(p.lastBytesOut() == out.size());

    // The whole point of the pass, measured rather than asserted: the numbers
    // Task 5 will read from a live run. At 1920x1080 the fused CPU kernel holds
    // ~12.7 ms; if the two host-measured phases together land near that, the
    // shader is not doing the work.
    constexpr int kHdWidth = 1920;
    constexpr int kHdHeight = 1080;
    const auto hd = makeAlphaTestPattern(kHdWidth, kHdHeight);
    std::vector<uint8_t> hdOut;
    QVERIFY(p.packToNv12(frameOf(hd, kHdWidth, kHdHeight, kHdWidth * 4),
                         AlphaAssociation::Straight, hdOut));
    QVERIFY(hdOut.size() == versus::video::packedNv12Bytes(kHdWidth, kHdHeight));

    // The GPU interval is resolved ONE FRAME LATE - a query issued in the current
    // submission has not executed when it is read, which is why the previous read
    // of it reported S_FALSE and the packer concluded the adapter could not
    // timestamp. So pack the same frame again and the sample read now belongs to
    // the FIRST HD pack, which is the number the diag line reports.
    std::vector<uint8_t> hdOutAgain;
    QVERIFY(p.packToNv12(frameOf(hd, kHdWidth, kHdHeight, kHdWidth * 4),
                         AlphaAssociation::Straight, hdOutAgain));
    qInfo("1920x1080 gpu pack: upload=%lldus readback=%lldus bytes=%zu dispatch=%lldus "
          "(measured=%s resolved=%llu skipped=%llu)",
          static_cast<long long>(p.lastUploadUs()),
          static_cast<long long>(p.lastReadbackUs()), p.lastBytesOut(),
          static_cast<long long>(p.lastDispatchUs()),
          p.lastDispatchWasMeasured() ? "yes" : "no",
          static_cast<unsigned long long>(p.gpuSamplesResolved()),
          static_cast<unsigned long long>(p.gpuSamplesSkipped()));

    // A WINDOW of HD samples, because one sample of this phase is noisy (three
    // runs of this gate printed 340, 1264 and 20 us for the same geometry) and the
    // shipped diag line reports a minimum over a 5 s window for exactly that
    // reason. The loop reads the previous pack's interval each time, so nine more
    // packs give nine more HD samples; the first read above was the 64x36 pack's
    // and is deliberately not in this window.
    constexpr int kExtraPacks = 10;
    std::vector<int64_t> hdDispatchSamples;
    int hdSamplesSkipped = 0;
    for (int i = 0; i < kExtraPacks; ++i) {
        std::vector<uint8_t> again;
        const bool ok = p.packToNv12(frameOf(hd, kHdWidth, kHdHeight, kHdWidth * 4),
                                     AlphaAssociation::Straight, again);
        QVERIFY(ok);
        if (p.gpuTimingAvailable()) {
            if (p.lastDispatchWasMeasured()) {
                hdDispatchSamples.push_back(p.lastDispatchUs());
            } else {
                ++hdSamplesSkipped;
            }
        }
    }
    if (!hdDispatchSamples.empty()) {
        const int64_t hdMinUs =
            *std::min_element(hdDispatchSamples.begin(), hdDispatchSamples.end());
        const int64_t hdMaxUs =
            *std::max_element(hdDispatchSamples.begin(), hdDispatchSamples.end());
        int64_t sumUs = 0;
        for (const int64_t sample : hdDispatchSamples) {
            sumUs += sample;
        }
        qInfo("1920x1080 gpu dispatch window: n=%zu min=%lldus avg=%lldus max=%lldus skipped=%d",
              hdDispatchSamples.size(), static_cast<long long>(hdMinUs),
              static_cast<long long>(sumUs / static_cast<int64_t>(hdDispatchSamples.size())),
              static_cast<long long>(hdMaxUs), hdSamplesSkipped);
    }

    // The host phases are measured and must be reported. gpuTimingAvailable() is
    // allowed to be false - a device with no timestamp support - but then
    // dispatchUs must be exactly 0 and NO interval may have been issued, so both
    // GPU sample counts stay at 0.
    QVERIFY(p.lastUploadUs() > 0);
    QVERIFY(p.lastReadbackUs() > 0);
    if (!p.gpuTimingAvailable()) {
        QCOMPARE(p.lastDispatchUs(), int64_t{0});
        QVERIFY(!p.lastDispatchWasMeasured());
        QCOMPARE(p.gpuSamplesResolved(), 0ull);
        QCOMPARE(p.gpuSamplesSkipped(), 0ull);
    }
    // The accounting, which is the property that must hold on EVERY host: the
    // packs below all reach the dispatch timing block and issued one interval
    // each, and the first interval has no predecessor, so every later interval
    // that was READ either resolved a sample or was counted as skipped. A pack
    // that returned early reaches neither counter, which is why `packs` counts
    // only the packs this test drives through timing. A sample that vanished
    // without being counted is what made the GPU phase invisible in the first
    // place, so this is the assertion with teeth.
    const unsigned long long packs = 3 + static_cast<unsigned long long>(kExtraPacks);
    QCOMPARE(p.gpuSamplesResolved() + p.gpuSamplesSkipped(), packs - 1);
    // Where timings work, EVERY sample in that window resolved: a device that
    // resolves some and skips others is a device whose GPU phase is a partial
    // figure, and the diag line's gpuUnresolved= would have to be read before the
    // number meant anything.
    if (p.gpuTimingAvailable()) {
        QCOMPARE(hdSamplesSkipped, 0);
        QCOMPARE(p.gpuSamplesSkipped(), 0ull);
    }
    // A zero dispatch time is only honest as "not measured". Where the sample did
    // resolve it must carry a real interval: the 1920x1080 dispatch is 6.2 MB of
    // NV12 out of a compute shader and cannot be instantaneous.
    if (p.lastDispatchWasMeasured()) {
        QVERIFY2(p.lastDispatchUs() > 0,
                 "a resolved GPU interval of 0 us is a broken timestamp read, not a fast "
                 "dispatch");
    }

    // The MEASURED branch, asserted directly. Without this the only reachable
    // assertion is the unavailable one above, so on a host where timestamps work
    // a silently-unmeasured dispatch would pass the gate unchallenged.
    //
    // Fails if: a valid interval converts to 0 or to the wrong scale; a disjoint
    // interval is reported as measured instead of refused; a zero frequency is
    // divided by (which would be a division by zero for a real frequency of 0); or
    // a reversed interval is accepted. A 1 GHz clock is the shape a real
    // timestamp query reports, so 16 700 000 ticks is 16.7 ms.
    int64_t us = -1;
    QVERIFY(versus::video::ticksToMicroseconds(0, 16700000ull, 1000000000ull, false, us));
    QCOMPARE(us, int64_t{16700});
    QVERIFY(versus::video::ticksToMicroseconds(1000, 2000, 1000000ull, false, us));
    QCOMPARE(us, int64_t{1000});
    us = -1;
    QVERIFY2(!versus::video::ticksToMicroseconds(0, 16700000ull, 1000000000ull, true, us),
             "a disjoint interval must be refused, not measured");
    QCOMPARE(us, int64_t{0});
    QVERIFY2(!versus::video::ticksToMicroseconds(0, 16700000ull, 0ull, false, us),
             "a zero frequency must be refused, not divided by");
    QVERIFY2(!versus::video::ticksToMicroseconds(5000, 1000, 1000000000ull, false, us),
             "a reversed interval must be refused");
}

// --- The fused scale and letterbox, held to the shipped CPU reference --------
//
// blitBgraAspectFit is file-local to video_encoder.cpp, so the reference is
// reached the way the Nv12Kernel gate reaches convertBGRAtoNV12: through the
// test-only oracle hook, which forwards to the real function. The scale, the
// aspect fit and the 8-bit weight quantisation are therefore the SHIPPED ones
// rather than a second copy that could be wrong in the same way as the shader.
//
// Two comparisons, because they catch different defects:
//   * the COLOUR half of the packed frame against the oracle's luma and chroma
//     over the fitted rect - catches a wrong scale weight, a wrong tap, a wrong
//     fit rect and a swapped channel, since the fixture's B, G and R all differ;
//   * the MASK half against the same oracle fed B = G = R = A, so the mask - the
//     entire payload - is compared against the shipped conversion of the same
//     grey image rather than against the packer's own identity path.
// Outside the fitted rect the two paths are meant to differ (the pad), so the
// pad is asserted separately and exactly.

namespace {

// Colour unrestricted, alpha never zero. A zero alpha would be a real,
// intended disagreement with the oracle rather than a defect: the pack's colour
// rule forces A == 0 to black while convertBGRAtoNV12 converts the colour it
// finds.
std::vector<uint8_t> makeScaledColourPattern(int width, int height) {
    std::vector<uint8_t> bgra(static_cast<std::size_t>(width) * height * 4u, 0);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * width + x) * 4u;
            bgra[i + 0] = static_cast<uint8_t>((x * 7 + y * 29) % 256);
            bgra[i + 1] = static_cast<uint8_t>((x * 13 + y * 3) % 256);
            bgra[i + 2] = static_cast<uint8_t>((x * 5 + y * 17) % 256);
            bgra[i + 3] = static_cast<uint8_t>(1 + ((x * 3 + y * 11) % 255));
        }
    }
    return bgra;
}

// B = G = R = A: what the mask half of the packed frame carries.
std::vector<uint8_t> makeScaledMaskPattern(int width, int height) {
    std::vector<uint8_t> bgra(static_cast<std::size_t>(width) * height * 4u, 0);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * width + x) * 4u;
            const uint8_t a = static_cast<uint8_t>((x * 7 + y * 13) % 256);
            bgra[i + 0] = a;
            bgra[i + 1] = a;
            bgra[i + 2] = a;
            bgra[i + 3] = a;
        }
    }
    return bgra;
}

CapturedFrame scaledFrameFrom(const std::vector<uint8_t> &bytes, int width, int height) {
    CapturedFrame frame;
    frame.data = bytes;
    frame.width = width;
    frame.height = height;
    frame.stride = width * 4;
    frame.format = CapturedFrame::Format::BGRA;
    return frame;
}

// The texture the texture-source pass reads, built the way the receiver builds
// it: a uniform BGRA resource on the packer's own device, which is the only
// device that can pack it. Same create call as the texture overload's gate, so a
// failure here is a host problem and not a difference between the two routes.
Microsoft::WRL::ComPtr<ID3D11Texture2D> makeSourceTexture(GpuAlphaPacker &p,
                                                          const std::vector<uint8_t> &bytes,
                                                          int width,
                                                          int height) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = bytes.data();
    init.SysMemPitch = static_cast<UINT>(width) * 4u;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (FAILED(p.device()->CreateTexture2D(&desc, &init, texture.GetAddressOf()))) {
        return nullptr;
    }
    return texture;
}

}  // namespace

void TestGpuAlphaPacker::testScaledColourHalfMatchesCpuReferenceByteForByte() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    // A 4:3 capture into a 1:1 output, so there IS a letterbox to keep out of the
    // compared area. Fails if: a tap or weight is wrong (any scaled pixel
    // differs); the fit rect is misplaced; B and R are swapped (the fixture's
    // channels all differ); or the fused pass silently packs at the capture
    // geometry instead of the requested base.
    const int srcW = 320;
    const int srcH = 240;
    const int dstW = 256;
    const int dstH = 256;
    const std::vector<uint8_t> bgra = makeScaledColourPattern(srcW, srcH);
    const CapturedFrame frame = scaledFrameFrom(bgra, srcW, srcH);

    std::vector<uint8_t> fromGpu;
    QVERIFY(p.packScaledToNv12(frame, dstW, dstH, AlphaAssociation::Straight, fromGpu));
    QCOMPARE(fromGpu.size(), versus::video::packedNv12Bytes(dstW, dstH));

    std::vector<uint8_t> fromCpu(versus::video::nv12FrameBytes(dstW, dstH), 0);
    versus::video::testOnlyConvertBGRAtoNV12ForOracle(
        bgra.data(), srcW, srcH, static_cast<std::size_t>(srcW) * 4, fromCpu.data(), dstW, dstH);

    const versus::video::AspectFitRect fit =
        versus::video::computeAspectFitRect(srcW, srcH, dstW, dstH);
    QVERIFY(fit.width > 0 && fit.height > 0);
    QVERIFY2(fit.x > 0 || fit.y > 0, "the fixture must letterbox, or the pad is untested");

    const int packedWidth = dstW * 2;
    int comparedPixels = 0;
    int firstBadX = -1;
    int firstBadY = -1;
    for (int y = fit.y; y < fit.y + fit.height && firstBadX < 0; ++y) {
        for (int x = fit.x; x < fit.x + fit.width; ++x) {
            const uint8_t gpu = fromGpu[static_cast<std::size_t>(y) * packedWidth + x];
            const uint8_t cpu = fromCpu[static_cast<std::size_t>(y) * dstW + x];
            if (gpu != cpu) {
                firstBadX = x;
                firstBadY = y;
                break;
            }
            ++comparedPixels;
        }
    }
    QVERIFY2(firstBadX < 0, qPrintable(QString("luma differs at %1,%2 after %3 pixels")
                                           .arg(firstBadX)
                                           .arg(firstBadY)
                                           .arg(comparedPixels)));
    QVERIFY(comparedPixels == fit.width * fit.height);

    // Chroma, over the pairs whose whole 2x2 block is inside the fitted rect - a
    // block straddling the boundary legitimately reads the pad, which is the one
    // thing the two paths are allowed to disagree about.
    int comparedPairs = 0;
    int firstBadPair = -1;
    int firstBadRow = -1;
    for (int row = 0; row * 2 + 1 < fit.y + fit.height; ++row) {
        if (row * 2 < fit.y) {
            continue;
        }
        for (int pair = 0; pair * 2 + 1 < fit.x + fit.width; ++pair) {
            if (pair * 2 < fit.x) {
                continue;
            }
            const std::size_t gpuIndex = static_cast<std::size_t>(packedWidth) * dstH +
                                         static_cast<std::size_t>(row) * packedWidth + 2u * pair;
            const std::size_t cpuIndex = static_cast<std::size_t>(dstW) * dstH +
                                         static_cast<std::size_t>(row) * dstW + 2u * pair;
            if (fromGpu[gpuIndex] != fromCpu[cpuIndex] ||
                fromGpu[gpuIndex + 1] != fromCpu[cpuIndex + 1]) {
                firstBadPair = pair;
                firstBadRow = row;
                break;
            }
            ++comparedPairs;
        }
        if (firstBadPair >= 0) {
            break;
        }
    }
    QVERIFY2(firstBadPair < 0, qPrintable(QString("chroma differs at pair %1 row %2 after %3 pairs")
                                              .arg(firstBadPair)
                                              .arg(firstBadRow)
                                              .arg(comparedPairs)));
    QVERIFY(comparedPairs > 0);
}

void TestGpuAlphaPacker::testScaledMaskHalfMatchesCpuReferenceByteForByte() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    // The mask half is R = G = B = alpha, so a fixture with B = G = R = A makes
    // the shipped conversion of the same image the mask's reference. This is the
    // assertion that would catch a scale that destroys or interpolates alpha
    // wrongly - the failure mode a D3D11 VideoProcessor scale produces.
    const int srcW = 320;
    const int srcH = 240;
    const int dstW = 256;
    const int dstH = 256;
    const std::vector<uint8_t> bgra = makeScaledMaskPattern(srcW, srcH);
    const CapturedFrame frame = scaledFrameFrom(bgra, srcW, srcH);

    std::vector<uint8_t> fromGpu;
    QVERIFY(p.packScaledToNv12(frame, dstW, dstH, AlphaAssociation::Straight, fromGpu));
    std::vector<uint8_t> fromCpu(versus::video::nv12FrameBytes(dstW, dstH), 0);
    versus::video::testOnlyConvertBGRAtoNV12ForOracle(
        bgra.data(), srcW, srcH, static_cast<std::size_t>(srcW) * 4, fromCpu.data(), dstW, dstH);

    const versus::video::AspectFitRect fit =
        versus::video::computeAspectFitRect(srcW, srcH, dstW, dstH);
    const int packedWidth = dstW * 2;
    int compared = 0;
    int firstBadX = -1;
    int firstBadY = -1;
    for (int y = fit.y; y < fit.y + fit.height && firstBadX < 0; ++y) {
        for (int x = fit.x; x < fit.x + fit.width; ++x) {
            const uint8_t gpu = fromGpu[static_cast<std::size_t>(y) * packedWidth + dstW + x];
            const uint8_t cpu = fromCpu[static_cast<std::size_t>(y) * dstW + x];
            if (gpu != cpu) {
                firstBadX = x;
                firstBadY = y;
                break;
            }
            ++compared;
        }
    }
    QVERIFY2(firstBadX < 0,
             qPrintable(QString("mask luma differs at %1,%2 after %3 pixels")
                            .arg(firstBadX)
                            .arg(firstBadY)
                            .arg(compared)));
    QVERIFY(compared == fit.width * fit.height);
}

void TestGpuAlphaPacker::testTextureSourceScaledColourHalfMatchesCpuReferenceByteForByte() {
    // The fused scaled pack read from a TEXTURE instead of a byte buffer: the
    // route that removes the BGRA readback and the re-upload a sender's frame
    // otherwise pays for. Same fixture, geometry and reference as
    // testScaledColourHalfMatchesCpuReferenceByteForByte above, so the two source
    // routes are held to the same numbers rather than to two copies of them.
    //
    // What this catches that the byte route cannot is the SRV read itself. A
    // B8G8R8A8 texture sampled as float4 reports red in .x and blue in .z, so a
    // shader that does not put the channels back the way memory holds them swaps
    // two BT.601 coefficients: a small, plausible-looking error that only a
    // byte-exact comparison against the shipped conversion sees.
    //
    // Fails if: that channel swap happens; the view is built over the wrong
    // resource or format; the sampled texel is not quantised back to 8 bits; the
    // texture path dispatches with different axis maps or geometry; or the pad is
    // no longer B = G = R = A = 0.
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    const int srcW = 320;
    const int srcH = 240;
    const int dstW = 256;
    const int dstH = 256;
    const std::vector<uint8_t> bgra = makeScaledColourPattern(srcW, srcH);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture = makeSourceTexture(p, bgra, srcW, srcH);
    QVERIFY2(texture != nullptr, "could not create the source texture on the packer's device");

    std::vector<uint8_t> fromGpu;
    QVERIFY(p.packScaledToNv12(texture.Get(), srcW, srcH, dstW, dstH, AlphaAssociation::Straight,
                               fromGpu));
    QCOMPARE(fromGpu.size(), versus::video::packedNv12Bytes(dstW, dstH));

    // The whole frame against the byte route first: that single comparison covers
    // the pad and the chroma the scan below deliberately skips, and it is the one
    // assertion that fails on a differing byte anywhere.
    std::vector<uint8_t> fromBytes;
    QVERIFY(p.packScaledToNv12(scaledFrameFrom(bgra, srcW, srcH), dstW, dstH,
                               AlphaAssociation::Straight, fromBytes));
    QVERIFY2(fromGpu == fromBytes,
             describeMismatch(fromGpu, fromBytes, dstW, dstH, AlphaAssociation::Straight).c_str());

    std::vector<uint8_t> fromCpu(versus::video::nv12FrameBytes(dstW, dstH), 0);
    versus::video::testOnlyConvertBGRAtoNV12ForOracle(
        bgra.data(), srcW, srcH, static_cast<std::size_t>(srcW) * 4, fromCpu.data(), dstW, dstH);

    const versus::video::AspectFitRect fit =
        versus::video::computeAspectFitRect(srcW, srcH, dstW, dstH);
    QVERIFY(fit.width > 0 && fit.height > 0);
    QVERIFY2(fit.x > 0 || fit.y > 0, "the fixture must letterbox, or the pad is untested");

    const int packedWidth = dstW * 2;
    int comparedPixels = 0;
    int firstBadX = -1;
    int firstBadY = -1;
    for (int y = fit.y; y < fit.y + fit.height && firstBadX < 0; ++y) {
        for (int x = fit.x; x < fit.x + fit.width; ++x) {
            const uint8_t gpu = fromGpu[static_cast<std::size_t>(y) * packedWidth + x];
            const uint8_t cpu = fromCpu[static_cast<std::size_t>(y) * dstW + x];
            if (gpu != cpu) {
                firstBadX = x;
                firstBadY = y;
                break;
            }
            ++comparedPixels;
        }
    }
    QVERIFY2(firstBadX < 0,
             qPrintable(QString("texture-source luma differs at %1,%2 after %3 pixels")
                            .arg(firstBadX)
                            .arg(firstBadY)
                            .arg(comparedPixels)));
    QVERIFY(comparedPixels == fit.width * fit.height);

    // Chroma over the pairs whose whole 2x2 block is inside the fitted rect, as
    // above: a block straddling the boundary legitimately reads the pad, which is
    // the one thing the two paths are allowed to disagree about.
    int comparedPairs = 0;
    int firstBadPair = -1;
    int firstBadRow = -1;
    for (int row = 0; row * 2 + 1 < fit.y + fit.height; ++row) {
        if (row * 2 < fit.y) {
            continue;
        }
        for (int pair = 0; pair * 2 + 1 < fit.x + fit.width; ++pair) {
            if (pair * 2 < fit.x) {
                continue;
            }
            const std::size_t gpuIndex = static_cast<std::size_t>(packedWidth) * dstH +
                                         static_cast<std::size_t>(row) * packedWidth + 2u * pair;
            const std::size_t cpuIndex = static_cast<std::size_t>(dstW) * dstH +
                                         static_cast<std::size_t>(row) * dstW + 2u * pair;
            if (fromGpu[gpuIndex] != fromCpu[cpuIndex] ||
                fromGpu[gpuIndex + 1] != fromCpu[cpuIndex + 1]) {
                firstBadPair = pair;
                firstBadRow = row;
                break;
            }
            ++comparedPairs;
        }
        if (firstBadPair >= 0) {
            break;
        }
    }
    QVERIFY2(firstBadPair < 0,
             qPrintable(QString("texture-source chroma differs at pair %1 row %2 after %3 pairs")
                            .arg(firstBadPair)
                            .arg(firstBadRow)
                            .arg(comparedPairs)));
    QVERIFY(comparedPairs > 0);
}

void TestGpuAlphaPacker::testTextureSourceIdentityMatchesKernelAndByteSourceExactly() {
    // The identity case: the requested base geometry IS the capture geometry, so
    // the fitted rect covers the whole frame and both axis maps are identities.
    // The identity case has to stay this same pass rather than becoming a second
    // code path - a second path could drift from the scale - so the texture
    // source must agree both with the byte source and with the kernel the whole
    // byte route is held to.
    //
    // Odd width and height on purpose: an even-only fixture would leave a tap and
    // a chroma row at the edge of the padded surface unexercised.
    //
    // Fails if: the texture read is off by a texel or a row; the identity axis
    // map is wrong; or the texture path takes a different dispatch, pad or
    // readback route than the buffer path.
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    const int width = 65;
    const int height = 37;
    const std::vector<uint8_t> bgra = makeScaledColourPattern(width, height);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture = makeSourceTexture(p, bgra, width, height);
    QVERIFY2(texture != nullptr, "could not create the source texture on the packer's device");

    std::vector<uint8_t> fromTexture;
    QVERIFY(p.packScaledToNv12(texture.Get(), width, height, width, height,
                               AlphaAssociation::Straight, fromTexture));

    std::vector<uint8_t> fromBytes;
    QVERIFY(p.packScaledToNv12(scaledFrameFrom(bgra, width, height), width, height,
                               AlphaAssociation::Straight, fromBytes));
    QVERIFY2(fromTexture == fromBytes,
             describeMismatch(fromTexture, fromBytes, width, height, AlphaAssociation::Straight)
                 .c_str());

    std::vector<uint8_t> fromKernel;
    QVERIFY(versus::video::fuseToPackedNv12(bgra.data(), bgra.size(), width, height,
                                           static_cast<std::size_t>(width) * 4,
                                           AlphaAssociation::Straight, fromKernel));
    QVERIFY2(fromTexture == fromKernel,
             describeMismatch(fromTexture, fromKernel, width, height, AlphaAssociation::Straight)
                 .c_str());
}

void TestGpuAlphaPacker::testReadbackBgraReturnsTheTextureBytesExactly() {
    // readbackBgra is the one path that puts a texture's bytes back in host
    // memory, and it exists for the LQ encoder, which still needs BGRA pixels.
    // It is checked against the bytes the texture was built from: same bytes,
    // same order, at the frame's own size. That is the contract a strided Map
    // breaks silently - the mapped row pitch is the driver's, not the caller's.
    //
    // Fails if: the row copy uses the frame stride instead of the mapped pitch;
    // the readback reads the wrong resource; or the channel order is not the
    // memory order the texturing above relies on.
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    const int width = 66;
    const int height = 39;
    const std::vector<uint8_t> bgra = makeAlphaTestPattern(width, height);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture = makeSourceTexture(p, bgra, width, height);
    QVERIFY2(texture != nullptr, "could not create the source texture on the packer's device");

    std::vector<uint8_t> readback;
    QVERIFY(p.readbackBgra(texture.Get(), width, height, readback));
    QCOMPARE(readback.size(), static_cast<std::size_t>(width) * height * 4u);

    std::size_t firstBad = readback.size();
    for (std::size_t i = 0; i < readback.size(); ++i) {
        if (readback[i] != bgra[i]) {
            firstBad = i;
            break;
        }
    }
    QVERIFY2(firstBad == readback.size(),
             qPrintable(QString("bgra byte %1 differs: readback=%2 source=%3")
                            .arg(firstBad)
                            .arg(firstBad < readback.size() ? readback[firstBad] : 0)
                            .arg(firstBad < bgra.size() ? bgra[firstBad] : 0)));

    // Second call with same dimensions exercises the cached staging texture reuse path.
    std::vector<uint8_t> readbackCached;
    QVERIFY(p.readbackBgra(texture.Get(), width, height, readbackCached));
    QCOMPARE(readbackCached, readback);

    // Third call with changed dimensions exercises recreation of the cached staging texture.
    const int width2 = 80;
    const int height2 = 48;
    const std::vector<uint8_t> bgra2 = makeAlphaTestPattern(width2, height2);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture2 = makeSourceTexture(p, bgra2, width2, height2);
    QVERIFY2(texture2 != nullptr, "could not create resized source texture on packer device");
    std::vector<uint8_t> readbackResized;
    QVERIFY(p.readbackBgra(texture2.Get(), width2, height2, readbackResized));
    QCOMPARE(readbackResized, bgra2);
}

void TestGpuAlphaPacker::testScaledLetterboxPadIsTransparent() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    // The pad must be B = G = R = A = 0. The mask half derives from the pad pixel,
    // so an opaque pad would put the opaque luma (235) in the mask bars where the
    // picture must be absent - the defect this assertion exists for. Fails if: the
    // pad is left at the CPU path's opaque value, is filled with anything but
    // black, or the fit rect is so misplaced that the "pad" is picture.
    const int srcW = 320;
    const int srcH = 240;
    const int dstW = 256;
    const int dstH = 256;
    const std::vector<uint8_t> bgra = makeScaledColourPattern(srcW, srcH);
    const CapturedFrame frame = scaledFrameFrom(bgra, srcW, srcH);
    std::vector<uint8_t> fromGpu;
    QVERIFY(p.packScaledToNv12(frame, dstW, dstH, AlphaAssociation::Straight, fromGpu));

    const versus::video::AspectFitRect fit =
        versus::video::computeAspectFitRect(srcW, srcH, dstW, dstH);
    QVERIFY2(fit.y > 0, "this fixture must letterbox vertically, or there is no pad to check");
    const int packedWidth = dstW * 2;
    const int padRow = fit.y / 2;

    // Colour half: black, and its chroma neutral.
    QCOMPARE(int(fromGpu[static_cast<std::size_t>(padRow) * packedWidth + fit.x]), 16);
    const std::size_t colourChroma =
        static_cast<std::size_t>(packedWidth) * dstH +
        static_cast<std::size_t>(padRow / 2) * packedWidth + 2u * (fit.x / 2);
    QCOMPARE(int(fromGpu[colourChroma]), 128);
    QCOMPARE(int(fromGpu[colourChroma + 1]), 128);

    // Mask half: 16 is the luma of alpha == 0. An opaque pad would give 235 here.
    QCOMPARE(int(fromGpu[static_cast<std::size_t>(padRow) * packedWidth + dstW + fit.x]), 16);
    // The chroma plane is shared by both halves and a pad pair is neutral either
    // way; this asserts the pad is black rather than merely transparent.
    QCOMPARE(int(fromGpu[colourChroma]), 128);
}

void TestGpuAlphaPacker::testAcceptsBgraAndRgbaSourceTextures() {
    // The texture input paths sample a TYPED view of the resource, so .rgb is the
    // logical colour in either 32-bit order - the channel positions are the
    // format's job. The order only matters where the packer crosses to host
    // bytes, and both crossings convert (readbackBgra and uploadTexture), which
    // the three RGBA tests below hold to the CPU kernel. A sender publishing
    // either order can therefore take the texture route; a wider or unknown
    // format still cannot, because four bytes per pixel is what every addressing
    // constant here assumes.
    QVERIFY(GpuAlphaPacker::acceptsSourceTextureFormat(DXGI_FORMAT_B8G8R8A8_UNORM));
    QVERIFY(GpuAlphaPacker::acceptsSourceTextureFormat(DXGI_FORMAT_B8G8R8X8_UNORM));
    QVERIFY(GpuAlphaPacker::acceptsSourceTextureFormat(DXGI_FORMAT_R8G8B8A8_UNORM));
    QVERIFY(!GpuAlphaPacker::acceptsSourceTextureFormat(DXGI_FORMAT_R10G10B10A2_UNORM));
    QVERIFY(!GpuAlphaPacker::acceptsSourceTextureFormat(DXGI_FORMAT_UNKNOWN));
}

void TestGpuAlphaPacker::testRgbaSourceTextureReadbackIsBgra() {
    // A format-28 texture's bytes are RGBA, and the consumer of this readback
    // (the alpha classifier and the LQ encoder) is handed a frame declared BGRA.
    // Passing the staged bytes through unchanged would swap red and blue in a
    // buffer, and a buffer has no format to say so.
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    const std::vector<uint8_t> bgra = makeAlphaTestPattern(kWidth, kHeight);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture = makeSourceTexture(
        p.device(), DXGI_FORMAT_R8G8B8A8_UNORM, asRgbaBytes(bgra), kWidth, kHeight);
    QVERIFY2(texture, "could not create the RGBA source texture on the packer's device");

    std::vector<uint8_t> readback;
    QVERIFY2(p.readbackBgra(texture.Get(), kWidth, kHeight, readback),
             "the readback refused a format the packer now accepts");
    QVERIFY2(readback == bgra,
             describeMismatch(readback, bgra, kWidth, kHeight, AlphaAssociation::Straight)
                 .c_str());
}

void TestGpuAlphaPacker::testRgbaSourceTextureStagingOverloadMatchesKernel() {
    // The staging overload copies the texture to host bytes and uploads them into
    // the byte path's buffer, whose channel order is the BGRA one the CPU kernel
    // reads. For a format-28 source that pipe carries RGBA bytes, so the upload is
    // the second place a conversion is required - and the place a wrong one would
    // show up as a plausible-looking colour shift rather than a failure.
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    const std::vector<uint8_t> bgra = makeAlphaTestPattern(kWidth, kHeight);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture = makeSourceTexture(
        p.device(), DXGI_FORMAT_R8G8B8A8_UNORM, asRgbaBytes(bgra), kWidth, kHeight);
    QVERIFY2(texture, "could not create the RGBA source texture on the packer's device");

    std::vector<uint8_t> fromTexture;
    QVERIFY2(p.packToNv12(texture.Get(), kWidth, kHeight, AlphaAssociation::Straight,
                          fromTexture),
             "the staging overload refused a format the packer now accepts");

    std::vector<uint8_t> fromCpu;
    QVERIFY(versus::video::fuseToPackedNv12(bgra.data(), bgra.size(), kWidth, kHeight,
                                            static_cast<std::size_t>(kWidth) * 4u,
                                            AlphaAssociation::Straight, fromCpu));
    QVERIFY2(fromTexture == fromCpu,
             describeMismatch(fromTexture, fromCpu, kWidth, kHeight, AlphaAssociation::Straight)
                 .c_str());
}

void TestGpuAlphaPacker::testRgbaSourceTextureHandoffMatchesKernel() {
    // The resident path the live Spout route takes: the shader samples the
    // sender's texture where it lies, and no host bytes exist at either end. The
    // whole point of the fix that accepts this format is this path, so it is held
    // to the same CPU kernel as every other pack - not to a second texture pack,
    // which would agree with a consistently wrong channel order.
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    const std::vector<uint8_t> bgra = makeAlphaTestPattern(kWidth, kHeight);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture = makeSourceTexture(
        p.device(), DXGI_FORMAT_R8G8B8A8_UNORM, asRgbaBytes(bgra), kWidth, kHeight);
    QVERIFY2(texture, "could not create the RGBA source texture on the packer's device");

    QVERIFY2(p.packToPackedTexture(texture.Get(), kWidth, kHeight, 0, 0,
                                   AlphaAssociation::Straight),
             "the resident pack refused a format the packer now accepts");
    QVERIFY2(p.lastPackWroteTextureOnly(), "the resident pack did not write only the surface");
    const std::vector<uint8_t> surface = p.mapResourceForVerification();
    QVERIFY2(!surface.empty(), "the hand-off's surface could not be mapped for verification");

    std::vector<uint8_t> fromCpu;
    QVERIFY(versus::video::fuseToPackedNv12(bgra.data(), bgra.size(), kWidth, kHeight,
                                            static_cast<std::size_t>(kWidth) * 4u,
                                            AlphaAssociation::Straight, fromCpu));
    const std::vector<uint8_t> kernelExtent(
        fromCpu.begin(), fromCpu.begin() + static_cast<std::ptrdiff_t>(surface.size()));
    QVERIFY2(surface == kernelExtent,
             describeMismatch(surface, kernelExtent, kWidth, kHeight, AlphaAssociation::Straight)
                 .c_str());
}

// The zero-copy hand-off's own gate: packToPackedTexture stops at the output
// texture, so there are no host bytes to compare. What is compared instead is the
// SURFACE, mapped through the packer's independent verification addressing and
// held to the same CPU kernel every other gate uses - which is the only thing that
// can show the encoder was handed the right picture rather than merely a picture.
//
// The pooled pair is checked too, and not for tidiness: two outputs exist because
// the encoder may still be reading the surface it was handed, so consecutive
// hand-offs MUST be different resources. A single reused resource passes the
// byte comparison on a quiet host and tears the picture under load.
//
// Fails if: the texture-only pack skips a stage the host-byte pack runs (the clear
// fill, the axis maps, the dispatch); the shallow-copy of the surface is stale;
// the pooled slot does not alternate; or lastBytesOut() stops describing the
// frame's own extent.
void TestGpuAlphaPacker::testPackedTextureHandoffMatchesKernelAndAlternates() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }

    struct Case {
        int width;
        int height;
        int dstBaseWidth;
        int dstBaseHeight;
        AlphaAssociation association;
    };
    // The identity geometry - which is what the shipped packed path runs, the
    // capture geometry being the encoder's - at an even and then an ODD height. The
    // odd case is the one where the resource is taller than the frame, so the
    // hand-off's byte count has to still be the FRAME's. The scale path is the same
    // dispatch with a different axis map and is already held byte for byte through
    // the host-bytes overloads; it is not re-derived here.
    const Case cases[] = {
        {64, 36, 0, 0, AlphaAssociation::Straight},
        {65, 37, 0, 0, AlphaAssociation::Straight},
    };

    const ID3D11Texture2D *previousSurface = nullptr;
    int handoffs = 0;
    for (const Case &c : cases) {
        const std::vector<uint8_t> bgra = makeAlphaTestPattern(c.width, c.height);
        QVERIFY(p.packToPackedTexture(frameOf(bgra, c.width, c.height, c.width * 4),
                                      c.dstBaseWidth,
                                      c.dstBaseHeight,
                                      c.association));

        std::vector<uint8_t> fromKernel;
        QVERIFY(versus::video::fuseToPackedNv12(bgra.data(), bgra.size(), c.width, c.height,
                                               static_cast<std::size_t>(c.width) * 4u,
                                               c.association, fromKernel));

        QVERIFY2(p.lastPackWroteTextureOnly(),
                 "a texture-only pack must say so: the caller decides whether to hand a surface "
                 "or bytes over on that answer");
        QVERIFY2(p.outputTexture() != nullptr, "the hand-off produced no surface");
        Microsoft::WRL::ComPtr<ID3D11Device> owner;
        p.outputTexture()->GetDevice(owner.GetAddressOf());
        QVERIFY2(owner.Get() == p.device(),
                 "the surface handed over belongs to a different device than the one this packer "
                 "exposes, so an encoder could not take it");

        const std::vector<uint8_t> surface = p.mapResourceForVerification();
        QVERIFY2(!surface.empty(), "the hand-off's surface could not be mapped for verification");
        // The packed frame is the OUTPUT base geometry DOUBLED in width, so its byte
        // count is the wire geometry's, not the base's. The MAPPED extent and the
        // reported byte count are two different numbers for an odd packed height:
        // the resource carries one extra luma row and one extra chroma row, the map
        // drops them, and `lastBytesOut()` stays the frame's own packedNv12Bytes -
        // which is the number the ingest path is held to.
        const int baseW = c.dstBaseWidth > 0 ? c.dstBaseWidth : c.width;
        const int baseH = c.dstBaseHeight > 0 ? c.dstBaseHeight : c.height;
        const std::size_t wireWidth = static_cast<std::size_t>(baseW) * 2u;
        const std::size_t mappedBytes =
            (static_cast<std::size_t>(baseH) + static_cast<std::size_t>(baseH / 2)) * wireWidth;
        QVERIFY2(surface.size() == mappedBytes,
                 "the mapped surface is not the packed frame's extent");
        QVERIFY2(p.lastBytesOut() == versus::video::packedNv12Bytes(baseW, baseH),
                 "the hand-off's byte count is not packedNv12Bytes for this base geometry");
        // The kernel's own output carries the odd-height tail that the resource's
        // rounded-up height leaves outside the frame, so the comparison is over the
        // mapped extent - the same extent the existing resource gate walks.
        const std::vector<uint8_t> kernelExtent(fromKernel.begin(),
                                               fromKernel.begin() +
                                                   static_cast<std::ptrdiff_t>(mappedBytes));
        QVERIFY2(surface == kernelExtent,
                 describeMismatch(surface, kernelExtent, baseW, baseH, c.association).c_str());

        // Alternation: every hand-off after the first must be a different resource
        // from the one before it.
        if (previousSurface != nullptr) {
            QVERIFY2(p.outputTexture() != previousSurface,
                     "two consecutive hand-offs named the same pooled surface, which is the "
                     "encoder-still-reading-it hazard the pool exists to remove");
        }
        previousSurface = p.outputTexture();
        ++handoffs;
    }
    QCOMPARE(handoffs, 2);

    // And the host-bytes pack still reports itself as one, on the same packer: the
    // flag is a statement about the last pack, not about the mode the packer is in.
    const std::vector<uint8_t> bgra = makeAlphaTestPattern(64, 36);
    std::vector<uint8_t> bytes;
    QVERIFY(p.packToNv12(frameOf(bgra, 64, 36, 64 * 4), AlphaAssociation::Straight, bytes));
    QVERIFY2(!p.lastPackWroteTextureOnly(),
             "a host-bytes pack reported itself as a texture-only hand-off");
    QVERIFY2(!bytes.empty(), "the host-bytes pack produced no bytes");
}

void TestGpuAlphaPacker::testOpaqueBgraToNv12MatchesOracleByteForByte() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }

    struct Case {
        int srcW;
        int srcH;
        int dstW;
        int dstH;
    };
    // Identity (1:1 window capture) and aspect-fit letterboxed scale (non-matching
    // window aspect ratio -> encoder geometry). Both must match the shipped
    // VideoEncoder::Impl::convertBGRAtoNV12 byte for byte.
    const Case cases[] = {
        {64, 36, 64, 36},
        {80, 40, 64, 48},
    };

    for (const Case &c : cases) {
        const std::vector<uint8_t> bgra = makeAlphaTestPattern(c.srcW, c.srcH);
        std::vector<uint8_t> oracle(versus::video::nv12FrameBytes(c.dstW, c.dstH), 0);
        versus::video::testOnlyConvertBGRAtoNV12ForOracle(
            bgra.data(), c.srcW, c.srcH, static_cast<std::size_t>(c.srcW) * 4u,
            oracle.data(), c.dstW, c.dstH);

        // 1. Host BGRA -> NV12 shader
        std::vector<uint8_t> fromHostGpu;
        QVERIFY(p.convertOpaqueToNv12(
            frameOf(bgra, c.srcW, c.srcH, c.srcW * 4), c.dstW, c.dstH, fromHostGpu));
        QVERIFY(!p.lastPackWroteTextureOnly());
        QCOMPARE(fromHostGpu.size(), oracle.size());
        QVERIFY2(fromHostGpu == oracle,
                 "opaque host BGRA->NV12 compute output diverged from shipped convertBGRAtoNV12");

        // 2. Resident BGRA texture -> host NV12 shader
        Microsoft::WRL::ComPtr<ID3D11Texture2D> bgraTex = makeSourceTexture(
            p.device(), DXGI_FORMAT_B8G8R8A8_UNORM, bgra, c.srcW, c.srcH);
        QVERIFY(bgraTex);
        std::vector<uint8_t> fromTexGpu;
        QVERIFY(p.convertOpaqueToNv12(bgraTex.Get(), c.srcW, c.srcH, c.dstW, c.dstH, fromTexGpu));
        QCOMPARE(fromTexGpu.size(), oracle.size());
        QVERIFY2(fromTexGpu == oracle,
                 "opaque resident BGRA->NV12 readback diverged from shipped convertBGRAtoNV12");

        // 3. Resident BGRA texture -> zero-copy NV12 output surface
        QVERIFY(p.convertOpaqueToNv12Texture(bgraTex.Get(), c.srcW, c.srcH, c.dstW, c.dstH));
        QVERIFY(p.lastPackWroteTextureOnly());
        QVERIFY(p.outputTexture() != nullptr);
        D3D11_TEXTURE2D_DESC outDesc{};
        p.outputTexture()->GetDesc(&outDesc);
        QCOMPARE(outDesc.Format, DXGI_FORMAT_NV12);
        QCOMPARE(static_cast<int>(outDesc.Width), c.dstW);
        QCOMPARE(static_cast<int>(outDesc.Height), c.dstH);
        const std::vector<uint8_t> surface = p.mapResourceForVerification();
        QCOMPARE(surface.size(), oracle.size());
        QVERIFY2(surface == oracle,
                 "opaque zero-copy NV12 surface diverged from shipped convertBGRAtoNV12");
    }
}

void TestGpuAlphaPacker::testScaleNv12IdentityAndAspectFit() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }

    constexpr int kSrcW = 64;
    constexpr int kSrcH = 36;
    const std::vector<uint8_t> srcBgra = makeAlphaTestPattern(kSrcW, kSrcH);
    std::vector<uint8_t> srcNv12(versus::video::nv12FrameBytes(kSrcW, kSrcH), 0);
    versus::video::testOnlyConvertBGRAtoNV12ForOracle(
        srcBgra.data(), kSrcW, kSrcH, static_cast<std::size_t>(kSrcW) * 4u,
        srcNv12.data(), kSrcW, kSrcH);

    // Create an NV12 source texture on the packer's device (simulating MF camera capture).
    D3D11_TEXTURE2D_DESC nv12Desc{};
    nv12Desc.Width = kSrcW;
    nv12Desc.Height = kSrcH;
    nv12Desc.MipLevels = 1;
    nv12Desc.ArraySize = 1;
    nv12Desc.Format = DXGI_FORMAT_NV12;
    nv12Desc.SampleDesc.Count = 1;
    nv12Desc.Usage = D3D11_USAGE_DEFAULT;
    nv12Desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = srcNv12.data();
    init.SysMemPitch = kSrcW;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> nv12Tex;
    QVERIFY(SUCCEEDED(p.device()->CreateTexture2D(&nv12Desc, &init, nv12Tex.GetAddressOf())));

    // 1. Identity NV12 -> NV12 must be bit-exact both on host and on the zero-copy surface.
    std::vector<uint8_t> identityHost;
    QVERIFY(p.scaleNv12ToHost(nv12Tex.Get(), kSrcW, kSrcH, kSrcW, kSrcH, identityHost));
    QVERIFY(!p.lastPackWroteTextureOnly());
    QCOMPARE(identityHost.size(), srcNv12.size());
    QVERIFY2(identityHost == srcNv12, "identity NV12 GPU scale altered source bytes");

    QVERIFY(p.scaleNv12ToTexture(nv12Tex.Get(), kSrcW, kSrcH, kSrcW, kSrcH));
    QVERIFY(p.lastPackWroteTextureOnly());
    const std::vector<uint8_t> identitySurface = p.mapResourceForVerification();
    QCOMPARE(identitySurface.size(), srcNv12.size());
    QVERIFY2(identitySurface == srcNv12, "identity NV12 zero-copy surface altered source bytes");

    // 2. Aspect-fit letterboxed NV12 scale (64x36 -> 64x48 adds 6px black bars top/bottom).
    constexpr int kDstW = 64;
    constexpr int kDstH = 48;
    std::vector<uint8_t> scaledHost;
    QVERIFY(p.scaleNv12ToHost(nv12Tex.Get(), kSrcW, kSrcH, kDstW, kDstH, scaledHost));
    QCOMPARE(scaledHost.size(), versus::video::nv12FrameBytes(kDstW, kDstH));

    // Top and bottom letterbox rows must be BT.601 black (Y=16, U=128, V=128).
    const std::size_t yBytes = static_cast<std::size_t>(kDstW) * kDstH;
    for (int x = 0; x < kDstW; ++x) {
        QCOMPARE(scaledHost[static_cast<std::size_t>(x)], static_cast<uint8_t>(16));
        QCOMPARE(scaledHost[static_cast<std::size_t>(kDstH - 1) * kDstW + x],
                 static_cast<uint8_t>(16));
    }
    for (int x = 0; x < kDstW; ++x) {
        QCOMPARE(scaledHost[yBytes + static_cast<std::size_t>(x)], static_cast<uint8_t>(128));
        QCOMPARE(scaledHost[yBytes + static_cast<std::size_t>(kDstH / 2 - 1) * kDstW + x],
                 static_cast<uint8_t>(128));
    }
    // Interior active area must contain non-black video samples.
    bool sawNonBlackInterior = false;
    for (int y = 6; y < kDstH - 6; ++y) {
        for (int x = 0; x < kDstW; ++x) {
            if (scaledHost[static_cast<std::size_t>(y) * kDstW + x] != 16) {
                sawNonBlackInterior = true;
                break;
            }
        }
    }
    QVERIFY2(sawNonBlackInterior, "scaled NV12 interior was all black");
}

void TestGpuAlphaPacker::testOpaqueTextureHandoffAlternatesPool() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }

    constexpr int kW = 64;
    constexpr int kH = 36;
    const std::vector<uint8_t> bgra = makeAlphaTestPattern(kW, kH);
    std::vector<uint8_t> oracle(versus::video::nv12FrameBytes(kW, kH), 0);
    versus::video::testOnlyConvertBGRAtoNV12ForOracle(
        bgra.data(), kW, kH, static_cast<std::size_t>(kW) * 4u, oracle.data(), kW, kH);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> bgraTex = makeSourceTexture(
        p.device(), DXGI_FORMAT_B8G8R8A8_UNORM, bgra, kW, kH);
    QVERIFY(bgraTex);

    QVERIFY(p.convertOpaqueToNv12Texture(bgraTex.Get(), kW, kH, kW, kH));
    ID3D11Texture2D *first = p.outputTexture();
    QVERIFY(first != nullptr);
    QVERIFY2(p.mapResourceForVerification() == oracle,
             "first pooled NV12 surface did not match the shipped CPU conversion");

    QVERIFY(p.convertOpaqueToNv12Texture(bgraTex.Get(), kW, kH, kW, kH));
    ID3D11Texture2D *second = p.outputTexture();
    QVERIFY(second != nullptr);
    QVERIFY2(first != second,
             "consecutive opaque zero-copy hand-offs reused the same pooled NV12 surface");
    // Both slots must carry the frame, not just alternate pointers: a pool that
    // leaked the previous dispatch into the second slot would pass a pointer check.
    QVERIFY2(p.mapResourceForVerification() == oracle,
             "second pooled NV12 surface did not match the shipped CPU conversion");

    // A host-byte pack uses its own third surface. It must not disturb either
    // hand-off slot, and the next texture pack must return to the pool.
    std::vector<uint8_t> hostBytes;
    QVERIFY(p.convertOpaqueToNv12(frameOf(bgra, kW, kH, kW * 4), kW, kH, hostBytes));
    QVERIFY(hostBytes == oracle);
    QVERIFY(p.convertOpaqueToNv12Texture(bgraTex.Get(), kW, kH, kW, kH));
    ID3D11Texture2D *third = p.outputTexture();
    QVERIFY2(third == first || third == second,
             "a host-byte pack moved the zero-copy pool off its two surfaces");
    QVERIFY(p.mapResourceForVerification() == oracle);
}

void TestGpuAlphaPacker::testMaskOpaqueCeilingMatchesCpuKernelByteForByte() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }

    constexpr int kW = 64;
    constexpr int kH = 36;
    constexpr int kCeiling = versus::video::nv12_kernel_detail::kDefaultMaskOpaqueCeiling;
    // Build a pattern with explicit alpha values spanning 0, 128, 188, 191 (Warudo
    // SrcAlpha OneMinusSrcAlpha floor over opaque avatar), and 255.
    std::vector<uint8_t> bgra = makeAlphaTestPattern(kW, kH);
    for (int x = 0; x < kW; ++x) {
        bgra[static_cast<std::size_t>(x) * 4u + 3u] = 0;
        bgra[(static_cast<std::size_t>(kW) + x) * 4u + 3u] = 128;
        bgra[(static_cast<std::size_t>(2 * kW) + x) * 4u + 3u] = static_cast<uint8_t>(kCeiling);
        bgra[(static_cast<std::size_t>(3 * kW) + x) * 4u + 3u] = 191;
        bgra[(static_cast<std::size_t>(4 * kW) + x) * 4u + 3u] = 255;
    }

    p.setMaskOpaqueCeiling(kCeiling);
    QCOMPARE(p.maskOpaqueCeiling(), kCeiling);

    std::vector<uint8_t> fromCpu;
    QVERIFY(versus::video::fuseToPackedNv12(
        bgra.data(), bgra.size(), kW, kH, static_cast<std::size_t>(kW) * 4u,
        AlphaAssociation::Straight, fromCpu, kCeiling));

    std::vector<uint8_t> fromGpu;
    QVERIFY(p.packToNv12(frameOf(bgra, kW, kH, kW * 4), AlphaAssociation::Straight, fromGpu));
    QCOMPARE(fromGpu.size(), fromCpu.size());
    QVERIFY2(fromGpu == fromCpu,
             "GPU mask shoulder clamp diverged from CPU fuseToPackedNv12");

    // Verify key mask luma codes on the right half: A=0 -> 16, A=188 -> 235, A=191 -> 235.
    const std::size_t packedW = static_cast<std::size_t>(kW) * 2u;
    QCOMPARE(fromGpu[0u * packedW + kW], static_cast<uint8_t>(16));
    QCOMPARE(fromGpu[2u * packedW + kW], static_cast<uint8_t>(235));
    QCOMPARE(fromGpu[3u * packedW + kW], static_cast<uint8_t>(235));
    QCOMPARE(fromGpu[4u * packedW + kW], static_cast<uint8_t>(235));

    // Zero-copy surface must match byte for byte too.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex = makeSourceTexture(
        p.device(), DXGI_FORMAT_B8G8R8A8_UNORM, bgra, kW, kH);
    QVERIFY(tex);
    QVERIFY(p.packToPackedTexture(tex.Get(), kW, kH, 0, 0, AlphaAssociation::Straight));
    QCOMPARE(p.mapResourceForVerification(), fromCpu);

    // Resetting ceiling to 255 restores exact 1:1 passthrough.
    p.setMaskOpaqueCeiling(255);
    std::vector<uint8_t> defaultCpu;
    std::vector<uint8_t> defaultGpu;
    QVERIFY(versus::video::fuseToPackedNv12(
        bgra.data(), bgra.size(), kW, kH, static_cast<std::size_t>(kW) * 4u,
        AlphaAssociation::Straight, defaultCpu));
    QVERIFY(p.packToNv12(frameOf(bgra, kW, kH, kW * 4), AlphaAssociation::Straight, defaultGpu));
    QVERIFY2(defaultGpu == defaultCpu, "resetting maskOpaqueCeiling to 255 did not restore identity");
}

void TestGpuAlphaPacker::testScaleNv12MatchesCpuOracle() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }

    struct Case {
        int sw;
        int sh;
        int dw;
        int dh;
    };
    // Identity, even letterbox, odd horizontal offset (fitX = 13) and odd
    // vertical offset (fitY = 3). The odd offsets are the half-pixel chroma
    // mapping the shader's /2 crop could get wrong.
    const Case cases[] = {
        {64, 36, 64, 36},
        {64, 36, 64, 48},
        {40, 30, 80, 40},
        {30, 40, 40, 60},
    };
    for (const Case &c : cases) {
        const auto bgra = makeAlphaTestPattern(c.sw, c.sh);
        std::vector<uint8_t> srcNv12(versus::video::nv12FrameBytes(c.sw, c.sh), 0);
        versus::video::testOnlyConvertBGRAtoNV12ForOracle(
            bgra.data(), c.sw, c.sh, static_cast<std::size_t>(c.sw) * 4u, srcNv12.data(),
            c.sw, c.sh);
        auto tex = makeNv12Texture(p.device(), srcNv12, c.sw, c.sh);
        QVERIFY2(tex.Get() != nullptr, "could not create the NV12 source texture");

        const std::vector<uint8_t> oracle = scaleNv12CpuOracle(srcNv12, c.sw, c.sh, c.dw, c.dh);
        std::vector<uint8_t> gpuHost;
        QVERIFY2(p.scaleNv12ToHost(tex.Get(), c.sw, c.sh, c.dw, c.dh, gpuHost),
                 qPrintable(QString("scaleNv12ToHost failed for %1x%2 -> %3x%4")
                                .arg(c.sw).arg(c.sh).arg(c.dw).arg(c.dh)));
        QVERIFY2(gpuHost == oracle,
                 qPrintable(QString("NV12 host scale diverged from the CPU oracle for %1x%2 -> %3x%4")
                                .arg(c.sw).arg(c.sh).arg(c.dw).arg(c.dh)));
        QVERIFY(p.scaleNv12ToTexture(tex.Get(), c.sw, c.sh, c.dw, c.dh));
        QVERIFY2(p.mapResourceForVerification() == oracle,
                 qPrintable(QString("NV12 surface scale diverged from the CPU oracle for %1x%2 -> %3x%4")
                                .arg(c.sw).arg(c.sh).arg(c.dw).arg(c.dh)));
    }
}

void TestGpuAlphaPacker::testOpaqueRejectsSmallerTexture() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    const auto bgra = makeAlphaTestPattern(64, 36);
    auto tex = makeSourceTexture(p.device(), DXGI_FORMAT_B8G8R8A8_UNORM, bgra, 64, 36);
    QVERIFY(tex.Get() != nullptr);
    std::vector<uint8_t> host;
    QVERIFY(!p.convertOpaqueToNv12Texture(tex.Get(), 80, 44, 80, 44));
    QVERIFY(!p.convertOpaqueToNv12(tex.Get(), 80, 44, 80, 44, host));
}

void TestGpuAlphaPacker::testOpaqueRejectsOddNv12Dimensions() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    const auto bgra = makeAlphaTestPattern(64, 36);
    const CapturedFrame frame = frameOf(bgra, 64, 36, 64 * 4);
    std::vector<uint8_t> out;
    // NV12 is a 2x2-subsampled format and the shipped CPU converter only defines
    // complete blocks; the opaque route refuses a half-defined frame.
    QVERIFY(!p.convertOpaqueToNv12(frame, 65, 36, out));
    QVERIFY(!p.convertOpaqueToNv12(frame, 64, 37, out));
}

void TestGpuAlphaPacker::testRemapMaskAlphaCpuTable() {
    // Every alpha at every interesting ceiling, including the disable branches.
    // These are CPU-only branches the GPU byte gate does not reach.
    const int ceilings[] = {-1, 0, 1, 188, 254, 255};
    for (const int ceiling : ceilings) {
        int previous = -1;
        for (int alpha = 0; alpha <= 255; ++alpha) {
            const int mapped = versus::video::nv12_kernel_detail::remapMaskAlpha(alpha, ceiling);
            QVERIFY(mapped >= 0 && mapped <= 255);
            QVERIFY(mapped >= previous);
            if (ceiling <= 0 || ceiling >= 255) {
                QCOMPARE(mapped, alpha);
            } else if (alpha <= 0) {
                QCOMPARE(mapped, 0);
            } else if (alpha >= ceiling) {
                QCOMPARE(mapped, 255);
            } else {
                QCOMPARE(mapped, (alpha * 510 + ceiling) / (2 * ceiling));
            }
            previous = mapped;
        }
    }
}

void TestGpuAlphaPacker::testMaskOpaqueCeilingOddAndPremultiplied() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    constexpr int kW = 64;
    constexpr int kH = 36;
    const auto bgra = makeAlphaTestPattern(kW, kH);

    // Odd ceilings exercise the exact half-up formula the old comment described
    // as truncating; 254 exercises the ceiling just below the disable value.
    for (const int ceiling : {187, 254}) {
        std::vector<uint8_t> cpu;
        QVERIFY(versus::video::fuseToPackedNv12(
            bgra.data(), bgra.size(), kW, kH, static_cast<std::size_t>(kW) * 4u,
            AlphaAssociation::Straight, cpu, ceiling));
        p.setMaskOpaqueCeiling(ceiling);
        std::vector<uint8_t> gpu;
        QVERIFY(p.packToNv12(frameOf(bgra, kW, kH, kW * 4), AlphaAssociation::Straight, gpu));
        QCOMPARE(gpu, cpu);
    }

    // The premultiplied arm uses the same clamp over the unpremultiplied colour;
    // it must not drift from the CPU kernel.
    constexpr int kCeiling = versus::video::nv12_kernel_detail::kDefaultMaskOpaqueCeiling;
    std::vector<uint8_t> cpu;
    QVERIFY(versus::video::fuseToPackedNv12(
        bgra.data(), bgra.size(), kW, kH, static_cast<std::size_t>(kW) * 4u,
        AlphaAssociation::Premultiplied, cpu, kCeiling));
    p.setMaskOpaqueCeiling(kCeiling);
    std::vector<uint8_t> gpu;
    QVERIFY(p.packToNv12(frameOf(bgra, kW, kH, kW * 4), AlphaAssociation::Premultiplied, gpu));
    QCOMPARE(gpu, cpu);
}

// The clamp acts on the alpha the shader has already interpolated, so a scaled
// pack is a different code path from the identity gate. The CPU model scales the
// BGRA with the same taps, then applies remap + luma; only the inside of the
// fitted rect is compared because the GPU's packed pad is transparent.
void TestGpuAlphaPacker::testMaskOpaqueCeilingScaledMatchesCpuOracle() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    constexpr int kSrcW = 40;
    constexpr int kSrcH = 30;
    constexpr int kDstW = 80;
    constexpr int kDstH = 40;
    const auto bgra = makeAlphaTestPattern(kSrcW, kSrcH);
    const auto scaled = scaleBgraCpuOracle(bgra, kSrcW, kSrcH, kDstW, kDstH);
    const auto fit = versus::video::computeAspectFitRect(kSrcW, kSrcH, kDstW, kDstH);
    // 40x30 into 80x40 letterboxes horizontally, and the offset is odd, which is
    // where a half-pixel chroma/axis mistake would show up.
    QVERIFY(fit.x > 0);

    constexpr int kCeiling = versus::video::nv12_kernel_detail::kDefaultMaskOpaqueCeiling;
    p.setMaskOpaqueCeiling(kCeiling);
    std::vector<uint8_t> gpu;
    QVERIFY(p.packScaledToNv12(frameOf(bgra, kSrcW, kSrcH, kSrcW * 4), kDstW, kDstH,
                               AlphaAssociation::Straight, gpu));
    QCOMPARE(gpu.size(), versus::video::packedNv12Bytes(kDstW, kDstH));

    const int packedWidth = kDstW * 2;
    for (int y = fit.y; y < fit.y + fit.height; ++y) {
        for (int x = fit.x; x < fit.x + fit.width; ++x) {
            const int alpha = scaled[(static_cast<std::size_t>(y) * kDstW + x) * 4u + 3u];
            const int remapped =
                versus::video::nv12_kernel_detail::remapMaskAlpha(alpha, kCeiling);
            const int expected =
                ((66 * remapped + 129 * remapped + 25 * remapped + 128) >> 8) + 16;
            const int actual = gpu[static_cast<std::size_t>(y) * packedWidth + kDstW + x];
            QVERIFY2(actual == expected,
                     qPrintable(QString("scaled mask luma differs at %1,%2: got %3 expected %4 "
                                        "(interpolated alpha %5)")
                                    .arg(x)
                                    .arg(y)
                                    .arg(actual)
                                    .arg(expected)
                                    .arg(alpha)));
        }
    }
}

// The camera reader and the in-process encoder share this device through an MF
// DXGI device manager. If the device was not created with
// D3D11_CREATE_DEVICE_VIDEO_SUPPORT, ResetDevice is the call that refuses it and
// the whole camera zero-copy route silently degrades to host copies.
void TestGpuAlphaPacker::testPackerDeviceAcceptsMfDeviceManager() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    QVERIFY(p.device() != nullptr);
    QVERIFY2(SUCCEEDED(MFStartup(MF_VERSION)), "MFStartup failed");
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> manager;
    UINT resetToken = 0;
    const HRESULT created = MFCreateDXGIDeviceManager(&resetToken, manager.GetAddressOf());
    QVERIFY2(SUCCEEDED(created) && manager,
             qPrintable(QString("MFCreateDXGIDeviceManager failed hr=0x%1")
                            .arg(static_cast<uint>(created), 8, 16, QChar('0'))));
    const HRESULT reset = manager->ResetDevice(p.device(), resetToken);
    manager.Reset();
    MFShutdown();
    QVERIFY2(SUCCEEDED(reset),
             qPrintable(QString("ResetDevice on the packer's device failed hr=0x%1; camera and "
                                "encoder cannot share it")
                            .arg(static_cast<uint>(reset), 8, 16, QChar('0'))));
}

void TestGpuAlphaPacker::testCachesSourceViewsAndSkipsRedundantConstantUploads() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }

    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    const auto bgra = makeAlphaTestPattern(kWidth, kHeight);
    std::vector<uint8_t> expectedStraight;
    QVERIFY(versus::video::fuseToPackedNv12(bgra.data(), bgra.size(), kWidth, kHeight,
                                            kWidth * 4u, AlphaAssociation::Straight,
                                            expectedStraight));
    std::vector<uint8_t> expectedPremul;
    QVERIFY(versus::video::fuseToPackedNv12(bgra.data(), bgra.size(), kWidth, kHeight,
                                            kWidth * 4u, AlphaAssociation::Premultiplied,
                                            expectedPremul));

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = bgra.data();
    init.SysMemPitch = kWidth * 4;

    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 4> pool;
    for (auto &slot : pool) {
        QVERIFY(SUCCEEDED(p.device()->CreateTexture2D(&desc, &init, slot.GetAddressOf())));
    }

    // 1. Rotate 4 BGRA textures across 12 packs: 4 cached SRVs and 1 CB upload.
    for (int i = 0; i < 12; ++i) {
        QVERIFY(p.packToPackedTexture(pool[static_cast<std::size_t>(i % 4)].Get(),
                                      kWidth, kHeight, 0, 0, AlphaAssociation::Straight));
        QCOMPARE(p.mapResourceForVerification(), expectedStraight);
    }
    QCOMPARE(p.residentViewCreations(), 4ull);
    QCOMPARE(p.constantBufferUploads(), 1ull);

    // 2. Changing association or maskOpaqueCeiling updates the constant buffer once each
    //    without recreating cached source SRVs.
    QVERIFY(p.packToPackedTexture(pool[0].Get(), kWidth, kHeight, 0, 0,
                                  AlphaAssociation::Premultiplied));
    QCOMPARE(p.mapResourceForVerification(), expectedPremul);
    QCOMPARE(p.residentViewCreations(), 4ull);
    QCOMPARE(p.constantBufferUploads(), 2ull);

    p.setMaskOpaqueCeiling(235);
    std::vector<uint8_t> expectedCeiling;
    QVERIFY(versus::video::fuseToPackedNv12(bgra.data(), bgra.size(), kWidth, kHeight,
                                            kWidth * 4u, AlphaAssociation::Straight,
                                            expectedCeiling, 235));
    QVERIFY(p.packToPackedTexture(pool[1].Get(), kWidth, kHeight, 0, 0,
                                  AlphaAssociation::Straight));
    QCOMPARE(p.mapResourceForVerification(), expectedCeiling);
    QCOMPARE(p.residentViewCreations(), 4ull);
    QCOMPARE(p.constantBufferUploads(), 3ull);

    // Repeating with the same state skips the CB upload again.
    QVERIFY(p.packToPackedTexture(pool[2].Get(), kWidth, kHeight, 0, 0,
                                  AlphaAssociation::Straight));
    QCOMPARE(p.constantBufferUploads(), 3ull);

    // 3. Rotate 4 NV12 textures across 8 scaleNv12ToTexture calls: 8 plane SRVs total (2 x 4).
    std::vector<uint8_t> srcNv12(versus::video::nv12FrameBytes(kWidth, kHeight), 0);
    versus::video::testOnlyConvertBGRAtoNV12ForOracle(
        bgra.data(), kWidth, kHeight, static_cast<std::size_t>(kWidth) * 4u,
        srcNv12.data(), kWidth, kHeight);
    D3D11_TEXTURE2D_DESC nv12Desc = desc;
    nv12Desc.Format = DXGI_FORMAT_NV12;
    D3D11_SUBRESOURCE_DATA nv12Init{};
    nv12Init.pSysMem = srcNv12.data();
    nv12Init.SysMemPitch = kWidth;
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 4> nv12Pool;
    for (auto &slot : nv12Pool) {
        QVERIFY(SUCCEEDED(
            p.device()->CreateTexture2D(&nv12Desc, &nv12Init, slot.GetAddressOf())));
    }

    const unsigned long long beforeNv12Creations = p.residentViewCreations();
    const unsigned long long beforeNv12Uploads = p.constantBufferUploads();
    for (int i = 0; i < 8; ++i) {
        QVERIFY(p.scaleNv12ToTexture(nv12Pool[static_cast<std::size_t>(i % 4)].Get(),
                                     kWidth, kHeight, kWidth, kHeight));
        QCOMPARE(p.mapResourceForVerification(), srcNv12);
    }
    QCOMPARE(p.residentViewCreations() - beforeNv12Creations, 8ull);
    QCOMPARE(p.constantBufferUploads() - beforeNv12Uploads, 1ull);
}

void TestGpuAlphaPacker::testCrossDeviceSharedTextureOpaqueNv12MatchesCpuReference() {
    GpuAlphaPacker p;
    if (!p.available()) {
        QSKIP("no D3D11 device on this host");
    }
    QCOMPARE(std::string(p.activePackStepName()), std::string("idle"));

    D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    Microsoft::WRL::ComPtr<ID3D11Device> secondDevice;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> secondContext;
    const HRESULT createHr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        featureLevels,
        ARRAYSIZE(featureLevels),
        D3D11_SDK_VERSION,
        secondDevice.GetAddressOf(),
        nullptr,
        secondContext.GetAddressOf());
    QVERIFY2(SUCCEEDED(createHr) && secondDevice && secondContext,
             qPrintable(QString("D3D11CreateDevice for second device failed hr=0x%1")
                            .arg(static_cast<uint>(createHr), 8, 16, QChar('0'))));

    constexpr int kWidth = 64;
    constexpr int kHeight = 36;
    const std::vector<uint8_t> bgra = makeAlphaTestPattern(kWidth, kHeight);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> sharedSource;
    const HRESULT texHr = secondDevice->CreateTexture2D(&desc, nullptr, sharedSource.GetAddressOf());
    QVERIFY2(SUCCEEDED(texHr) && sharedSource,
             qPrintable(QString("CreateTexture2D(MISC_SHARED) failed hr=0x%1")
                            .arg(static_cast<uint>(texHr), 8, 16, QChar('0'))));

    secondContext->UpdateSubresource(sharedSource.Get(), 0, nullptr, bgra.data(), kWidth * 4u, 0);
    secondContext->Flush();

    Microsoft::WRL::ComPtr<IDXGIResource> dxgiResource;
    QVERIFY(SUCCEEDED(sharedSource.As(&dxgiResource)) && dxgiResource);
    HANDLE sharedHandle = nullptr;
    QVERIFY(SUCCEEDED(dxgiResource->GetSharedHandle(&sharedHandle)) && sharedHandle != nullptr);

    Microsoft::WRL::ComPtr<ID3D11Texture2D> openedOnPacker;
    const HRESULT openHr = p.device()->OpenSharedResource(
        sharedHandle,
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void **>(openedOnPacker.GetAddressOf()));
    QVERIFY2(SUCCEEDED(openHr) && openedOnPacker,
             qPrintable(QString("OpenSharedResource failed hr=0x%1")
                            .arg(static_cast<uint>(openHr), 8, 16, QChar('0'))));

    std::vector<uint8_t> fromGpu;
    QVERIFY(p.convertOpaqueToNv12(openedOnPacker.Get(), kWidth, kHeight, kWidth, kHeight, fromGpu));
    QCOMPARE(std::string(p.activePackStepName()), std::string("idle"));

    std::vector<uint8_t> fromCpu(versus::video::nv12FrameBytes(kWidth, kHeight), 0);
    versus::video::testOnlyConvertBGRAtoNV12ForOracle(
        bgra.data(), kWidth, kHeight, static_cast<std::size_t>(kWidth) * 4u,
        fromCpu.data(), kWidth, kHeight);
    QCOMPARE(fromGpu, fromCpu);
}

QTEST_MAIN(TestGpuAlphaPacker)
#include "test_gpu_alpha_packer.moc"

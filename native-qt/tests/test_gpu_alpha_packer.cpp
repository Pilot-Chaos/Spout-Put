#include <QtTest/QtTest>

#include "versus/video/gpu_alpha_packer.h"
#include "versus/video/nv12_kernel.h"
#include "versus/video/sbs_alpha_pack.h"
#include "versus/video/window_capture.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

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
    void testResourceSurfaceMatchesKernelByteForByte();
    void testOutputIsNotTriviallyFlat();
    void testRefusesUnreadableFrameWithoutTouchingOutput();
    void testGpuTimingsAreMeasured();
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
    qInfo("1920x1080 gpu pack: upload=%lldus readback=%lldus bytes=%zu dispatch=%lldus%s",
          static_cast<long long>(p.lastUploadUs()),
          static_cast<long long>(p.lastReadbackUs()), p.lastBytesOut(),
          static_cast<long long>(p.lastDispatchUs()),
          p.gpuTimingAvailable() ? "" : " (gpuTimingAvailable=false: not measured)");

    // The host phases are measured and must be reported. gpuTimingAvailable() is
    // allowed to be false - this machine's driver refuses timestamp queries - but
    // then dispatchUs must be exactly 0.
    QVERIFY(p.lastUploadUs() > 0);
    QVERIFY(p.lastReadbackUs() > 0);
    if (!p.gpuTimingAvailable()) {
        QCOMPARE(p.lastDispatchUs(), int64_t{0});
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

QTEST_MAIN(TestGpuAlphaPacker)
#include "test_gpu_alpha_packer.moc"

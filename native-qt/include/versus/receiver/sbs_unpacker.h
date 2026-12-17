#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include "versus/receiver/unpack_reference.h"

// SBS alpha unpack, GPU half.
//
// One compute dispatch reads the decoded packed frame - a DXGI_FORMAT_NV12 or DXGI_FORMAT_P010
// array slice in place when the texture can be viewed - and writes B8G8R8A8_UNORM at the displayed
// size. There is no intermediate and no upload in the shipping path; the caller stages a plain
// copy only when its decoder texture has no D3D11_BIND_SHADER_RESOURCE. The readback exists for
// the parity tests.
//
// A decoder hands back an array texture whose live picture sits on some slice (the H.264 decoder on
// this host returns slice 19), so unpack() takes the slice index and builds TEXTURE2DARRAY plane
// views pinned to exactly that slice. The views, and the output UAV, are cached per texture and slice
// and only rebuilt when a different texture arrives; the constant buffer is only mapped when its
// 80-byte payload actually changes.
//
// The unpacker owns no device. The worker owns exactly one ID3D11Device (the decoder, this pass and
// SpoutDX all share it), so init() binds that device and everything - the compute shader, the
// constant buffer, every SRV/UAV and the readback staging texture - is created on it. A private
// device here would make the output texture impossible to hand to SpoutDX.
//
// Conventions come from versus::video::GpuAlphaPacker, the tested packer this mirrors: an embedded
// cs_5_0 source compiled with D3DCompile, 16x8 groups, and a staging texture for host bytes.
namespace versus::receiver {

struct UnpackGeometry {
    int packedWidth = 0;
    // Rows of the packed FRAME, not of the decoded texture: the wire format is 2W x H, so this
    // always equals displayHeight (sbsGeometryError enforces it). A decoder that pads the surface
    // (1080 lines in a 1088-row texture) changes the texture desc, never this field.
    int packedHeight = 0;
    int displayWidth = 0;
    int displayHeight = 0;  // equals packedHeight for this wire format; rows to write
    // Last so a packed-sbs-v1 brace initialiser keeps working: SBS is the default layout.
    UnpackLayout layout = UnpackLayout::SideBySide;
};

// True when a decoded texture can hold this frame: the geometry matches the layout (SBS 2W x H,
// opaque W x H), the format matches the bit depth, the texture is at least the packed width and the
// packed height, and `slice` addresses one of its array slices (a plain 2D texture is ArraySize 1,
// so slice 0 is its only valid slice).
// Called once at decode init, because a decoder that pads the height (368 or 384 rows for a 360-line
// source, measured) is normal and must not be treated as a wrong slice.
bool unpackGeometryFits(const D3D11_TEXTURE2D_DESC &desc, const UnpackGeometry &geometry,
                        UnpackBitDepth bitDepth, UINT slice = 0);

// What the last calls actually did, for the tests and for the worker's diagnostics.
struct UnpackStats {
    std::uint64_t dispatches = 0;
    std::uint64_t viewsCreated = 0;    // luma + chroma SRVs and output UAVs actually built
    std::uint64_t viewCacheHits = 0;   // cached input/output view entries reused (up to 2 per call)
    std::uint64_t constantUploads = 0; // Map(WRITE_DISCARD) calls that were needed
    // Which shader path each dispatch took, so a test can prove the fast path ran rather than infer
    // it from pixels that both paths would produce.
    std::uint64_t stripDispatches = 0;        // coalesced 1x4 strip fast path (8-bit SBS, gain 1 / lift 0)
    std::uint64_t perPixelDispatches = 0;     // fallback: one pixel per thread (0.4 split, odd width, P010, opaque, gain/lift)
    std::uint64_t simpleAlphaDispatches = 0;  // gain 1 / lift 0, coverage maths skipped
};

class SbsUnpacker {
  public:
    SbsUnpacker();
    ~SbsUnpacker();

    SbsUnpacker(const SbsUnpacker &) = delete;
    SbsUnpacker &operator=(const SbsUnpacker &) = delete;

    // Binds the worker-owned device. False for a null device, for a device that cannot create the
    // shader or constant buffer, and for a second, different device. Every method then returns false
    // and the caller keeps the CPU reference rather than shipping a half-written frame.
    bool init(ID3D11Device *workerDevice);
    bool available() const;
    // The device init() bound, or null before init.
    ID3D11Device *device() const;
    // Named reason for the most recent false return; never empty after one. "foreign device" is what
    // a texture from another device reports, because D3D11 cannot view across devices.
    const std::string &lastError() const;

    // One dispatch: `packed` (NV12 for Eight, P010 for Ten) at `packedSlice` in, `outputBgra`
    // (B8G8R8A8_UNORM, displayWidth x displayHeight) out. Both must live on this device. A slice
    // outside the texture is refused by name rather than read as slice 0.
    bool unpack(ID3D11Texture2D *packed, UINT packedSlice, const UnpackGeometry &geometry,
                UnpackBitDepth bitDepth, const UnpackParams &params, ID3D11Texture2D *outputBgra);

    // Slice 0, for a plain 2D texture (the test seam and any caller that already has one).
    bool unpack(ID3D11Texture2D *packed, const UnpackGeometry &geometry, UnpackBitDepth bitDepth,
                const UnpackParams &params, ID3D11Texture2D *outputBgra);

    // Counters since construction; resetStats() zeroes them.
    UnpackStats stats() const;
    void resetStats();
    // Releases cached input/output D3D11 views (call on decoder or geometry changes).
    void clearViewCache();

    // Test seam: upload one packed frame's bytes, dispatch, read the BGRA result back. `bytes` is a
    // tight NV12/P010 frame (luma rows then interleaved chroma rows).
    bool unpackToBgra(const std::vector<std::uint8_t> &bytes, const UnpackGeometry &geometry,
                      UnpackBitDepth bitDepth, const UnpackParams &params,
                      std::vector<std::uint8_t> &bgraOut);

  private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

}  // namespace versus::receiver

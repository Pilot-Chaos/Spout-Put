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
// One compute dispatch reads the decoded packed frame where it already lives (a DXGI_FORMAT_NV12 or
// DXGI_FORMAT_P010 texture, usually a slice of the decoder's array texture) and writes straight
// B8G8R8A8_UNORM at the displayed size. There is no intermediate, no upload and no readback in the
// shipping path; the readback exists for the parity tests.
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
    int packedHeight = 0;   // rows the texture has, padding included
    int displayWidth = 0;
    int displayHeight = 0;  // rows to write; never more than packedHeight
    // Last so a packed-sbs-v1 brace initialiser keeps working: SBS is the default layout.
    UnpackLayout layout = UnpackLayout::SideBySide;
};

// True when a decoded texture can hold this frame: the geometry matches the layout (SBS 2W x H,
// opaque W x H), the format matches the bit depth, the texture is at least the packed width and the
// packed height, and it is an array slice or a plain 2D texture.
// Called once at decode init, because a decoder that pads the height (368 or 384 rows for a 360-line
// source, measured) is normal and must not be treated as a wrong slice.
bool unpackGeometryFits(const D3D11_TEXTURE2D_DESC &desc, const UnpackGeometry &geometry,
                        UnpackBitDepth bitDepth);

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

    // One dispatch: `packed` (NV12 for Eight, P010 for Ten) in, `outputBgra` (B8G8R8A8_UNORM,
    // displayWidth x displayHeight) out. Both must live on this device.
    bool unpack(ID3D11Texture2D *packed, const UnpackGeometry &geometry, UnpackBitDepth bitDepth,
                const UnpackParams &params, ID3D11Texture2D *outputBgra);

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

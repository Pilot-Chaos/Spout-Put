#pragma once

// The fused side-by-side alpha pack and BGRA-to-NV12 conversion, on the GPU.
//
// This exists because the CPU fused kernel does not fit the frame budget. At
// 1920x1080 with packing on, the fused CPU pass measures ~12.7-13.4 ms against a
// 16.7 ms slot while running at ~1.6 GB/s - at the per-core memory ceiling - and
// the two-pass path it replaced was worse still at ~33 ms. The work has to leave
// the CPU rather than get cheaper on it.
//
// One compute dispatch reads the base BGRA frame and writes the packed NV12
// frame, never materialising the 2W x H intermediate the two-pass path wrote and
// read back (16.6 MB per 1080p frame). What is left on the encode thread is an
// upload, a dispatch and a readback.
//
// The shader is held byte for byte to versus::video::fuseToPackedNv12
// (nv12_kernel.h), which was itself proven against VideoEncoder's shipped
// convertBGRAtoNV12 through a real oracle hook. A tolerance here would be a
// defect: the encoded bitrate depends on these exact bytes. The optional mask
// shoulder clamp is the one value that is packer state here and an argument on
// the CPU side, so a caller comparing the two paths must pass the same ceiling
// to fuseToPackedNv12 that setMaskOpaqueCeiling() set here.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include "versus/video/nv12_kernel.h"
#include "versus/video/sbs_alpha_pack.h"
#include "versus/video/window_capture.h"

namespace versus::video {

// The 16 x 8 thread-group shape the design fixes, so the dispatch geometry is
// one number to reason about rather than a literal in the dispatch.
inline constexpr unsigned int kGpuPackerGroupX = 16;
inline constexpr unsigned int kGpuPackerGroupY = 8;

// GPU fused alpha packer. Owns its own ID3D11Device, the compiled shader and
// every resource it needs; creates nothing per frame.
//
// Thread affinity: one instance is used from one thread at a time, the encode
// thread. The immediate context it holds is not free-threaded.
//
// Cheap to construct even where D3D11 is absent: device creation happens up
// front, and every method returns false rather than throwing when `available()`
// is false, so a caller can hold one unconditionally and fall back to the CPU
// kernel.
class GpuAlphaPacker {
  public:
    GpuAlphaPacker();
    ~GpuAlphaPacker();

    GpuAlphaPacker(const GpuAlphaPacker &) = delete;
    GpuAlphaPacker &operator=(const GpuAlphaPacker &) = delete;

    // False when no device, shader or reusable resource could be created. The
    // caller's signal to use the fused CPU kernel instead.
    bool available() const { return ready_; }

    // The source texture formats this packer can read: the 32-bit orders. The
    // resident view is a TYPED view of the resource, so .rgb is the logical
    // colour whichever of these orders the pixels are stored in - the channel
    // positions are the format's job, and the shader's one reorder produces the
    // B,G,R the kernel's coefficients want from either. The order only has to be
    // known where the packer crosses to host bytes for a consumer that expects
    // BGRA (readbackBgra, uploadTexture), and both convert.
    //
    // Four bytes per pixel is the real constraint: every addressing constant here
    // (textureRowPitch, srcStride, the readback's row copy) assumes it. A caller
    // that copies a foreign texture 1:1 (the Spout texture route, which inherits
    // the sender's format) asks this before it copies, because the format cannot
    // be converted after the fact.
    static bool acceptsSourceTextureFormat(DXGI_FORMAT format) {
        return format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8X8_UNORM ||
            format == DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    // Packs `frame` (base-geometry BGRA, honouring frame.stride) into the packed
    // 2W x H NV12 frame in `nv12Out`.
    //
    // On any failure returns false and leaves `nv12Out` exactly as it was: the
    // caller falls back to the CPU pass, and a half-written or resized buffer
    // would be shipped as a truncated frame.
    bool packToNv12(const CapturedFrame &frame,
                    AlphaAssociation association,
                    std::vector<uint8_t> &nv12Out);

    // The same pack for a caller that already holds a texture on this device - a
    // WGC frame arrives that way. `width`/`height` are the base geometry; the
    // texture is expected to be one of acceptsSourceTextureFormat's orders at
    // exactly that size.
    bool packToNv12(ID3D11Texture2D *source,
                    int width,
                    int height,
                    AlphaAssociation association,
                    std::vector<uint8_t> &nv12Out);

    // The same pack with the letterbox scale fused into the one dispatch.
    // `frame` is the CAPTURE geometry and dstBaseWidth/dstBaseHeight are the
    // OUTPUT base geometry, so the result is the packed 2*dstBaseWidth x
    // dstBaseHeight NV12 frame - which is what makes a frame whose capture
    // geometry differs from the encoder's configured geometry encodable at all,
    // instead of being refused by the NV12 passthrough guard.
    //
    // The scale is blitBgraAspectFit's, term for term: the same
    // computeAspectFitRect, the same lround(frac * 256) axis weights and the same
    // (top * invWy + bottom * wy + 32768) >> 16 bilinear, all in integer. Byte
    // equality with the CPU path is the contract; a tolerance is a defect.
    //
    // The ONE deliberate difference is the letterbox pad: this path pads with
    // B = G = R = A = 0 where the CPU path pads opaque. The mask half of the
    // packed frame derives from the pad pixel, so an opaque pad is an opaque bar
    // around the picture rather than an absent one.
    bool packScaledToNv12(const CapturedFrame &frame,
                          int dstBaseWidth,
                          int dstBaseHeight,
                          AlphaAssociation association,
                          std::vector<uint8_t> &nv12Out);

    // The fused scaled pack with the source SAMPLED WHERE IT LIVES: `source` is a
    // BGRA texture on this device - a Spout sender's frame, copied GPU to GPU
    // into a texture the receiver owns - and no host bytes are involved at either
    // end. It is the same dispatch, the same axis maps and the same arithmetic as
    // the frame overload above; only where `sourceTexel` gets its four bytes
    // changes, and the identity case is still an axis map rather than a second
    // code path.
    //
    // This is deliberately NOT the staging overload above it (packToNv12 with a
    // texture argument): that one copies the texture into a staging resource,
    // maps it, and uploads the result into the source buffer, which is the host
    // round trip the texture route exists to delete.
    bool packScaledToNv12(ID3D11Texture2D *source,
                          int sourceWidth,
                          int sourceHeight,
                          int dstBaseWidth,
                          int dstBaseHeight,
                          AlphaAssociation association,
                          std::vector<uint8_t> &nv12Out);

    // Packs into the output TEXTURE and stops there: no staging copy, no Map and
    // no host bytes at all. This is the hand-off the "zero-repack" texture accessor
    // below exists for - an in-process Media Foundation encoder can be handed the
    // surface as a DXGI surface buffer, which deletes the readback (measured
    // 1.7-2.0 ms of blocking Map per 1080p frame) and every host copy downstream
    // of it. The packed bytes, layout, straight-alpha contract and geometry rules
    // are the same as every other overload; only the transport changes.
    //
    // dstBaseWidth/dstBaseHeight are the OUTPUT base geometry, and zero means
    // identity, exactly as packScaledToNv12's do.
    //
    // Returns false and touches nothing on any failure, so a caller can fall back
    // to the host-bytes overloads. On success `outputTexture()` is the surface
    // this pack wrote and `lastBytesOut()` its byte count.
    bool packToPackedTexture(const CapturedFrame &frame,
                             int dstBaseWidth,
                             int dstBaseHeight,
                             AlphaAssociation association);
    bool packToPackedTexture(ID3D11Texture2D *source,
                             int sourceWidth,
                             int sourceHeight,
                             int dstBaseWidth,
                             int dstBaseHeight,
                             AlphaAssociation association);

    // ---- Unpacked (1W x H) opaque BGRA/RGBA -> NV12 & NV12 -> NV12 ----
    //
    // Window capture delivers BGRA textures and hardware Media Foundation
    // camera capture delivers NV12 textures, both on this device. These entry
    // points convert/scale them directly into the 1W x H pooled NV12 surface
    // (or into host NV12 bytes for FFmpeg/software/LQ fallbacks) with the same
    // aspect-fit integer bilinear arithmetic as convertBGRAtoNV12 and zero
    // per-frame host allocations on the texture path.
    bool convertOpaqueToNv12Texture(ID3D11Texture2D *source,
                                    int sourceWidth,
                                    int sourceHeight,
                                    int dstWidth,
                                    int dstHeight);
    bool convertOpaqueToNv12(ID3D11Texture2D *source,
                             int sourceWidth,
                             int sourceHeight,
                             int dstWidth,
                             int dstHeight,
                             std::vector<uint8_t> &nv12Out);
    bool convertOpaqueToNv12(const CapturedFrame &frame,
                             int dstWidth,
                             int dstHeight,
                             std::vector<uint8_t> &nv12Out);
    bool scaleNv12ToTexture(ID3D11Texture2D *source,
                            int sourceWidth,
                            int sourceHeight,
                            int dstWidth,
                            int dstHeight);
    bool scaleNv12ToHost(ID3D11Texture2D *source,
                         int sourceWidth,
                         int sourceHeight,
                         int dstWidth,
                         int dstHeight,
                         std::vector<uint8_t> &nv12Out);

    // Optional packed-mask shoulder clamp ceiling in [1, 254]. Values <= 0 or
    // >= 255 disable the remap (exact 1:1 alpha passthrough, the default).
    // Thread-safe: takes effect on the next packed dispatch with no pipeline
    // rebuild.
    void setMaskOpaqueCeiling(int ceiling) {
        maskOpaqueCeiling_.store(ceiling, std::memory_order_relaxed);
    }
    int maskOpaqueCeiling() const {
        return maskOpaqueCeiling_.load(std::memory_order_relaxed);
    }

    // Enables D3D11 multithread protection on `device()` once. Required when
    // WinRT WGC or Media Foundation's IMFDXGIDeviceManager shares this device
    // alongside the encode thread.
    void ensureMultithreadProtected();

    // True when the last SUCCESSFUL pack wrote the texture and no host bytes, so a
    // caller knows `outputTexture()` describes this frame rather than an earlier
    // one. False after a host-bytes pack and before the first pack.
    bool lastPackWroteTextureOnly() const { return lastPackTextureOnly_; }

    // The source texture's bytes, tightly packed at width * 4 per row, in BGRA
    // order whatever order the resource stores - the consumers that genuinely need
    // host pixels (the LQ encoder, which is an H.264 stream that never packs and
    // cannot be handed a texture, and the alpha classifier) are handed a frame
    // declared BGRA. `bgraOut` is resized on success and untouched on failure.
    bool readbackBgra(ID3D11Texture2D *source,
                      int width,
                      int height,
                      std::vector<uint8_t> &bgraOut);

    // The device the output texture belongs to. Exposed so a future in-process
    // encoder can adopt it through MFCreateDXGIDeviceManager instead of creating
    // a second device: a texture is only usable by the device that made it.
    ID3D11Device *device() const { return device_.Get(); }

    // The immediate context is not free-threaded, and the Spout receiver shares
    // it: OpenDirectX11(device()) makes the SDK's device and immediate context
    // this object's own. A caller that has to submit on it - the capture thread's
    // receive and its GPU to GPU copy into the receiver-owned texture - takes
    // this for the whole sequence. Packing takes it internally and never holds it
    // across a call back into the caller, so nothing here nests.
    std::mutex &contextMutex() { return contextMutex_; }

    // The context that mutex guards. A caller submitting its own copy must use
    // THIS one: SpoutLibrary's GetDX11Context() returns the DEVICE, not the
    // context (SpoutLibrary.cpp:2301 `return spout->GetDX11Device();`, an upstream
    // naming bug), so casting its void* to ID3D11DeviceContext* and calling a
    // context method on it is a hard crash inside d3d11 - measured, dump-proven.
    ID3D11DeviceContext *immediateContext() const { return context_.Get(); }

    // The packed NV12 output for the last successful pack: a real
    // DXGI_FORMAT_NV12 resource, 2W wide, carrying BIND_SHADER_RESOURCE so an
    // encoder can take it directly, and it belongs to `device()`.
    //
    // This is the zero-repack hand-off the texture-accessor requirement exists
    // for. It is written through two PLANE-SPECIFIC UAVs - an R8 view is the
    // luminance plane and an R8G8 view at half width and height is the
    // chrominance plane - because D3D11 has no plane index (`PlaneSlice` appears
    // nowhere in d3d11.h; it is D3D12-only) and a view whose format is NV12 is
    // rejected with E_INVALIDARG. R8_UINT/R8G8_UINT rather than UNORM because the
    // shader's UAVs are RWTexture2D<uint> and RWTexture2D<uint2>: a view whose
    // resource return type does not match is silently dropped by the driver
    // outside the debug layer.
    //
    // There are TWO of these, pooled, and this accessor names the one the LAST
    // pack wrote. A texture-only pack alternates between them, because the
    // encoder it was handed to may still be reading that surface when the next
    // frame's dispatch runs: see packToPackedTexture().
    //
    // Borrowed, not owned; null before the first successful pack.
    ID3D11Texture2D *outputTexture() const;

    // The resource's height, which is the packed height ROUNDED UP TO EVEN. An
    // NV12 resource requires BOTH dimensions even, so an odd packed height costs
    // one extra luma row and one extra chroma row. Those rows are not part of the
    // frame: `lastBytesOut()` stays packedNv12Bytes() and the readback drops them,
    // but a consumer sizing a copy from this accessor must not assume the
    // resource is H rows tall.
    int outputResourceHeight() const { return resourceHeight_; }

    // The resource's row pitch, in bytes, as the LAST mapping observed it. This
    // exists because the pitch is a trap in two ways and neither is guessable:
    //
    //   * It is NOT `2 * baseWidth`. D3D11 aligns it, and the alignment depends on
    //     the width: measured on this machine a 128-wide NV12 resource reports 128
    //     but a 130-wide one reports 256 and a 1300-wide one 1408. A consumer that
    //     copies `2W` bytes per row out of the resource will shear every row after
    //     the first.
    //   * The resource's PLANES are strided by it. The chroma plane begins at the
    //     luma plane's byte extent, which is `outputResourceHeight() * pitch`, and
    //     each chroma row is `pitch` bytes - not `2W`.
    //
    // So anything walking this resource must stride by this value and must not
    // derive it from the geometry. Zero until the first successful pack. Note this
    // is the SURFACE's pitch, which is not the frame's row pitch that
    // `lastBytesOut()` describes.
    unsigned outputResourceRowPitch() const { return resourceRowPitch_; }

    // The RESOURCE's own bytes from the last successful pack, read by an
    // independent mapping of the surface that does not go through the vector
    // path. This is what a texture consumer sees.
    //
    // It exists because every other assertion compares `nv12Out`, and that buffer
    // is re-derived from the resource by this class's own addressing. A
    // compensating pair of errors - one in what the shader writes and one in how
    // the readback walks the surface - yields a bit-perfect vector over a WRONG
    // surface, and a gate that only ever looks at the vector cannot see it. That
    // is not hypothetical: it is the shape of the chroma-block defect fixed in
    // 215c489, one layer down.
    //
    // The bytes are the FRAME's extent, not the whole resource: for an odd packed
    // height the resource carries one extra luma row and one extra chroma row
    // that are not part of the frame and are not included here. Rows are
    // `outputResourceRowPitch()` apart and the chroma plane begins at
    // `outputResourceHeight() * pitch`, so this is NOT a tight NV12 frame - walk
    // it with the pitch accessor. Also NOT the same as `nv12Out`'s layout, which
    // is the frame's tight layout. Empty if the device is unavailable or the pack
    // never succeeded.
    std::vector<uint8_t> mapResourceForVerification();

    // Per-phase timings of the last successful pack, in microseconds, for
    // versus::diag instrumentation.
    //
    // uploadUs and readbackUs are host-measured copies and are always reported.
    // dispatchUs needs GPU timestamp queries, and it is resolved ONE FRAME LATE:
    // a frame's interval is read while the NEXT frame packs, because an interval
    // issued in the current submission has not executed when it is read and a
    // blocking read would put the GPU's latency into the frame path. On a 5 s
    // reporting window the one-frame lag is not visible; per-frame it is real and
    // the number belongs to the previous pack's dispatch.
    int64_t lastUploadUs() const { return lastUploadUs_; }
    int64_t lastDispatchUs() const { return lastDispatchUs_; }
    int64_t lastReadbackUs() const { return lastReadbackUs_; }
    // False when this device will not report GPU timestamps, so `lastDispatchUs`
    // is unmeasured rather than small.
    bool gpuTimingAvailable() const { return timingQueriesReady_; }
    // True when `lastDispatchUs()` is a RESOLVED GPU interval. False means the
    // sample was not obtained - the previous interval had not reported, the
    // interval was disjoint, or there was no previous interval - and in that case
    // `lastDispatchUs()` is 0 because the phase was not measured, NOT because the
    // dispatch was instant. This is what lets a caller count a missing sample
    // instead of recording it as a zero.
    bool lastDispatchWasMeasured() const { return lastGpuSampleResolved_; }
    // Samples obtained and samples not obtained, over this object's life. Together
    // with the pack count they are the accounting: every pack that REACHES the
    // dispatch timing block either resolves exactly one sample or skips exactly
    // one - the first such pack skips, having no predecessor - so
    // resolved + skipped == packs_that_reached_timing - 1 while timing is on.
    // A pack that returns early, an invalid buffer or a failed allocation,
    // reaches neither counter and is not part of that relation. A run whose
    // skipped count climbs is a run whose GPU phase is invisible, which is a fact
    // a reader should see rather than infer from a small dispatchUs.
    unsigned long long gpuSamplesResolved() const { return resolvedGpuSamples_; }
    unsigned long long gpuSamplesSkipped() const { return skippedGpuSamples_; }
    // The NV12 byte count the last successful pack produced, which the diag line
    // checks against the encoder's wire geometry.
    std::size_t lastBytesOut() const { return lastBytesOut_; }

  private:
    enum class DispatchMode {
        PackedSbs,
        OpaqueBgra,
        ScaleNv12,
    };

    // The one pack/convert path all public overloads funnel into. `bgra` may be
    // null only when `srcSize` is 0 and the source is a texture instead. With
    // `sampleSourceTexture` the texture IS the source and is read through a view
    // on the device; without it the texture (if any) is staged, mapped and
    // uploaded into a byte buffer first.
    bool packPixels(const uint8_t *bgra,
                    std::size_t srcSize,
                    int width,
                    int height,
                    std::size_t srcStride,
                    ID3D11Texture2D *sourceTexture,
                    AlphaAssociation association,
                    std::vector<uint8_t> *nv12Out,
                    int scaleToBaseWidth,
                    int scaleToBaseHeight,
                    bool sampleSourceTexture = false,
                    DispatchMode mode = DispatchMode::PackedSbs);

    bool createDevice();
    bool createPipeline();
    // Which pooled output texture the current pack writes. Slot 0 is the frame
    // path's own; slot 1 exists only for the zero-copy hand-off, where the
    // encoder may still be reading the previous frame's surface.
    // The slot a HOST-BYTE pack writes. Deliberately not one of the two hand-off
    // surfaces: after a bounded miss the encoder can still reference the surface it
    // was handed, and a byte pack that reused it would rewrite the pixels under a
    // submission the transform has not consumed yet - the transform would then code
    // the previous frame from the next frame's content. Keeping byte packs on their
    // own allocation removes that hazard instead of bounding it.
    static constexpr int kBytePackSlot = 2;
    ID3D11Texture2D *activeOutputTexture() const {
        if (activeOutputSlot_ == kBytePackSlot && outputTextureByte_) {
            return outputTextureByte_.Get();
        }
        return (activeOutputSlot_ == 1 && outputTextureAlt_) ? outputTextureAlt_.Get()
                                                             : outputTexture_.Get();
    }
    ID3D11UnorderedAccessView *activeLumaView() const {
        if (activeOutputSlot_ == kBytePackSlot && lumaViewByte_) {
            return lumaViewByte_.Get();
        }
        return (activeOutputSlot_ == 1 && lumaViewAlt_) ? lumaViewAlt_.Get() : lumaView_.Get();
    }
    ID3D11UnorderedAccessView *activeChromaView() const {
        if (activeOutputSlot_ == kBytePackSlot && chromaViewByte_) {
            return chromaViewByte_.Get();
        }
        return (activeOutputSlot_ == 1 && chromaViewAlt_) ? chromaViewAlt_.Get() : chromaView_.Get();
    }
    // Sizes everything the dispatch needs for a source of sourceWidth x
    // sourceHeight and an OUTPUT base geometry of outputBaseWidth x
    // outputBaseHeight. The two differ only when the letterbox scale is in use,
    // and the identity case is expressed as an axis map rather than as a second
    // code path: x0 == x1 == column with weight 0 reproduces the byte read
    // exactly, which is what the existing parity gates assert.
    bool ensureOutputFor(int sourceWidth,
                         int sourceHeight,
                         std::size_t sourceStride,
                         int outputBaseWidth,
                         int outputBaseHeight,
                         DispatchMode mode,
                         bool needSourceBuffer);
    bool ensureSourceBuffer(int sourceHeight, std::size_t sourceStride);
    // Builds and uploads the per-column and per-row bilinear taps for a
    // destination extent, with blitBgraAspectFit's own axis arithmetic.
    bool buildAxisMap(int sourceExtent,
                      int targetExtent,
                      Microsoft::WRL::ComPtr<ID3D11Buffer> &buffer,
                      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> &view);
    // The row pitch the source texture's staging copy will report. Zero for a
    // texture that is not BGRA, which the caller treats as a refusal.
    static std::size_t textureRowPitch(ID3D11Texture2D *source);
    // The source bytes as the byte path needs them, which is BGRA. `uploadTexture`
    // stages a texture of any accepted order through this, and a format-28
    // source's staged bytes are RGBA: the copy into the source buffer is the one
    // place that order has to be changed, because a buffer has no format to say
    // it. Sized by the staging pitch and reused between packs.
    std::vector<uint8_t> uploadScratch_;
    bool uploadPixels(const uint8_t *bgra, int width, int height, std::size_t stride);
    bool uploadTexture(ID3D11Texture2D *source, int width, int height);
    // The view the resident-source shader reads t0 through. Recreated per pack,
    // because the texture it views is the receiver's copy for THAT frame.
    bool createResidentView(ID3D11Texture2D *source);
    bool createNv12ResidentViews(ID3D11Texture2D *source);
    // False when the constant buffer could not be filled. A dispatch that never
    // recorded its constants must not leave lastPackTextureOnly() set: the caller
    // would hand the previous (or cleared) surface to the encoder as this frame.
    bool dispatchPacking(AlphaAssociation association, bool sampleSourceTexture, DispatchMode mode);
    bool readbackOutput();
    // Resolves the PREVIOUS frame's query triple with
    // D3D11_ASYNC_GETDATA_DONOTFLUSH and sets lastDispatchUs_ from it. Never
    // blocks: a sample that has not reported is counted in skippedGpuSamples_ and
    // the phase stays 0. There is deliberately no GetData with flags 0 anywhere on
    // the frame path - measured on this machine, a flags-0 read of a fresh
    // interval does not block either, it returns S_FALSE, so flags 0 buys nothing
    // and on a driver that does honour the documented blocking behaviour it would
    // put the GPU's latency into the frame.
    void resolvePreviousGpuPhase();
    // Opens this frame's interval and closes it. Split because the dispatch sits
    // between them. The DISJOINT query is closed here and not only the two
    // timestamps: an interval that is never End'ed answers every read with
    // DXGI_ERROR_INVALID_CALL (measured), forever.
    void openGpuPhaseInterval();
    void closeGpuPhaseInterval();

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader_;
    // The same source compiled with SOURCE_TEXTURE defined, so the resident
    // source is read as a texture and the byte path is untouched. Two shaders
    // from one source rather than two sources: the arithmetic cannot drift.
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> textureShader_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> opaqueByteShader_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> opaqueTextureShader_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> nv12ScaleShader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    // The source frame, as bytes. Not a texture: a byte buffer has no channel
    // order for a view to reinterpret, which is what makes the BGRA input
    // unambiguous.
    Microsoft::WRL::ComPtr<ID3D11Buffer> sourceBuffer_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sourceView_;
    // t0 on the resident-source path: a float4 view over the receiver-owned BGRA
    // texture. Overwritten by each resident pack and unused by the byte path.
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> residentView_;
    // Plane SRVs for NV12 texture sources (R8_UNORM luma at t0, R8G8_UNORM chroma at t3).
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> nv12LumaView_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> nv12ChromaView_;
    // The letterbox taps, one int4 per output column and one per output row.
    // Always bound: the identity case is a map, not a branch in the shader.
    Microsoft::WRL::ComPtr<ID3D11Buffer> xAxisBuffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> yAxisBuffer_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> xAxisView_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> yAxisView_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cxAxisBuffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cyAxisBuffer_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cxAxisView_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cyAxisView_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> outputTexture_;
    // The second pooled output, used only by the zero-copy hand-off: the encoder
    // that was handed a surface may still be reading it while the next frame is
    // dispatched, so consecutive texture-only packs alternate.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> outputTextureAlt_;
    // The byte-pack surface: outside the hand-off pool on purpose (see kBytePackSlot).
    Microsoft::WRL::ComPtr<ID3D11Texture2D> outputTextureByte_;
    // Two PLANE-SPECIFIC views over the one NV12 resource: an R8 view is the
    // luminance plane and an R8G8 view at half width and height is the
    // chrominance plane. D3D11 has no plane index field, so the view format is
    // what selects the plane.
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> lumaView_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> chromaView_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> lumaViewAlt_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> chromaViewAlt_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> lumaViewByte_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> chromaViewByte_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> stagingTexture_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> readbackStagingTexture_;
    D3D11_TEXTURE2D_DESC readbackStagingDesc_{};
    // One interval is three queries, and they are kept in a small ring so that a
    // frame's interval is resolved while the NEXT frame's is in flight. Four
    // slots: the frame in flight, the previous frame whose result is being read,
    // and two spares, so a slot is never re-Begun before its result has been read
    // even if a frame issues no interval at all.
    struct TimingTriple {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint;
        Microsoft::WRL::ComPtr<ID3D11Query> begin;
        Microsoft::WRL::ComPtr<ID3D11Query> end;
    };
    static constexpr int kTimingRingSlots = 4;
    // `timingRingSlot_` is the slot of the most recently ISSUED interval, or -1
    // when none has been issued. It advances only when an interval is actually
    // opened, so a frame that returns before the timing block cannot desynchronise
    // the ring.
    std::array<TimingTriple, kTimingRingSlots> timingRing_{};
    int timingRingSlot_ = -1;

    bool ready_ = false;
    bool timingQueriesReady_ = false;
    bool lastGpuSampleResolved_ = false;
    // The slot activeOutputTexture() names: 0/1 for the hand-off pool, toggled by
    // every texture-only pack, and kBytePackSlot for every host-byte pack.
    int activeOutputSlot_ = 0;
    // Whether the last successful pack wrote the texture and no host bytes.
    bool lastPackTextureOnly_ = false;
    unsigned long long resolvedGpuSamples_ = 0;
    unsigned long long skippedGpuSamples_ = 0;
    int sourceWidth_ = 0;
    int sourceHeight_ = 0;
    DispatchMode outputMode_ = DispatchMode::PackedSbs;
    int cFitX_ = 0;
    int cFitY_ = 0;
    int cFitW_ = 0;
    int cFitH_ = 0;
    std::atomic<int> maskOpaqueCeiling_{255};
    bool multithreadProtected_ = false;
    // The OUTPUT base geometry, which equals the source geometry on every
    // identity path and differs only when the letterbox scale is in use.
    int outputBaseWidth_ = 0;
    int outputBaseHeight_ = 0;
    // The fitted rect inside the output base geometry, from
    // computeAspectFitRect. Full-frame on the identity path, so the pad branch in
    // the shader is unreachable there.
    int fitX_ = 0;
    int fitY_ = 0;
    int fitW_ = 0;
    int fitH_ = 0;
    // The row pitch of the source bytes currently in sourceBuffer_. It is the
    // caller's stride on the frame overload, and the staging pitch on the
    // texture overload, and the shader reads it from the constant buffer.
    std::size_t sourceStride_ = 0;
    int outputWidth_ = 0;
    int outputHeight_ = 0;
    // The NV12 resource's height, which is the packed height rounded up to even.
    int resourceHeight_ = 0;
    // The mapped resource's row pitch from the last readback, and whether it has
    // ever been observed. Exposed as outputResourceRowPitch(); zero means "not
    // measured yet", which is distinct from a pitch.
    unsigned resourceRowPitch_ = 0;
    // Scratch for the readback, so no frame allocates. It is deliberately not
    // the caller's buffer: `nv12Out` is touched exactly once, at the end, which
    // is what keeps a failed pack from modifying it.
    std::vector<uint8_t> stagingBytes_;
    // The frame itself, `packedBytes_` long, taken from stagingBytes_.
    std::vector<uint8_t> stagingFrame_;
    // The packed NV12 frame's exact size, which is what the caller receives and
    // what the diag line's byte invariant is checked against.
    std::size_t packedBytes_ = 0;
    int64_t lastUploadUs_ = 0;
    int64_t lastDispatchUs_ = 0;
    int64_t lastReadbackUs_ = 0;
    std::size_t lastBytesOut_ = 0;
    // See contextMutex(). Held by every pack that submits and by every readback,
    // so a pack cannot interleave with the capture thread's receive.
    std::mutex contextMutex_;
};

}  // namespace versus::video

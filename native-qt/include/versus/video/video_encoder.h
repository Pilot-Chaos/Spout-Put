#pragma once

#include "versus/media_defaults.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "versus/video/sbs_alpha_pack.h"

// The D3D11 types the packed-texture hand-off names. Declared rather than
// included: this header is on the include path of every test binary and has no
// business pulling d3d11.h in, and the zero-copy entry points only ever take
// pointers.
struct ID3D11Device;
struct ID3D11Texture2D;

namespace versus::diag {
class PipelineDiag;
}

namespace versus::video {

struct CapturedFrame;

enum class VideoCodec {
    H264,
    H265,
    VP8,
    VP9,
    AV1
};

enum class HardwareEncoder {
    None,
    NVENC,
    QuickSync,
    AMF
};

enum class AlphaBackgroundMode {
    None,
    Chroma,
    Opaque
};

enum class EncodeFailureKind {
    None,
    Timeout,
    Backpressure,
    OutputStalled,
    ProcessExited,
    IoFailure,
    InvalidInput,
    Unsupported
};

struct EncoderConfig {
    VideoCodec codec = VideoCodec::H264;
    HardwareEncoder preferredHardware = HardwareEncoder::NVENC;
    // Auto is vendor-neutral and may fall back to software. When this is true,
    // preferredHardware is a strict user selection and may not change category.
    bool explicitEncoderSelection = false;
    bool forceFfmpegNvenc = false;
    // Prefer the in-process Media Foundation encoder for a non-H.264 codec instead
    // of forcing the external FFmpeg child. `primaryVideoEncoderConfig` sets it for
    // AV1/H265 in every shipping derivation; initialize() falls back to the child
    // when no in-process MFT can be created. The bench overrides it after
    // derivation to select either route.
    bool preferInProcessMf = false;
    std::string ffmpegPath;
    std::string ffmpegOptions;
    // Dual-track alpha receivers consume the alpha frame already cached for
    // the primary frame's RTP timestamp. Startup/recovery therefore requires
    // every VP9 packet from both protected tracks to be independently
    // decodable; user FFmpeg options may not weaken this contract.
    bool requireEveryFrameKeyframe = false;
    bool enableAlpha = false;
    AlphaBackgroundMode alphaBackgroundMode = AlphaBackgroundMode::None;
    uint8_t alphaBackgroundRed = 0;
    uint8_t alphaBackgroundGreen = 255;
    uint8_t alphaBackgroundBlue = 0;
    // The only field that requests packing. width and height are always BASE
    // dimensions, and packing is applied exactly once - by
    // primaryVideoEncoderConfig and at the peer-reporting sites - never twice.
    AlphaPacking alphaPacking = AlphaPacking::None;
    // Whether the frames this encoder will be handed are packed NV12 rather than
    // BGRA. A statement about the INPUT, so it is set by
    // primaryVideoEncoderConfig (the one place that knows packing was requested,
    // and is about to clear alphaPacking) and read by the Media Foundation
    // input-type choice, which runs at initialisation where no frame exists to
    // inspect.
    //
    // It is NOT derivable from width: the doubled width is a consequence of
    // packing rather than the fact itself, and a config whose width happens to be
    // widened for another reason would otherwise claim to carry NV12. Default
    // false, so every existing construction keeps the BGRA behaviour.
    //
    // Trap, because this field is DERIVED rather than user-set and the struct's
    // operator== is defaulted (below), so it participates in equality: comparing a
    // config that has been through primaryVideoEncoderConfig against one that has
    // not reports a difference that is derivation rather than intent. Nothing does
    // that today - the only config-vs-config comparison compares two app-level
    // configs, where the field is false on both sides - but a future one would see
    // a spurious change.
    bool prefersNv12Frames = false;
    int width = defaults::VideoWidth;
    int height = defaults::VideoHeight;
    int frameRate = defaults::VideoFps;
    int bitrate = defaults::VideoBitrateKbps;
    int minBitrate = defaults::VideoBitrateKbps / 2;
    int maxBitrate = defaults::VideoBitrateKbps;
    int gopSize = defaults::VideoFps;
    int bFrames = 0;
    bool lowLatency = true;
    bool operator==(const EncoderConfig &) const = default;
};

struct EncodedPacket {
    std::vector<uint8_t> data;
    // Identity of the CapturedFrame that produced this packet. This remains
    // independent of backend encoder PTS/DTS, which may be a private frame
    // counter or otherwise diverge between primary and alpha encoders.
    int64_t sourceTimestamp = std::numeric_limits<int64_t>::min();
    int64_t pts = 0;
    int64_t dts = 0;
    bool isKeyframe = false;
    VideoCodec codec = VideoCodec::H264;
};

struct FfmpegProbeInfo {
    bool resolved = false;
    bool bundled = false;
    bool userOverride = false;
    bool hasLibvpxVp9 = false;
    bool gplEnabled = false;
    bool nonfreeEnabled = false;
    std::string path;
    std::string version;
    std::string configuration;
    std::string error;
};

namespace detail {

struct FfmpegOptionPolicyResult {
    std::vector<std::string> args;
    std::vector<std::string> rejectedOptions;
};

enum class H264BitstreamFormat {
    Auto,
    AnnexB,
    Avcc,
};

// Reports whether an H.264 access unit contains an IDR VCL NAL. Parameter-set
// NALs alone are configuration, not random-access pictures.
bool h264AccessUnitIsKeyframe(
    const std::vector<uint8_t> &accessUnit,
    H264BitstreamFormat format = H264BitstreamFormat::Auto);

// Dependency-injected orchestration used by the Media Foundation path after a
// warm-up packet has been observed. The callbacks are also an observation seam
// for proving that a warmed activation can never become the live encoder.
struct MediaFoundationWarmupLifecycle {
    std::function<void()> releaseWarmedTransform;
    std::function<bool()> shutdownActivation;
    std::function<bool()> activateFreshTransform;
    std::function<bool()> configureFreshTransform;
    std::function<void()> clearLiveIdentityState;
};

bool prepareFreshMediaFoundationEncoderAfterWarmup(
    const MediaFoundationWarmupLifecycle &lifecycle);

// The external FFmpeg process can continue consuming stdin while producing no
// stdout. Bound source identities independently of the small input queue so a
// stalled encoder cannot grow memory indefinitely or later mislabel output.
class BoundedSourceTimestampQueue {
  public:
    explicit BoundedSourceTimestampQueue(std::size_t capacity = 16);

    bool tryPush(int64_t sourceTimestamp);
    bool tryPop(int64_t &sourceTimestamp);
    void clear();
    std::size_t size() const;
    std::size_t capacity() const;

  private:
    std::size_t capacity_;
    std::deque<int64_t> timestamps_;
};

// Appends only explicitly timing-neutral custom options in protected mode,
// then appends mandatory values last. Unknown/current-future FFmpeg aliases
// therefore cannot weaken codec, GOP, latency, topology, or frame identity.
FfmpegOptionPolicyResult appendProtectedVp9Options(
    std::vector<std::string> baseArgs,
    const std::vector<std::string> &customArgs);

// IVF carries raw codec frames. These helpers derive random-access status from
// the encoded payload rather than trusting the configured GOP intent.
bool vp9FrameIsKeyframe(const std::vector<uint8_t> &packet);
bool ivfFrameIsKeyframe(VideoCodec codec, const std::vector<uint8_t> &packet);
bool protectedVp9RuntimeContractHealthy(bool initialized,
                                        bool requireEveryFrameKeyframe,
                                        VideoCodec activeCodec,
                                        const std::string &activeEncoderName,
                                        bool mostRecentProtectedPacketHealthy);

// A vendor-neutral Media Foundation MFT can be enumerated as hardware even
// when the requested NVIDIA MFT failed. Use the bundled FFmpeg NVENC path to
// preserve the user's explicit NVENC choice in that case.
bool shouldRetryH264NvencWithFfmpeg(const EncoderConfig &config,
                                    const std::string &activeEncoderName,
                                    bool hardwareEncoderActive);

}  // namespace detail

// The one CPU scaling routine in the tree, exposed so the alpha-packing fallback
// can reach it rather than growing a second implementation of one algorithm: two
// implementations of the same arithmetic can drift silently, which is how a
// chroma defect survived a green gate on this task's board.
//
// It is `blitBgraAspectFit` itself, which `convertBGRAtoNV12` already calls and
// which the fused GPU pass was held byte-for-byte against. It is file-local to
// video_encoder.cpp, so this accessor exists to avoid the second copy.
void scaleBgraAspectFit(const uint8_t *src, int srcW, int srcH, int srcStride,
                        uint8_t *dst, int dstW, int dstH, int dstStride,
                        const EncoderConfig &config);

class VideoEncoder {
  public:
    VideoEncoder();
    ~VideoEncoder();

    // Optional handover input primes a bounded, discarded prefix. Initialization
    // succeeds only after verifying it; the next fresh input starts live output.
    bool initialize(const EncoderConfig &config, const CapturedFrame *handoverFrame = nullptr);
    void shutdown();
    // Caller must exclude encode/configuration calls on both instances.
    // Callbacks remain attached to their public encoder object.
    void swapPipeline(VideoEncoder &other);
    uint64_t configurationRevision() const { return configurationRevision_; }

    bool encode(const CapturedFrame &frame, EncodedPacket &packet);
    // Encodes using the frame's normal timing while attaching an explicit,
    // caller-owned source identity to the eventual delayed output packet.
    bool encodeWithSourceTimestamp(const CapturedFrame &frame,
                                   EncodedPacket &packet,
                                   int64_t sourceTimestamp);

    // ---- Zero-copy packed-texture hand-off ----
    //
    // The packed 2W x H NV12 frame normally reaches the encoder as host bytes: the
    // packer maps the surface back to the CPU and this class copies those bytes
    // into an MF memory buffer, two host copies of 6.2 MB per 1080p frame with a
    // ~1.9 ms blocking Map in front of them. An in-process hardware Media
    // Foundation encoder can instead take the packer's surface directly as a DXGI
    // surface buffer, and these three calls are that path: adopt the device the
    // surface lives on, ask whether it can be taken, hand it over.
    //
    // `device` is the GPU packer's device (GpuAlphaPacker::device()) and must be
    // given before initialize(): the DXGI device manager is reset onto a device
    // once, at initialisation. It is not owned; the caller keeps it alive for the
    // encoder's lifetime.
    //
    // Nothing about the packed bytes, layout, geometry rules or codec
    // configuration changes here - this is transport only.
    void adoptD3D11Device(ID3D11Device *device);
    // True while this encoder can consume a packed NV12 texture OF THIS WIRE
    // GEOMETRY right now: an in-process hardware Media Foundation transform with an
    // NV12 input type, on the adopted device, with nothing outstanding.
    //
    // "Right now" is the load-bearing half. The transform is async, so it may still
    // hold the sample of the previous hand-off; until that sample has no references
    // left, handing over the next frame would let the packer write a surface that
    // sample still points at. This answers false in that case and the caller packs
    // to host bytes for the frame - so the pooled surfaces' safety is ENFORCED here,
    // not assumed from the pool's size. A geometry mismatch also answers false,
    // which keeps the refusal off the frame path. The external FFmpeg child and a
    // software MFT answer false always: both need host bytes.
    bool acceptsPackedNv12Texture(int wireWidth, int wireHeight) const;
    // True while this encoder's packed frames can use the surface hand-off at all:
    // packed input was requested, the route is in-process, and the transform is
    // capable (hardware, D3D11-aware, on the adopted device, NV12). Capability, not
    // the transient ownership answer of acceptsPackedNv12Texture, so status/health
    // readers do not flicker while a hand-off is unconfirmed.
    bool zeroCopyActive() const;
    // Submits `packedNv12` - the packer's output surface, `wireWidth` x
    // `wireHeight` NV12, created on the adopted device - as this frame's input.
    // `timestamp` is the capture timestamp in the same 100 ns units a
    // CapturedFrame carries (zero means "none"). Returns false without submitting
    // when the texture cannot be taken, in which case the caller must fall back to
    // encodeWithSourceTimestamp with host bytes.
    bool encodePackedTextureWithSourceTimestamp(ID3D11Texture2D *packedNv12,
                                                int wireWidth,
                                                int wireHeight,
                                                int64_t timestamp,
                                                EncodedPacket &packet,
                                                int64_t sourceTimestamp);
    // Hand-offs that reached the transform, and hand-offs refused because the host
    // or the previous sample would not allow one. The second is not a failure
    // counter for the stream (the frame goes to the host path); it is what shows
    // whether the ownership check is ever load-bearing on this machine.
    unsigned long long packedTextureHandoffs() const;
    unsigned long long packedTextureHandoffRefusals() const;
    // True while a hand-off is unconfirmed: the transform has not produced output
    // since it was handed a surface, so nothing more may be handed over (see the
    // ownership rule in video_encoder.cpp). The bench and the gate read it to show
    // that the rule was exercised rather than merely compiled.
    bool packedTextureHandoffUnconfirmed() const;
    // Test-only seams for the ownership rule, same shape as the other testOnly*
    // hooks in this header and unreachable from any shipped call site.
    //
    // The first makes the next hand-off report a bounded miss (no packet produced).
    // The second makes it report a packet that answers an EARLIER submission - the
    // case the rule must also cover, and the one a produced-packet test alone misses.
    static void testOnlySimulateHandoffMiss(bool enable);
    static void testOnlySimulateHandoffPrefetchedPacket(bool enable);
    // Test-only seams for the route fallback chain, so
    // Native -> FFmpeg(vendor) -> FFmpeg(software) can be exercised on a host
    // where every stage is available. Unreachable from shipped call sites.
    static void testOnlyForceInProcessMfFailure(bool enable);
    static void testOnlyForceExternalVendorFailure(bool enable);
    // Test-only: make the transform pretend MF_SA_D3D11_AWARE is absent, so the
    // host-bytes diagnosis can be exercised on a host whose MFT advertises it.
    static void testOnlyForceD3d11Unaware(bool enable);
    // Test-only bridge to the pure diagnosis used for the zero-copy fallback
    // reason. The boolean order mirrors accept's checks, first failure wins.
    static std::string testOnlyPackedZeroCopyReason(bool externalChild,
                                                    bool inProcessReady,
                                                    bool hardware,
                                                    bool aware,
                                                    bool adoptedDevice,
                                                    bool deviceManager,
                                                    bool attachFailed,
                                                    bool nv12Input);
    // The external FFmpeg path parses packets in submission order and labels
    // each one at parse time, but only one identity is answerable per call: on
    // IVF it is the submitted frame's, on Annex-B it is the previously submitted
    // frame's, because the frame this call submitted is what closes that access
    // unit. A packet that is not the answer is NOT thrown away and NOT returned
    // in place of it: the call holds it here and waits, inside its budget, for
    // the packet it can be answered with. Delivery is therefore batched - the
    // caller must drain these before sending the packet the encode call
    // returned, or the stream starves (see the batch-return brief, dead end 2).
    // In steady state this list is empty and the batch is one packet; it is
    // non-empty at a stream start and after a stall, bounded by
    // kMaxHeldExternalPackets.
    std::vector<EncodedPacket> takePendingPackets();
    void setBitrate(int kbps);
    void requestKeyframe();
    bool guaranteesEveryFrameKeyframe() const;
    VideoCodec activeCodec() const;
    std::string activeCodecName() const;
    std::string activeEncoderName() const;
    std::string requestedEncoderMode() const;
    std::string activeEncoderCategory() const;
    std::string encoderFallbackReason() const;
    std::string activeInputFormatName() const;
    bool isHardwareEncoderActive() const;
    EncodeFailureKind lastEncodeFailureKind() const;

    static std::string resolveFfmpegPath(const std::string &configuredPath = {});
    static FfmpegProbeInfo probeFfmpeg(const std::string &configuredPath = {});
    // Diagnostics must not launch a process or wait for an in-flight probe.
    static FfmpegProbeInfo completedFfmpegProbe(const std::string &configuredPath = {});

    using PacketCallback = std::function<void(const EncodedPacket &)>;
    void setPacketCallback(PacketCallback cb) { packetCallback_ = std::move(cb); }

    // Where the encoder-ingest counters are recorded: backpressure, queue
    // high-water, the measured buffer size the encoder is handed, and the pipe's
    // own write throughput. The app owns the instance and hands it in once;
    // leaving it unset records nothing and costs one null check per site. Not
    // owned, and it must outlive this object.
    void setPipelineDiag(versus::diag::PipelineDiag *diag);

    // Test-only bridge to Impl::convertBGRAtoNV12, for the fused kernel's
    // parity oracle. Reached only by the test-only free function declared in
    // tests/test_nv12_kernel.cpp and defined in video_encoder.cpp; it exists
    // because Impl is private, so a free function cannot construct it directly.
    static void testOnlyConvertBGRAtoNV12(const uint8_t *bgra,
                                          int srcW,
                                          int srcH,
                                          std::size_t srcStride,
                                          uint8_t *nv12,
                                          int dstW,
                                          int dstH);

    // Test-only bridge to Impl::prepareExternalInputFrame, for the ingest gate in
    // tests/test_nv12_passthrough.cpp. Same shape and same reason as the oracle
    // above: Impl is private, and the predicate tests can pin the decision the
    // NV12 branch makes but not that the branch makes it. `encoderWidth`/
    // `encoderHeight` are the geometry the encoder is configured with, which is
    // what the geometry guard compares the frame against. Reached only by the
    // test-only free function in that test file.
    static bool testOnlyPrepareExternalInput(const CapturedFrame &input,
                                             int encoderWidth,
                                             int encoderHeight,
                                             std::vector<uint8_t> &out,
                                             std::size_t &ingestBytes);

    // Test-only bridge to Impl::shouldPreferRgbInput, for the Media Foundation
    // input-preference gate. The pure rule is gated directly; this pins that the
    // CALL SITE reads the frame-format signal, which is where the defect lived.
    // `encoderName` and `hardware` stand in for the activated encoder, and
    // `framesArePackedNv12` is the config flag. No encoder is built.
    static bool testOnlyPrefersRgbInput(const std::string &encoderName,
                                        bool hardware,
                                        bool framesArePackedNv12);

    // Test-only bridge to Impl::testOnlyWarmupProbeFrame, i.e. to the format the
    // warm-up probe will hand the encoder. The probe's format is the mandatory half
    // of the NV12 input-preference fix and is otherwise uncovered - a mutation
    // restoring the unconditional BGRA probe leaves every other assertion green.
    //
    // `framesArePackedNv12` and `externalInputIsGray` are the two inputs that
    // decide the shape; the bridge sets them on the Impl, because the real probe
    // reads them from the encoder's own state.
    struct ProbeFrameShape {
        // A CapturedFrame::Format value, as an int because that enum lives in
        // window_capture.h, which this header does not include. The gate compares
        // it against CapturedFrame::Format.
        int format = 0;
        int stride = 0;
        std::size_t bytes = 0;
    };
    static ProbeFrameShape testOnlyWarmupProbeFrame(int encoderWidth,
                                                    int encoderHeight,
                                                    bool framesArePackedNv12,
                                                    bool externalInputIsGray);

    // Test-only bridge to Impl's GAME_CAPTURE_MF_INPUT PARSER. Exists so the gate
    // can pin what the override means: it is the operator's escape hatch and the
    // only way to reproduce the original diagnosis, and nothing else fails if its
    // values are changed.
    //
    // Takes the raw value rather than reading the environment, because the test
    // binary's static CRT and Qt's dynamic one do not share an environment block on
    // this build - measured: the gate read Auto after qputenv. Pinning the parser is
    // the part that can be gated; the precedence (override before the rule) is
    // structural in chooseInputType.
    //
    // Returns an `int` matching Impl's private MfInputPreference (Auto=0, NV12=1,
    // RGB32=2) rather than exposing that enum in this header; the test declares a
    // matching local enum by name so the assertions read as states.
    static int testOnlyMfInputPreference(const char *rawValue);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    EncoderConfig config_;
    EncoderConfig requestedConfig_;
    PacketCallback packetCallback_;
    bool initialized_ = false;
    uint64_t configurationRevision_ = 0;
    std::string fallbackReason_;
    std::atomic<bool> protectedPacketContractHealthy_{false};
    // The app's ingest sink, forwarded into impl_ wherever impl_ is (re)created
    // or swapped. Held here rather than in Impl because swapPipeline moves Impl
    // to the other object, and the sink belongs to this caller's lifetime.
    versus::diag::PipelineDiag *pipelineDiag_ = nullptr;
    // The device adopted by adoptD3D11Device(), non-owning, re-applied to Impl on
    // every initialisation. Held here for the same reason as the sink: an Impl is
    // rebuilt across a reconfigure, and the packed-texture hand-off has to survive
    // that.
    ID3D11Device *adoptedD3dDevice_ = nullptr;
};

}  // namespace versus::video

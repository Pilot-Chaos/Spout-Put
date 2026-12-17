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
    // True when the frames this encoder receives are packed NV12, not BGRA. Set
    // by primaryVideoEncoderConfig (the only place that knows packing was
    // requested) and read by the Media Foundation input-type choice. Not derivable
    // from width. Derived, and participates in the defaulted operator==: a config
    // that has been through primaryVideoEncoderConfig compares unequal to one that
    // has not.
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
    // Instead of mapping the packed NV12 surface back to host bytes (two 6.2 MB
    // copies per 1080p frame and a ~1.9 ms blocking Map), an in-process hardware
    // Media Foundation encoder can take the packer's surface directly as a DXGI
    // surface buffer. Transport only; packed bytes, layout and geometry rules are
    // unchanged.
    //
    // `device` is GpuAlphaPacker::device(), non-owning, and must be adopted before
    // initialize(): the DXGI device manager is reset onto it once.
    void adoptD3D11Device(ID3D11Device *device);

    // True while this encoder can consume a packed NV12 texture OF THIS GEOMETRY
    // right now. "Right now" is load-bearing: the transform is async and may still
    // hold the previous sample; handing over the next frame would let the packer
    // rewrite that surface. False means the caller packs to host bytes. A geometry
    // mismatch also answers false. External FFmpeg and software MFTs always false.
    bool acceptsPackedNv12Texture(int wireWidth, int wireHeight) const;

    // Capability, not transient ownership: packed input requested, in-process
    // route, capable transform on the adopted device. Status/health readers use
    // this so they do not flicker while a hand-off is unconfirmed.
    bool zeroCopyActive() const;

    // Submit `packedNv12` (wireWidth x wireHeight NV12 on the adopted device) as
    // this frame's input. `timestamp` uses CapturedFrame's 100 ns units (zero =
    // none). False means the texture cannot be taken; fall back to
    // encodeWithSourceTimestamp with host bytes.
    bool encodePackedTextureWithSourceTimestamp(ID3D11Texture2D *packedNv12,
                                                int wireWidth,
                                                int wireHeight,
                                                int64_t timestamp,
                                                EncodedPacket &packet,
                                                int64_t sourceTimestamp);

    // Hand-offs that reached the transform, and refusals because the host or the
    // previous sample would not allow one. A refusal is not a stream failure (the
    // frame goes to the host path); it shows whether the ownership check is
    // load-bearing.
    unsigned long long packedTextureHandoffs() const;
    unsigned long long packedTextureHandoffRefusals() const;
    // True until the transform produces output for a hand-off, so nothing more may
    // be handed over while true.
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
    // External FFmpeg packets that were parsed but not answerable by the last
    // encode call: IVF answers the submitted frame, Annex-B the previously
    // submitted one. They are held (never dropped) until answerable, inside the
    // call's budget. Drain this before sending the returned packet or the stream
    // starves. Steady state empty; start/stall bounded by kMaxHeldExternalPackets.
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

    // Encoder-ingest counters sink (backpressure, queue high-water, ingest bytes,
    // pipe throughput). Owned by the app; unset records nothing. Must outlive this.
    void setPipelineDiag(versus::diag::PipelineDiag *diag);

    // Test-only seam, no production caller: starts the external FFmpeg IO workers again while a set
    // is already running. That is the operation that used to abort the process silently (assigning
    // over a joinable std::thread calls std::terminate), so a test can pin the invariant
    // deterministically. Returns false when no external pipeline is live.
    bool restartExternalIoWorkersForTesting();

    // Test-only bridge to Impl::convertBGRAtoNV12 for the fused kernel oracle;
    // Impl is private, so the test's free function cannot construct it.
    static void testOnlyConvertBGRAtoNV12(const uint8_t *bgra,
                                          int srcW,
                                          int srcH,
                                          std::size_t srcStride,
                                          uint8_t *nv12,
                                          int dstW,
                                          int dstH);

    // Test-only bridge to Impl::prepareExternalInputFrame for the ingest gate.
    // encoderWidth/Height is the configured geometry the guard compares against.
    static bool testOnlyPrepareExternalInput(const CapturedFrame &input,
                                             int encoderWidth,
                                             int encoderHeight,
                                             std::vector<uint8_t> &out,
                                             std::size_t &ingestBytes);

    // Test-only: pins the Media Foundation input-preference call site.
    static bool testOnlyPrefersRgbInput(const std::string &encoderName,
                                        bool hardware,
                                        bool framesArePackedNv12);

    // Test-only: the format the warm-up probe hands the encoder.
    struct ProbeFrameShape {
        int format = 0;  // CapturedFrame::Format, as int (header not included)
        int stride = 0;
        std::size_t bytes = 0;
    };
    static ProbeFrameShape testOnlyWarmupProbeFrame(int encoderWidth,
                                                    int encoderHeight,
                                                    bool framesArePackedNv12,
                                                    bool externalInputIsGray);

    // Test-only: parses the GAME_CAPTURE_MF_INPUT value. The test binary and Qt
    // do not share an environment block on this build, so the value is passed in.
    // Returns Impl's int form (Auto=0, NV12=1, RGB32=2).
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
    // App ingest sink, re-applied to every rebuilt Impl.
    versus::diag::PipelineDiag *pipelineDiag_ = nullptr;
    // Device adopted by adoptD3D11Device(), non-owning, re-applied on reconfigure.
    ID3D11Device *adoptedD3dDevice_ = nullptr;
};

}  // namespace versus::video

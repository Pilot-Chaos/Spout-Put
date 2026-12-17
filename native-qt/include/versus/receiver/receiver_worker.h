#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdint>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "versus/receiver/packed_alpha_protocol.h"
#include "versus/receiver/sbs_unpacker.h"
#include "versus/receiver/video_decoder.h"
#include "versus/receiver/worker_protocol.h"

// The receiver worker's core.
//
// What lives here: the one D3D11 device the whole worker shares, the BGRA ring the video path fills,
// the state machine the JSON-lines loop drives, (Task 10b) the video path itself - viewer session,
// receive pipeline, decoder, visible-frame crop, SBS unpack and the Spout publish - and (Task 10c) the
// audio path: Opus decode, the WASAPI renderer and the 1x1 capture window Streamlabs targets.
//
// The device is owned here and borrowed by everything else: the decoder, the SbsUnpacker and the
// Spout sender all take this pointer, because two devices in one process means two texture heaps and
// a silent black frame where a copy failed. ID3D11Multithread protection is enabled because the
// sender thread and the unpack run on different threads against that one device and one immediate
// context.

namespace rtc {
class Track;
}

namespace versus::receiver {

class ReceiveMediaPipeline;
class ViewerSession;
enum class ViewerCodec;
class ViewerSignalingPort;
class OpusDecoder;
class ReceiverAudioWindow;

// One received audio frame: an Opus packet and the media time it represents. `lost` carries a gap
// the RTP path detected, so the decoder conceals it instead of decoding nothing.
struct WorkerAudioPacket {
    std::vector<std::uint8_t> opus;
    std::int64_t ptsMicroseconds = 0;
    bool lost = false;
};

// The seam the audio path pulls from: the Opus RTP queue in production, a scripted fixture in the
// tests. False means "nothing decoded yet", exactly like WorkerAccessUnitSource.
class WorkerAudioSource {
  public:
    virtual ~WorkerAudioSource() = default;
    virtual bool next(WorkerAudioPacket &packet) = 0;
};

// Where decoded audio goes. Production is the shared-mode WASAPI renderer behind this interface, so
// the worker never needs an audio device to be testable. Contract: the output owns gain and mute -
// the worker forwards setVolumePercent/setMuted and submits untouched interleaved 48 kHz float
// stereo frames, exactly what versus::receiver::AudioRenderer::submit expects.
class WorkerAudioOutput {
  public:
    virtual ~WorkerAudioOutput() = default;
    virtual bool open(const std::string &deviceId) = 0;
    virtual void submit(const float *samples, std::size_t frames) = 0;
    virtual void setVolumePercent(float percent) = 0;
    virtual void setMuted(bool muted) = 0;
    // Media time, in seconds, at the end of the newest submitted block. The WASAPI renderer compares
    // it with its played position to trim drift (AudioRenderer::setMediaPositionSeconds); outputs
    // without a clock ignore it.
    virtual void setMediaPositionSeconds(double seconds) { (void)seconds; }
    [[nodiscard]] virtual double levelRms() const = 0;
    // Sample-stage misses that reach the endpoint as silence. Default 0 for the test outputs; the
    // WASAPI renderer reports the sink's underrun count, which is what a click in the card log is
    // correlated against.
    [[nodiscard]] virtual std::uint64_t underruns() const { return 0; }
    // Current measured A/V offset in milliseconds from the render clock (media position minus played
    // position plus latency; positive = audio behind media). Nullopt for outputs without a real
    // clock measurement, so diagnostics publish null rather than a false zero.
    [[nodiscard]] virtual std::optional<int> avOffsetMs() const { return std::nullopt; }
    virtual void close() = 0;
};

// The production output: AudioRenderer plus the 220 ms fade-then-stop close.
[[nodiscard]] std::unique_ptr<WorkerAudioOutput> makeRendererAudioOutput();

// One already-depacketized access unit: Annex B for H.264/H.265, one temporal unit of OBUs for AV1.
struct WorkerAccessUnit {
    std::vector<std::uint8_t> bytes;
    std::int64_t ptsMicroseconds = 0;
    bool keyframe = true;
};

// The seam the video path pulls from: the receive pipeline in production, a fixture in the tests.
// False means "no frame yet", which is what the first-frame timeout is about - it is not an error.
class WorkerAccessUnitSource {
  public:
    virtual ~WorkerAccessUnitSource() = default;
    virtual bool next(WorkerAccessUnit &unit) = 0;
    virtual bool nextAt(WorkerAccessUnit &unit, std::int64_t nowMs)
    {
        (void)nowMs;
        return next(unit);
    }
};

// One unpacked, ready-to-publish frame: a texture in the worker's ring, already cropped to the
// visible frame and carrying straight alpha.
struct WorkerVideoFrame {
    ID3D11Texture2D *texture = nullptr;
    int width = 0;         // displayed width (one SBS half)
    int height = 0;        // displayed rows
    int packedWidth = 0;   // visible packed width, cropping included
    int packedHeight = 0;
    std::int64_t ptsMicroseconds = 0;
};

// Where frames go. Production is the Spout sender; the integration test records the calls so it can
// assert delivery and that the clear is the last thing published.
class WorkerFrameSink {
  public:
    virtual ~WorkerFrameSink() = default;
    virtual bool submit(const WorkerVideoFrame &frame) = 0;
    virtual void clear() = 0;
    // Non-blocking clear for mid-stream stall wipes so pump() and pumpAudio() are not stalled.
    // Test fakes default to clear() so existing assertions keep observing the wipe.
    virtual void clearAsync() { clear(); }
    [[nodiscard]] virtual bool cleared() const = 0;
    // Returns true and fills `detail` when the sink hit a terminal refusal (such as a Spout `_1`
    // name collision or a foreign-device texture) that should transition the worker to Failed.
    [[nodiscard]] virtual bool fatalError(std::string *detail) const
    {
        (void)detail;
        return false;
    }
};

enum class WorkerState {
    Idle,
    Starting,
    Live,
    Failed,
};

// The guard around the viewer session's track callbacks. A callback enters the gate before it reads
// the worker's session/pipeline state; teardown calls closeAndWait() before it replaces that state,
// so an in-flight callback finishes while the worker is still intact and a late callback from the
// old session is refused. The gate is shared (not a worker member) so a stale callback can still
// lock it after the worker is gone, and the worker's separate callbackAlive_ token rejects the
// stale callback before it dereferences `this`.
class TrackCallbackGate {
  public:
    // True when the callback may run; on true the caller must call leave() exactly once.
    [[nodiscard]] bool enter();
    void leave();
    // Rejects further entries, then waits for every in-flight callback to leave.
    void closeAndWait();
    // Reopens the gate when a new session's callbacks are installed.
    void reopen();

  private:
    std::mutex mutex_;
    std::condition_variable idle_;
    int inFlight_ = 0;
    bool closed_ = false;
};

// The receive layout a packed-sbs-v1 announcement describes. The meta's carrier decides packing
// ("2w" = colour left, mask right); sizes are taken as announced, and zero keeps the "derive it from
// the decoded frame" fallback. Pure so the mapping is testable without a data channel.
struct PackedAlphaLayout {
    bool packed = false;
    int packedWidth = 0;
    int packedHeight = 0;
    int displayWidth = 0;
    int displayHeight = 0;
};

[[nodiscard]] PackedAlphaLayout packedAlphaLayoutFrom(const PackedAlphaMeta &meta);

struct WorkerConfig {
    std::string streamId;
    std::string room;
    std::string password;
    std::string salt = "vdo.ninja";
    std::string wss = "wss://wss.vdo.ninja";
    bool passwordDisabled = false;
    std::string senderName;
    std::string audioDeviceId;
    int volume = 100;
    bool mute = false;
    int bufferMs = 0;
    // The unpack shader controls, as the card configured them. Defaults are the conforming
    // packed-sbs-v1 values, so a worker started without them unpacks exactly as it did before.
    double splitFraction = 0.5;
    bool limitedRange = true;
    double alphaGain = 1.0;
    double alphaLift = 0.0;
    bool testTone = false;
    // Names the capture window class SpoutPutReceiverAudio_<card>, so two workers of the same
    // executable are distinguishable in Streamlabs' Application Audio Capture list.
    int card = 0;

    // The codec the stream carries. The viewer session fills this from the offer; a test that feeds
    // access units directly sets it itself.
    VideoCodec codec = VideoCodec::H264;

    // True for the packed-sbs-v1 layout (colour left, mask right); false for an opaque stream that
    // arrives as plain W x H video. Two sources set it: the card's explicit "sender packs SBS"
    // option starts the layout true, and an acknowledged packed-sbs-v1 announcement is adopted when
    // it arrives and overrides the declaration. No caller may infer the layout from geometry alone,
    // so an unannounced stream stays opaque by default. At publish time the decoded frame's visible
    // size is authoritative for the wire geometry (a sender can change resolution without
    // re-announcing); the worker enforces the layout contract on it:
    //   SBS on:  packed = 2W x H, display = W x H
    //   SBS off: packed = W x H,  display = W x H
    // The packed frame is the decoder's visible picture, not its coded texture (1080 codes as 1088),
    // so coded padding never becomes packed height.
    bool packedAlpha = false;

    // What the publisher announced over the data channel. Zero means "not announced". These are
    // validated for internal consistency with the layout above, used as the decoder's initial size
    // hint, and never allowed to override the decoded frame's visible dimensions.
    int announcedPackedWidth = 0;
    int announcedPackedHeight = 0;
    int announcedDisplayWidth = 0;
    int announcedDisplayHeight = 0;

    // Optional hardware-decode allowlist (e.g. {"H264", "H265", "AV1"}). Empty probes live
    // hardware decoders before starting ViewerSession.
    std::vector<std::string> allowedVideoCodecs;
};

class ReceiverWorker {
  public:
    // Three textures: a frame is reused only after two further submissions, because SendTexture
    // returns before the copy has necessarily completed (see SpoutReceiverSender's note). Two would
    // be a race by construction.
    static constexpr int kRingSize = 3;
    // No offer and no frame by this point is a named failure, not a card that sits on "Connecting".
    static constexpr int kFirstFrameTimeoutMs = 8000;
    // No video for this long means the sender link is gone: retries start while the last frame is
    // still being held.
    static constexpr int kVideoSilenceMs = 2000;
    // When RTP is still arriving (e.g. waiting for a keyframe over high RTT / packet loss), allow
    // this long before tearing down the live WebRTC session.
    static constexpr int kVideoRecoverySilenceMs = 6000;
    // Then keep holding the last frame until this point, where a transparent frame is published.
    // Matches the browser source's visible fade on a dropped sender.
    static constexpr int kVideoHoldMs = 5000;
    // Initial interval between full-session reconnect attempts while stalled, backing off up to
    // kReconnectRetryMaxMs so a stalled sender is not hammered every 4 s with new UUIDs.
    static constexpr int kReconnectRetryMs = 4000;
    static constexpr int kReconnectRetryMaxMs = 15000;
    // 8 attempts with exponential backoff (4s, 8s, 15s x5) = ~87 s total retry window before the
    // card fails and the supervisor deactivates it with the attempt count.
    static constexpr int kReconnectAttempts = 8;

    [[nodiscard]] static constexpr int reconnectDelayMsForAttempt(int attemptNumber) {
        if (attemptNumber <= 1) {
            return kReconnectRetryMs;
        }
        const int shift = (attemptNumber - 1) > 4 ? 4 : (attemptNumber - 1);
        const int scaled = kReconnectRetryMs << shift;
        return scaled > kReconnectRetryMaxMs ? kReconnectRetryMaxMs : scaled;
    }

    ReceiverWorker();
    ~ReceiverWorker();

    ReceiverWorker(const ReceiverWorker &) = delete;
    ReceiverWorker &operator=(const ReceiverWorker &) = delete;

    // Creates the device (BGRA_SUPPORT | VIDEO_SUPPORT, hardware where available) and the ring. Safe
    // to call twice; the second call returns the existing result.
    bool initialize(std::string *error);
    void shutdown();

    void setAccessUnitSource(std::unique_ptr<WorkerAccessUnitSource> source);
    void setFrameSink(std::unique_ptr<WorkerFrameSink> sink);
    // Test-only seam: makes the decoder refuse the next N access units the way a full one does
    // (AVERROR(EAGAIN)), so the stats path that treats a held unit as in flight can be exercised
    // without a live decoder stall. Defaults to 0 - production never calls it.
    void refuseDecoderInputForTesting(int times);

    // Test-only seam: install a scripted decoder instead of building the hardware one, so a decoder
    // that emits more than one frame for one access unit is deterministic. The worker still unpacks
    // and publishes through its own ring and sink. Call after initialize(): the seam creates the
    // unpacker on the worker's device. Production never calls it. The two geometry arguments are
    // retained for existing callers but no longer gate prepareVideoPath(): a decoder that exists is
    // already prepared.
    void setDecoderForTesting(std::unique_ptr<VideoDecoder> decoder, int packedWidth,
                              int packedHeight);

    // The production sink, exposed so the integration test can drive the real SpoutDX path (open once,
    // reopen only on a resolution change, multi-frame publish) instead of only a stub.
    [[nodiscard]] static std::unique_ptr<WorkerFrameSink> makeSpoutFrameSink(ID3D11Device *device,
                                                                           std::string name);

    // The worker's video codec follows the SDP offer's negotiated codec, never a pre-picked default.
    [[nodiscard]] static VideoCodec videoCodecForViewerCodec(ViewerCodec codec);

    // Task 10b wiring. The worker owns the ViewerSession it builds from this port; the port itself
    // stays with the caller (receiver_main supplies makeVdoSignalingPort()), so this translation unit
    // never references the app's signalling library and the worker process stays Qt-free.
    void setSignalingPort(std::unique_ptr<ViewerSignalingPort> port);

    // Opens the real video path: viewer session, receive pipeline, decoder, unpacker and Spout sender
    // under `config.senderName`. False with `videoError()` naming what refused. Tests skip this and
    // drive access units through a stub sink instead.
    bool openVideoPath(const WorkerConfig &config, std::string *error);
    void closeVideoPath();
    bool videoPathOpen() const { return videoPathOpen_; }

    // ---- Task 10c: audio path ------------------------------------------------------------------
    // Injected seams. Without them openAudioPath() builds the real renderer; without setAudioSource()
    // nothing is decoded until attachAudioTrack() hands over a received track.
    void setAudioSource(std::unique_ptr<WorkerAudioSource> source);
    void setAudioOutput(std::unique_ptr<WorkerAudioOutput> output);

    // Test seams for the RTP audio queue: feed payloads through the same timestamp unwrapping and gap
    // detection production uses, then read exactly what pumpAudio() would hand the decoder. No live
    // track or socket is involved.
    void pushAudioRtpForTesting(std::uint32_t rtpTimestamp, const std::uint8_t *data,
                                std::size_t size);
    [[nodiscard]] std::vector<WorkerAudioPacket> drainAudioPacketsForTesting();

    // Installs rtc::OpusRtpDepacketizer on a received audio track and feeds the audio queue: RTP
    // timestamps are unwrapped into a monotonic media clock and a timestamp jump becomes `lost`
    // packets, so the decoder conceals the gap. A reconnect delivers a NEW track on the same worker,
    // so a different track replaces the queue instead of being ignored; the same track is idempotent
    // and returns false. The bool is the seam the reconnect test reads.
    bool attachAudioTrack(const std::shared_ptr<rtc::Track> &track);

    // Creates the per-card capture window (ReceiverAudioWindow: class SpoutPutReceiverAudio_<card>,
    // STA-owning message pump, WS_POPUP|WS_VISIBLE 1x1 at -32000,-32000) and opens the renderer (or
    // the injected output). False with audioError() naming what refused.
    bool openAudioPath(const WorkerConfig &config, std::string *error);
    void closeAudioPath();
    // One audio tick: test tone, or one queued packet decoded and submitted. In FEC/PLC order - the
    // lost packet is concealed, the packet after it is decoded with fec=true, never both for one gap.
    bool pumpAudio();
    [[nodiscard]] bool audioPathOpen() const { return audioPathOpen_; }
    [[nodiscard]] const std::string &audioError() const { return audioError_; }
    [[nodiscard]] void *audioWindowHandle() const;
    [[nodiscard]] std::uint64_t audioFramesSubmitted() const { return audioFramesSubmitted_; }
    [[nodiscard]] std::uint64_t audioFecDecodes() const { return audioFecDecodes_; }
    [[nodiscard]] std::uint64_t audioConcealedFrames() const { return audioConcealedFrames_; }

    bool start(const WorkerConfig &config, std::string *error);
    void stop();
    void setAudio(const std::string &deviceId, int volume, bool mute);
    void setBuffer(int bufferMs);
    // A live unpack-control change. The worker keeps these as atomics because the pump thread reads
    // them per frame while the stdin reader writes them; no restart, no lock on the frame path.
    void setUnpackParams(double splitFraction, bool limitedRange, double alphaGain,
                         double alphaLift);
    [[nodiscard]] double unpackSplitFraction() const { return unpackSplit_.load(); }
    [[nodiscard]] bool unpackLimitedRange() const { return unpackLimitedRange_.load(); }
    [[nodiscard]] double unpackAlphaGain() const { return unpackGain_.load(); }
    [[nodiscard]] double unpackAlphaLift() const { return unpackLift_.load(); }

    // Adopts the session's acknowledged packed-sbs-v1 layout whenever ViewerSession's monotonic
    // announcement revision changes: config().packedAlpha and the announced geometry come from
    // alphaMeta(), never from a hardcoded default. Called from pump(); a session that never
    // acknowledges leaves the layout at the card's declaration (opaque unless the operator declared
    // SBS), and an unacknowledged update never replaces the last applied one.
    void applyPackedAlphaAnnouncement();
    [[nodiscard]] bool packedAlphaApplied() const { return lastAppliedAlphaRevision_ != 0; }
    // True once an audio track has been attached from the session (or handed over directly).
    [[nodiscard]] bool audioTrackAttached() const;
    // The buffer actually in force: the live pipeline's value once a track arrived, otherwise the
    // configured one.
    [[nodiscard]] int effectiveBufferMs() const;
    [[nodiscard]] int recommendedPumpWaitMs(std::int64_t nowMs) const;

    // One loop tick, driven by receiver_main's pump thread and by the integration test directly.
    // Pulls at most one access unit, decodes it, unpacks it into the ring, publishes it, and enforces
    // the first-frame timeout. Returns true when it published a frame.
    bool pump(std::int64_t nowMs);

    // Decode -> crop -> unpack -> submit for one access unit. Public so the video path can be driven
    // without the pump loop; false with videoError() set when the frame did not reach the sink.
    bool deliverAccessUnit(const WorkerAccessUnit &unit);

    [[nodiscard]] WorkerState state() const { return state_; }
    [[nodiscard]] const std::string &stateDetail() const { return stateDetail_; }
    [[nodiscard]] std::string stateName() const;

    [[nodiscard]] ID3D11Device *device() const { return device_.Get(); }
    [[nodiscard]] bool multithreadProtected() const { return multithreadProtected_; }
    [[nodiscard]] int ringSize() const { return static_cast<int>(ring_.size()); }
    // How many further submissions must happen before one texture is used again.
    [[nodiscard]] int ringReuseDistance() const { return kRingSize; }
    [[nodiscard]] ID3D11Texture2D *ringTexture(int index) const;

    [[nodiscard]] int ringIndex() const { return ringIndex_; }
    [[nodiscard]] std::uint64_t framesSubmitted() const { return framesSubmitted_; }
    [[nodiscard]] std::uint64_t framesFetched() const { return framesFetched_; }
    [[nodiscard]] std::uint64_t framesUnpacked() const { return framesUnpacked_; }
    [[nodiscard]] std::uint64_t directSliceFrames() const { return directSliceFrames_; }
    [[nodiscard]] std::uint64_t stagedSliceFrames() const { return stagedSliceFrames_; }

    // The visible geometry the video path settled on, and the coded size the decoder actually
    // produced. They differ whenever the codec pads (HEVC 320x180 is coded 320x192 here), which is
    // exactly what the crop is for.
    [[nodiscard]] int packedWidth() const { return packedWidth_; }
    [[nodiscard]] int packedHeight() const { return packedHeight_; }
    [[nodiscard]] int displayWidth() const { return displayWidth_; }
    [[nodiscard]] int displayHeight() const { return displayHeight_; }
    [[nodiscard]] int codedWidth() const { return codedWidth_; }
    [[nodiscard]] int codedHeight() const { return codedHeight_; }
    [[nodiscard]] VideoCodec videoCodec() const;
    [[nodiscard]] const std::string &videoError() const { return videoError_; }
    [[nodiscard]] bool videoPathReady() const { return decoder_ != nullptr && unpackerReady_; }
    [[nodiscard]] bool packedAlpha() const { return config_.packedAlpha; }
    [[nodiscard]] ViewerSession *session() const { return session_.get(); }

    [[nodiscard]] const WorkerConfig &config() const { return config_; }
    [[nodiscard]] WorkerStats stats() const;

    // Why a publisher's announced geometry cannot be received, or an empty string when it can. It is
    // static and public because the same answer has to be reachable without decoding a frame: the
    // refusal is about the sender's configuration, and the failure detail is what the operator sees.
    //
    // Two separate checks: the layout (SBS is 2W x H, opaque is W x H) and the size against what the
    // codec's encoder can produce at all. H.264 tops out at 4096 per axis, so a 5120x1440 packed SBS
    // frame (a 2560x1440 source) cannot exist on the sending side - refusing it here names the real
    // problem instead of failing inside the decoder with an unattributed error.
    [[nodiscard]] static std::string geometryRefusal(VideoCodec codec, int packedWidth,
                                                     int packedHeight, int displayWidth,
                                                     int displayHeight, bool packedAlpha);

  private:
    void setState(WorkerState state, std::string detail);
    // Wires the session's track callbacks; extracted so a reconnect builds the same session the first
    // open did.
    void wireSessionCallbacks();
    // Stops the dead session and starts a fresh one through the existing signalling port. Keeps the
    // Spout sender and audio path alive; a new offer rebuilds the decode pipeline.
    bool restartVideoSession(std::string *error);
    // Called from pump() while Live: wipes the texture after kVideoHoldMs without a frame, then
    // retries restartVideoSession() every kReconnectRetryMs.
    void serviceVideoStall(std::int64_t nowMs);
    // Closes the stats window when a second has passed, so stats() reports a measured rate.
    void latchStatsWindow(std::int64_t nowMs);
    // Creates and initialises the decoder and unpacker on the worker device. The two sizes are the
    // decoder's initial pool hint only (zero = unknown); a decoder that already exists is kept. The
    // ring is sized per published frame in publishFrame().
    bool prepareVideoPath(int packedWidth, int packedHeight);
    // Copies the decoded picture into a plain 2D texture: the visible rectangle (crop origin
    // cropLeft/cropTop, size visibleWidth x visibleHeight) when the decoder's picture sits at an
    // offset, or the whole slice when the decoder texture cannot be viewed directly (no
    // D3D11_BIND_SHADER_RESOURCE). The unpacker pins a TEXTURE2DARRAY view to the decoded slice, so
    // the copy exists to apply the crop and the SRV bind, not to reach the right slice.
    bool stageDecodedSlice(const DecodedFrame &frame, int sourceX, int sourceY, int width, int height);
    bool publishFrame(const DecodedFrame &frame, std::int64_t ptsMicroseconds);
    int deliverAccessUnitFrames(const WorkerAccessUnit &unit);
    // Task 10c: one block through the decoder, then to the audio output, with the media time at the
    // end of that block for the renderer's drift trim.
    bool submitDecodedAudio(int frames, double mediaEndSeconds);
    bool submitToneBlock();
    // Drops the renderer, window and decoder. `dropAttachedSource` is false when openAudioPath()
    // restarts the path, because the RTP queue from the session is still the live feed.
    void closeAudioPathInternal(bool dropAttachedSource);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> ring_;
    bool multithreadProtected_ = false;
    int ringIndex_ = 0;

    mutable std::mutex trackMutex_;
    std::shared_ptr<WorkerAccessUnitSource> source_;
    std::unique_ptr<WorkerFrameSink> sink_;

    std::unique_ptr<ViewerSignalingPort> signaling_;
    // Shared so onVideoTrack/onAudioTrack callbacks on the signalling thread can lock a weak_ptr
    // instead of dereferencing `this->session_` concurrently with restartVideoSession()/closeVideoPath().
    std::shared_ptr<ViewerSession> session_;
    std::shared_ptr<bool> callbackAlive_ = std::make_shared<bool>(true);
    // Shared so a stale track callback can still lock it after the worker is gone; closeAndWait()
    // refuses it without dereferencing `this`.
    std::shared_ptr<TrackCallbackGate> callbackGate_ = std::make_shared<TrackCallbackGate>();
    // The active receive pipeline, kept so setBuffer() reaches it at runtime.
    std::shared_ptr<ReceiveMediaPipeline> pipeline_;
    std::unique_ptr<VideoDecoder> decoder_;
    // The backend makeDecoder actually picked; Auto only while no video path has opened, which is
    // what stats() reports as "unknown" rather than claiming a backend.
    DecoderBackend decoderBackend_ = DecoderBackend::Auto;
    std::unique_ptr<SbsUnpacker> unpacker_;
    // The unpack shader controls in force, read per frame by the pump thread.
    std::atomic<double> unpackSplit_{0.5};
    std::atomic<bool> unpackLimitedRange_{true};
    std::atomic<double> unpackGain_{1.0};
    std::atomic<double> unpackLift_{0.0};
    bool unpackerReady_ = false;
    bool videoPathOpen_ = false;
    // A plain 2D NV12/P010 copy of the decoded picture (or of its visible crop rectangle), used when
    // the decoder texture cannot be viewed directly or the picture sits at cropLeft/cropTop.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staged_;
    DXGI_FORMAT stagedFormat_ = DXGI_FORMAT_UNKNOWN;
    int stagedWidth_ = 0;
    int stagedHeight_ = 0;
    int preparedPackedWidth_ = 0;
    int preparedPackedHeight_ = 0;

    int packedWidth_ = 0;
    int packedHeight_ = 0;
    int displayWidth_ = 0;
    int displayHeight_ = 0;
    int codedWidth_ = 0;
    int codedHeight_ = 0;
    std::string videoError_;
    bool fatalVideoError_ = false;
    bool decodeErrorLogged_ = false;

    // Task 10c audio state. The output is created by openAudioPath() unless a test injected one; the
    // source is replaced by attachAudioTrack() unless a test injected one.
    std::shared_ptr<WorkerAudioSource> audioSource_;
    // Type-erased internal state of the RTP audio queue and its timestamp clock, both defined in
    // receiver_worker.cpp; the testing seams above are the only way to reach them.
    std::shared_ptr<void> audioQueue_;
    std::shared_ptr<void> rtpClock_;
    std::unique_ptr<WorkerAudioOutput> audioOutput_;
    std::unique_ptr<OpusDecoder> audioDecoder_;
    std::unique_ptr<ReceiverAudioWindow> audioWindow_;
    bool audioPathOpen_ = false;
    bool audioSourceAttached_ = false;
    // Identity of the track the live queue came from. Weak: a sender restart replaces the session's
    // audio track, and a stale raw pointer must not be compared once its owner is gone.
    std::weak_ptr<rtc::Track> audioTrack_;
    // The card's own "sender packs SBS" declaration, kept so a session restart (which drops the old
    // stream's announcement state) can restore the per-stream layout instead of carrying the dead
    // stream's geometry into the replacement (review t1 M1).
    bool cardSendsSbs_ = false;
    // Revision of the last ViewerSession announcement adopted into config(). A new session/stream
    // resets it; a same-session re-offer clears the acknowledged layout outright because the session
    // dropped the old peer's acknowledgement, while its monotonic revision keeps advancing so the
    // replacement peer's accepted announcement still differs from the reset value.
    std::uint64_t lastAppliedAlphaRevision_ = 0;
    // The next packet must also attempt in-band FEC recovery for the frame PLC just concealed. Atomic
    // because attachAudioTrack()/closeAudioPath() reset it from the session thread while pumpAudio()
    // reads it on the pump thread (review t1 L7). awaitingFecPtsUs_ is the media time of the gap.
    std::atomic<bool> awaitingFec_{false};
    std::atomic<std::int64_t> awaitingFecPtsUs_{0};
    std::int64_t tonePhaseFrames_ = 0;
    std::string audioError_;
    std::uint64_t audioFramesSubmitted_ = 0;
    std::uint64_t audioFecDecodes_ = 0;
    std::uint64_t audioConcealedFrames_ = 0;
    // Throttle for the card log's [Audio] line: the counters only mean something when compared per
    // time window, and a line per pump tick would bury the log.
    std::int64_t lastAudioLogMs_ = -1;

    WorkerState state_ = WorkerState::Idle;
    std::string stateDetail_;
    WorkerConfig config_;
    std::int64_t startedAtMs_ = -1;
    bool firstFrameSeen_ = false;
    // Stall/reconnect bookkeeping. lastVideoFrameMs_ is the last successfully published video frame.
    std::int64_t lastVideoFrameMs_ = -1;
    bool stallStarted_ = false;
    bool stallWiped_ = false;
    int reconnectAttempts_ = 0;
    std::int64_t nextReconnectAtMs_ = -1;
    // Cumulative in-process viewer reconnect attempts since start(); reconnectAttempts_ is only the
    // current consecutive-attempt budget and resets when video recovers.
    std::uint64_t viewerReconnectAttempts_ = 0;
    // Time spent inside decoder decode()/take() calls for the most recent access unit (ms), empty
    // until one has been processed.
    std::optional<double> lastDecodeMs_;
    std::uint64_t framesFetched_ = 0;
    std::uint64_t framesAccepted_ = 0;
    std::uint64_t framesSubmitted_ = 0;
    std::uint64_t framesUnpacked_ = 0;
    std::uint64_t directSliceFrames_ = 0;
    std::uint64_t stagedSliceFrames_ = 0;
    // One-second windows for the stats line: frames published and access-unit bytes seen since the
    // window opened, latched into the reported rate when it rolls over.
    int pendingRefusalsForTesting_ = 0;
    std::uint64_t statsWindowFrames_ = 0;
    std::uint64_t statsWindowBytes_ = 0;
    std::int64_t statsWindowStartMs_ = -1;
    double statsFps_ = 0.0;
    int statsBitrateKbps_ = 0;
    std::int64_t lastRttPollMs_ = -1;
    int lastLoggedRttMs_ = -1;
    int lastLoggedRecoveryMs_ = -1;
    std::optional<int> lastMeasuredRttMs_;
    std::int64_t lastNetStatsLogMs_ = -1;
    std::uint64_t lastLoggedRtxRestored_ = 0;
    std::uint64_t lastLoggedNacks_ = 0;
    std::uint64_t lastLoggedFramesLost_ = 0;
    std::uint64_t lastLoggedLateDrops_ = 0;
    std::uint64_t lastLoggedKeyframes_ = 0;
    std::uint64_t preKeyframeUnitsSkipped_ = 0;
};

}  // namespace versus::receiver

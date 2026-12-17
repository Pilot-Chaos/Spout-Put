#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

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

class ViewerSession;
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
    [[nodiscard]] virtual double levelRms() const = 0;
    virtual void close() = 0;
};

// The production output: AudioRenderer plus the 220 ms fade-then-stop close.
[[nodiscard]] std::unique_ptr<WorkerAudioOutput> makeRendererAudioOutput();

// One already-depacketized access unit: Annex B for H.264/H.265, one temporal unit of OBUs for AV1.
struct WorkerAccessUnit {
    std::vector<std::uint8_t> bytes;
    std::int64_t ptsMicroseconds = 0;
};

// The seam the video path pulls from: the receive pipeline in production, a fixture in the tests.
// False means "no frame yet", which is what the first-frame timeout is about - it is not an error.
class WorkerAccessUnitSource {
  public:
    virtual ~WorkerAccessUnitSource() = default;
    virtual bool next(WorkerAccessUnit &unit) = 0;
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
    [[nodiscard]] virtual bool cleared() const = 0;
};

enum class WorkerState {
    Idle,
    Starting,
    Live,
    Failed,
};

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
    bool testTone = false;
    // Names the capture window class SpoutPutReceiverAudio_<card>, so two workers of the same
    // executable are distinguishable in Streamlabs' Application Audio Capture list.
    int card = 0;

    // The codec the stream carries. The viewer session fills this from the offer; a test that feeds
    // access units directly sets it itself.
    VideoCodec codec = VideoCodec::H264;

    // True for the packed-sbs-v1 layout (colour left, mask right); false for an opaque stream that
    // arrives as plain W x H video. The worker enforces the confirmed wire layout rather than
    // trusting a peer's numbers:
    //   SBS on:  packed = 2W x H, display = W x H
    //   SBS off: packed = W x H,  display = W x H
    // The packed frame is the coded texture cropped to its visible height (1080 codes as 1088), so
    // coded padding never becomes packed height.
    bool packedAlpha = true;

    // What the publisher announced over the data channel. Zero means "derive it from the decoded
    // frame". These are validated against the layout above and refused by name when they disagree.
    int announcedPackedWidth = 0;
    int announcedPackedHeight = 0;
    int announcedDisplayWidth = 0;
    int announcedDisplayHeight = 0;
};

class ReceiverWorker {
  public:
    // Three textures: a frame is reused only after two further submissions, because SendTexture
    // returns before the copy has necessarily completed (see SpoutReceiverSender's note). Two would
    // be a race by construction.
    static constexpr int kRingSize = 3;
    // No offer and no frame by this point is a named failure, not a card that sits on "Connecting".
    static constexpr int kFirstFrameTimeoutMs = 8000;

    ReceiverWorker();
    ~ReceiverWorker();

    ReceiverWorker(const ReceiverWorker &) = delete;
    ReceiverWorker &operator=(const ReceiverWorker &) = delete;

    // Creates the device (BGRA_SUPPORT, hardware where available) and the ring. Safe to call twice;
    // the second call returns the existing result.
    bool initialize(std::string *error);
    void shutdown();

    void setAccessUnitSource(std::unique_ptr<WorkerAccessUnitSource> source);
    void setFrameSink(std::unique_ptr<WorkerFrameSink> sink);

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

    // Installs rtc::OpusRtpDepacketizer on a received audio track and feeds the audio queue: RTP
    // timestamps are unwrapped into a monotonic media clock and a timestamp jump becomes `lost`
    // packets, so the decoder conceals the gap. ViewerSession does not surface an audio track yet
    // (t102 owns that), so production calls this from Task 10d; the injected source is what the
    // integration test drives today.
    void attachAudioTrack(rtc::Track &track);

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

    // The visible geometry the video path settled on, and the coded size the decoder actually
    // produced. They differ whenever the codec pads (HEVC 320x180 is coded 320x192 here), which is
    // exactly what the crop is for.
    [[nodiscard]] int packedWidth() const { return packedWidth_; }
    [[nodiscard]] int packedHeight() const { return packedHeight_; }
    [[nodiscard]] int displayWidth() const { return displayWidth_; }
    [[nodiscard]] int displayHeight() const { return displayHeight_; }
    [[nodiscard]] int codedWidth() const { return codedWidth_; }
    [[nodiscard]] int codedHeight() const { return codedHeight_; }
    [[nodiscard]] VideoCodec videoCodec() const { return config_.codec; }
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
    // Creates the decoder and unpacker on the worker device, and sizes the ring for `packed`/`display`.
    bool prepareVideoPath(int packedWidth, int packedHeight);
    // Copies the decoded array slice into a plain 2D frame the unpacker can read, because
    // SbsUnpacker::unpack builds a TEXTURE2D view and would otherwise sample slice 0 of the decoder's
    // array texture (the decoded frame lives at `arraySlice`, measured 19 for H.264 here).
    bool stageDecodedSlice(const DecodedFrame &frame);
    bool publishFrame(const DecodedFrame &frame, std::int64_t ptsMicroseconds);
    // Task 10c: one packet through the decoder, then to the audio output.
    bool submitDecodedAudio(int frames);
    bool submitToneBlock();

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> ring_;
    bool multithreadProtected_ = false;
    int ringIndex_ = 0;

    std::unique_ptr<WorkerAccessUnitSource> source_;
    std::unique_ptr<WorkerFrameSink> sink_;

    std::unique_ptr<ViewerSignalingPort> signaling_;
    std::unique_ptr<ViewerSession> session_;
    std::unique_ptr<VideoDecoder> decoder_;
    std::unique_ptr<SbsUnpacker> unpacker_;
    bool unpackerReady_ = false;
    bool videoPathOpen_ = false;
    // A plain 2D NV12/P010 copy of the decoded slice: the unpacker reads one texture, and the decoder
    // hands out an array element.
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

    // Task 10c audio state. The output is created by openAudioPath() unless a test injected one; the
    // source is replaced by attachAudioTrack() unless a test injected one.
    std::unique_ptr<WorkerAudioSource> audioSource_;
    std::unique_ptr<WorkerAudioOutput> audioOutput_;
    std::unique_ptr<OpusDecoder> audioDecoder_;
    std::unique_ptr<ReceiverAudioWindow> audioWindow_;
    bool audioPathOpen_ = false;
    bool audioSourceAttached_ = false;
    // The next packet must also attempt in-band FEC recovery for the frame PLC just concealed.
    bool awaitingFec_ = false;
    std::int64_t tonePhaseFrames_ = 0;
    std::string audioError_;
    std::uint64_t audioFramesSubmitted_ = 0;
    std::uint64_t audioFecDecodes_ = 0;
    std::uint64_t audioConcealedFrames_ = 0;

    WorkerState state_ = WorkerState::Idle;
    std::string stateDetail_;
    WorkerConfig config_;
    std::int64_t startedAtMs_ = -1;
    bool firstFrameSeen_ = false;
    std::uint64_t framesFetched_ = 0;
    std::uint64_t framesSubmitted_ = 0;
    std::uint64_t framesUnpacked_ = 0;
};

}  // namespace versus::receiver
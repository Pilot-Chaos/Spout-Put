#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <future>
#include <functional>
#include <limits>
#include <mutex>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "versus/signaling/vdo_signaling.h"
#include "versus/app/alpha_frame_pairer.h"
#include "versus/app/dual_stream_policy.h"
#include "versus/app/peer_operation_executor.h"
#include "versus/webrtc/webrtc_client.h"
#include "versus/video/camera_capture.h"
#include "versus/video/gpu_alpha_packer.h"
#include "versus/video/pipeline_diag.h"
#include "versus/video/spout_capture.h"
#include "versus/video/video_encoder.h"
#include "versus/video/window_capture.h"
#include "versus/audio/opus_encoder.h"
#include "versus/audio/pcm_encoder.h"
#include "versus/audio/window_audio_capture_core.h"
#include "versus/audio/audio_format_converter.h"
#include "versus/audio/sample_clock.h"
#include "versus/output/output_session.h"

namespace versus::app {

enum class AudioSourceMode {
    SelectedWindow,
    DefaultOutput,
    CommunicationsOutput,
    DefaultMicrophone,
    None
};

enum class VideoSourceMode {
    Window,
    Spout,
    Camera
};

struct StreamMetrics {
    double videoBitrateKbps = 0.0;
    double audioBitrateKbps = 0.0;
    double frameRate = 0.0;
    double droppedFrameRate = 0.0;
    int width = 0;
    int height = 0;
    std::string codec;
    std::string encoder;
    int peerCount = 0;
    int hqPeerCount = 0;
    int lqPeerCount = 0;
    int activeVideoPeers = 0;
    int activeAudioPeers = 0;
    uint64_t videoFramesCaptured = 0;
    uint64_t videoFramesSent = 0;
    uint64_t videoFramesDropped = 0;
    // The share of videoFramesDropped discarded because a scheduled output slot
    // had already expired when the send path reached it, rather than because a
    // newer capture replaced an unencoded one. Kept separate so a contended send
    // path stays distinguishable from an encode pipeline that cannot keep up.
    // This counts discarded SCHEDULED SLOTS, not distinct captures: a static or
    // paused source has its cached frame replayed at full cadence, so repeated
    // stall episodes can push this above videoFramesCaptured. Read it as a count
    // of send-path contention events, not as a fraction of captured frames.
    uint64_t videoFramesDroppedExpiredSlot = 0;
    // Absent when no peer reports a usable round-trip time. A zero is reported as
    // absent rather than as a sub-millisecond path; see
    // versus/webrtc/round_trip_time_policy.h for why the source cannot tell those
    // two cases apart.
    std::optional<int> roundTripTimeMs;
    uint64_t audioPacketsSent = 0;
    uint64_t audioBytesSent = 0;
    uint64_t videoEncodeFailures = 0;
    uint64_t videoEncodeTimeouts = 0;
    uint64_t videoEncodeHardFailures = 0;
    uint64_t videoSendFailures = 0;
    uint64_t alphaPacketsSent = 0;
    uint64_t alphaEncodeFailures = 0;
    uint64_t alphaEncodeTimeouts = 0;
    uint64_t alphaFramesQueued = 0;
    uint64_t alphaFramesDropped = 0;
    uint64_t alphaSendFailures = 0;
    uint64_t audioSendFailures = 0;
    // Send pacing, as two deliberately different numbers. sendPacingEnabled is
    // the REQUEST -- what the operator asked for -- and it survives a transport
    // that cannot pace. sendPacingActive is the EFFECT: true only when at least
    // one peer's current transport really carries an enabled pacer. On a VP9
    // session they are true and false respectively, which is the honest reading:
    // VP9 has no packetizer chain to pace and installs nothing.
    bool sendPacingEnabled = false;
    bool sendPacingActive = false;
    // The rate a pacer is actually running at, in kbps, read from the pacers
    // themselves -- not the rate the app configured, which is what
    // videoBitrateKbps above reflects. A pacer built from the configured rate but
    // never handed it would leave this at the floor while the configured figure
    // looked right, which is the one failure a reader cannot spot otherwise. It is
    // the largest rate among the live pacing peers, and 0 when nothing is paced.
    int sendPacingKbps = 0;
    // The latency bound the pacers are actually running at, in milliseconds of
    // their rate, read from the pacers themselves. The largest bound in effect
    // among the live pacing peers, and 0 when nothing is paced. Like the rate
    // above this is the applied figure and not the stored setting, so it is what
    // says whether the operator's queue-bound change reached the pacers at all.
    int pacerMaxQueueMs = 0;
    // Queue depth at the moment of this snapshot, summed over the peers that
    // currently have a pacer. Depth, not a cumulative total.
    uint64_t pacerQueuedBytes = 0;
    // Cumulative for the life of one pacer, and a pacer belongs to one transport
    // generation, so these reset on every peer renegotiation: read them as "since
    // the last rebuild", not as session totals. They are a sum over the peers
    // that are live at the moment of the snapshot, so they also fall when a peer
    // leaves rather than only when one renegotiates.
    uint64_t pacerOverflowPackets = 0;
    // Failed send ATTEMPTS the pacers observed, summed. This is not
    // videoSendFailures above and the two are not expected to agree: one attempt
    // is one packet handed to a transport whose send threw, the pacer can count
    // several per outgoing call, and its drain counts one with no outgoing call at
    // all. See send_pacer.h.
    uint64_t pacerSendFailures = 0;
};

struct ConnectionHealth {
    std::string iceMode;
    std::string candidatePath;
    int resolvedIceServers = 0;
    int peerCount = 0;
    int hqPeerCount = 0;
    int lqPeerCount = 0;
    int activeVideoPeers = 0;
    int activeAudioPeers = 0;
    std::string codec;
    std::string encoder;
    std::string requestedEncoder;
    std::string encoderCategory;
    std::string encoderFallbackReason;
    bool zeroCopyActive = false;
    double videoBitrateKbps = 0.0;
    double audioBitrateKbps = 0.0;
    double frameRate = 0.0;
    double droppedFrameRate = 0.0;
    int width = 0;
    int height = 0;
    uint64_t videoFramesCaptured = 0;
    uint64_t videoFramesSent = 0;
    uint64_t videoFramesDropped = 0;
    uint64_t videoFramesDroppedExpiredSlot = 0;
    std::optional<int> roundTripTimeMs;
    uint64_t videoEncodeFailures = 0;
    uint64_t videoEncodeTimeouts = 0;
    uint64_t videoEncodeHardFailures = 0;
    uint64_t videoSendFailures = 0;
    uint64_t alphaPacketsSent = 0;
    uint64_t alphaEncodeFailures = 0;
    uint64_t alphaEncodeTimeouts = 0;
    uint64_t alphaFramesQueued = 0;
    uint64_t alphaFramesDropped = 0;
    uint64_t alphaSendFailures = 0;
    uint64_t audioSendFailures = 0;
    // Same numbers and the same distinctions as StreamMetrics above: the request,
    // the effect, the rate and the latency bound the pacers are really running at,
    // then the pacing queue's depth and its counters.
    bool sendPacingEnabled = false;
    bool sendPacingActive = false;
    int sendPacingKbps = 0;
    int pacerMaxQueueMs = 0;
    uint64_t pacerQueuedBytes = 0;
    uint64_t pacerOverflowPackets = 0;
    uint64_t pacerSendFailures = 0;
    double systemCpuPercent = -1.0;
    double systemMemoryPercent = -1.0;
    uint64_t systemMemoryUsedBytes = 0;
    uint64_t systemMemoryTotalBytes = 0;
    std::string lastPeerDisconnectReason;
};

struct SourceHealth {
    VideoSourceMode mode = VideoSourceMode::Window;
    std::string sourceId;
    bool hasFrame = false;
    bool bgra = false;
    int width = 0;
    int height = 0;
    uint64_t sampledFrames = 0;
    uint64_t resizeCount = 0;
    double transparentRatio = 0.0;
    double translucentRatio = 0.0;
    double opaqueRatio = 0.0;
    double greenRatio = 0.0;
    double colorContentRatio = 0.0;
    bool alphaDetected = false;
    bool greenBackgroundLikely = false;
    bool largeSource = false;
    bool windowMinimized = false;
};

struct StartOptions {
    output::Config output;
    std::string room;
    std::string password;
    std::string label;
    std::string streamId;
    std::string server = "wss://wss.vdo.ninja:443";
    std::string salt = "vdo.ninja";
    int maxViewers = 10;
    bool roomModeLqEnabled = true;
    bool remoteControlEnabled = false;
    std::string remoteControlToken;
    webrtc::IceMode iceMode = webrtc::IceMode::All;
    bool autoCodecFallback = true;
};

// Pure hardware-codec fallback ladder for rejected SDP video offers:
// AV1 -> HEVC -> H.264 (respecting H.264's 4096 px axis limit).
// VP9 and VP8 are legacy formats and are never part of the fallback path.
[[nodiscard]] std::optional<video::VideoCodec> nextFallbackCodec(
    video::VideoCodec current,
    int packedWidth,
    int packedHeight,
    bool hevcAvailable);

// Base classes are constructed before any data member, which is the whole point of this one: Media
// Foundation and COM have to be up before a capture or encoder member asks them for a device. Several
// subsystems (camera capture, the encoder, the hardware probe) start and stop them per object; when the
// process has already run one of those cycles, a later object's start raced a torn-down loader and the
// second VersusApp instance faulted inside a member constructor (ReceiverDiagnostics D1). One pair per
// process, never one per instance, is what makes repeated construction safe.
struct ProcessMediaRuntime {
    ProcessMediaRuntime();
    // Intentionally does nothing: the process owns the runtime until the loader tears it down. A
    // destructor that shut Media Foundation down per instance is the defect this base exists to remove.
    ~ProcessMediaRuntime() = default;
};

class VersusApp : public ProcessMediaRuntime {
  public:
    using RuntimeEventCallback = std::function<void(const std::string &, bool fatal)>;

    explicit VersusApp(std::size_t peerOperationMaxQueued = 1024);
    ~VersusApp();

    bool initialize();
    void shutdown();

    std::vector<versus::video::WindowInfo> listWindows();
    std::vector<versus::video::WindowInfo> listSpoutSenders();
    std::vector<versus::video::WindowInfo> listCameras();
    std::vector<versus::audio::AudioDeviceInfo> listAudioInputDevices();
    std::string lastCaptureError() const;
    bool startCapture(const std::string &windowId);
    bool startCapture(VideoSourceMode mode, const std::string &sourceId);
    void stopCapture();
    void setSelectedWindow(const std::string &windowId);
    void setVideoSourceMode(VideoSourceMode mode);

    bool goLive(const StartOptions &options);
    void stopLive();

    // Turn send pacing on/off for the session. Stored first so it survives this
    // call; existing peers are told and later peers inherit it. The rate derives
    // from the video config and is re-pushed when that is committed with a new
    // bitrate. Enabling is not a promise: a VP9 transport installs nothing, so
    // sendPacingEnabled() may be true while sendPacingActive() is false.
    void setSendPacingEnabled(bool enabled);
    // The stored request, not the effective state. See setSendPacingEnabled.
    bool sendPacingEnabled() const;
    // Added latency bound in ms for this and later peers. The default smooths
    // jitter under ~50 ms and releases larger packets unpaced. Non-positive
    // restores the default; applies to live pacers immediately.
    void setSendPacingMaxQueueMs(int queueMs);
    // The stored bound in milliseconds. This is the setting, not proof of what the
    // live pacers are running at; the diagnostics report the effective figure.
    int sendPacingMaxQueueMs() const;

    // Optional packed-mask shoulder clamp (remaps [0, 188] -> [0, 255] on the
    // SBS alpha mask half to counteract Unity/Warudo SrcAlpha OneMinusSrcAlpha
    // destination-alpha erosion when translucent particles pass in front of
    // opaque geometry). Takes effect live on the next packed frame.
    void setPackedAlphaShoulderClampEnabled(bool enabled);
    bool packedAlphaShoulderClampEnabled() const;

    void setVideoConfig(const versus::video::EncoderConfig &config);
    void setCameraCaptureConfig(int width, int height, int fps);
    void setAudioSourceMode(AudioSourceMode mode);
    void setIncludeMicrophone(bool enabled);
    void setMicrophoneMuted(bool muted);
    // Mute only the primary (game/app) audio before it is mixed with the mic.
    void setPrimaryAudioMuted(bool muted);
    void setMicrophoneDeviceId(const std::string &deviceId);
    void setAudioMixConfig(float primaryGain, float additionalGain, bool limiterEnabled);
    // Apply a new video bitrate to the running encoder. The in-process Media
    // Foundation encoder takes it live; the external FFmpeg child has no bitrate
    // control and leaves the value unchanged.
    bool setRuntimeVideoBitrate(int kbps);
    // Configure the next capture session. Remote overrides never replace this baseline.
    bool setAudioEncodingConfig(int bitrateKbps, int channels, bool pcm = false, bool red = false);
    std::string getVideoEncoderName() const;
    std::string getRequestedVideoEncoderMode() const;
    std::string getVideoEncoderCategory() const;
    std::string getVideoEncoderFallbackReason() const;
    std::string getVideoCodecName() const;
    bool isHardwareVideoEncoder() const;
    float getAudioLevelRms() const;
    float getAudioPeak() const;
    float getPrimaryAudioLevelRms() const;
    float getPrimaryAudioPeak() const;
    float getAdditionalAudioLevelRms() const;
    float getAdditionalAudioPeak() const;
    StreamMetrics getStreamMetrics() const;
    ConnectionHealth getConnectionHealth() const;
    SourceHealth getSourceHealth() const;
    std::shared_ptr<const versus::video::CapturedFrame> getPublisherPreviewFrame();
    // The receiver supervisor hands its receive[] array in here. Without a provider the report
    // carries an empty array rather than omitting the key, so a consumer can test one shape.
    using ReceiverDiagnosticsProvider = std::function<nlohmann::json()>;
    void setReceiverDiagnosticsProvider(ReceiverDiagnosticsProvider provider);

    std::string buildDiagnosticsJson() const;
    bool writeDiagnosticsJson(const std::string &path) const;
    int refreshPeerTransportsForLocalControl();

    bool isLive() const { return live_; }

    std::string getShareLink() const;
    output::Status getOutputStatus() const;
    bool isExternalOutput() const { return static_cast<bool>(externalOutput_.load()); }
    void onRuntimeEvent(RuntimeEventCallback cb);

  private:
    friend class VersusAppTestAccess;

    // Read by buildDiagnosticsJson() from whichever thread is answering a diagnostics or issue_report
    // request, written by whoever installs the supervisor provider. The mutex is what makes a
    // post-startup install safe instead of a data race on a std::function.
    mutable std::mutex receiverDiagnosticsProviderMutex_;
    ReceiverDiagnosticsProvider receiverDiagnosticsProvider_;
    // The pacing fields of a newly built PeerConfig: the stored request and the
    // rate derived from the encoder configuration the transport will run. Kept as
    // one function so the one place that decides a fresh transport's pacing is
    // also reachable without a live signaling session.
    void applySendPacingToPeerConfig(webrtc::PeerConfig &config,
                                     const video::EncoderConfig &encoderConfig) const;
    // Whether a transport reserves an audio section: only when a local audio
    // source is configured. A viewer of a silent publisher otherwise lists an
    // audio track that never carries a packet. Every path that decides the audio
    // section reads this one answer, and it is a function so it is reachable
    // without a live signaling session.
    bool advertisesAudioSection() const;
    // The initial media sections of a new peer's PeerConfig. Video always
    // reserves its section so VDO.Ninja room/slot mode can attach the stream
    // without a second negotiation; audio follows advertisesAudioSection().
    void applyInitialMediaSectionsToPeerConfig(webrtc::PeerConfig &config) const;
    // Tell every peer that already has a client the stored request and the rate
    // `encoderConfig` implies. The app's only call into
    // WebRtcClient::setSendPacingEnabled: the toggle and every later
    // encoder-configuration commit come through here, so the rate they push
    // cannot drift apart. Never called with videoSendMutex_ held.
    void pushSendPacingToPeers(const video::EncoderConfig &encoderConfig);
    // Re-push the rate the committed video configuration implies, leaving the
    // stored request alone. A no-op while pacing is off, because then there is
    // no pacer to rate-limit and the next enable derives the rate afresh.
    void reapplySendPacingRate();
    struct PeerSession;
    struct PendingDuplicateOfferRecheck;
    enum class DuplicateOfferRecheckDisposition;
    using PeerCallbackOperation =
        std::function<void(const std::shared_ptr<PeerSession> &, uint64_t)>;
    struct PeerCounts {
        int total = 0;
        int hq = 0;
        int lq = 0;
        int activeVideo = 0;
        int activeAudio = 0;
        int roomGuests = 0;
        int roomScenes = 0;
        int roomNonGuestViewers = 0;
    };
    struct RoomQualityWarningTicket {
        bool pending = false;
        versus::video::VideoCodec codec = versus::video::VideoCodec::H264;
        uint64_t generation = 0;
    };
    struct DiagnosticsPeerSnapshot {
        std::shared_ptr<PeerSession> peer;
        std::string uuid;
        std::string session;
        std::string streamId;
        std::string candidateType;
        int64_t createdAtMs = 0;
        StreamTier assignedTier = StreamTier::None;
        bool activeVideo = false;
        bool activeAudio = false;
    };
    struct RoomQualityDiagnosticsSnapshot {
        uint64_t generation = 0;
        RoomQualityDecision decision;
        std::string activeRoom;
        versus::video::VideoCodec codec = versus::video::VideoCodec::H264;
        PeerCounts counts;
        std::vector<DiagnosticsPeerSnapshot> peers;
    };
    struct VideoStateSnapshot {
        versus::video::EncoderConfig config;
        int hqWidth = 0;
        int hqHeight = 0;
        std::string encoderName;
        std::string requestedEncoderMode;
        std::string encoderCategory;
        std::string encoderFallbackReason;
        bool zeroCopyActive = false;
        std::string codecName;
        std::string encoderInputFormat;
        bool hardwareEncoder = false;
        bool lqEncoderInitialized = false;
        std::string lqEncoderName;
    };
    struct LifecycleStateSnapshot {
        StartOptions startOptions;
        std::string streamId;
        std::string room;
        std::string password;
        std::string salt;
        std::string remoteControlToken;
        std::string selectedWindowId;
        VideoSourceMode videoSourceMode = VideoSourceMode::Window;
        AudioSourceMode audioSourceMode = AudioSourceMode::SelectedWindow;
        bool includeMicrophone = false;
        std::string microphoneDeviceId;
        std::string activeMicrophoneSourceName;
    };
    struct PendingRemoteCandidate {
        std::string uuid;
        std::string session;
        std::string candidate;
        std::string mid;
        int mlineIndex = 0;
        int64_t queuedAtMs = 0;
        uint64_t offerGeneration = 0;
        uint64_t transportGeneration = 0;
    };
    void setupCallbacks();
    void startAudioCapture(uint32_t selectedWindowProcessId);
    void handlePrimaryAudioChunk(versus::audio::StreamChunk &&chunk);
    void handleAdditionalAudioChunk(versus::audio::StreamChunk &&chunk);
    void mixAdditionalAudioInto(std::vector<float> &samples, uint32_t sampleRate, uint32_t channels);
    void applyAudioGain(std::vector<float> &samples, float gain) const;
    void applyAudioLimiter(std::vector<float> &samples) const;
    void updateAudioLevelMeters(const std::vector<float> &samples,
                                std::atomic<float> &rmsTarget,
                                std::atomic<float> &peakTarget);
    void encodeNormalizedAudio(std::vector<float> &normalizedSamples, int64_t captureTime100ns = 0);
    StreamMetrics buildStreamMetricsSnapshot(
        bool updateRecentWindow,
        const PeerCounts *peerCountsOverride = nullptr) const;
    void resetSourceHealth(VideoSourceMode mode, const std::string &sourceId);
    void updateSourceHealthFromFrame(const versus::video::CapturedFrame &frame);
    void resetMetricsWindow(int64_t nowMs);
    void populateSystemResourceUsage(ConnectionHealth &health) const;
    void setupSignalingCallbacks();
    void installPeerOperationCallbacks(const std::shared_ptr<PeerSession> &peer);
    bool enqueuePeerCallbackOperation(const std::shared_ptr<PeerSession> &peer,
                                      uint64_t clientTransportGeneration,
                                      const char *kind,
                                      GenerationTaggedPeerOperationExecutor::Priority priority,
                                      GenerationTaggedPeerOperationExecutor::Criticality criticality,
                                      std::string coalesceKey,
                                      PeerCallbackOperation operation);
    void handlePeerConnectionState(const std::shared_ptr<PeerSession> &peer,
                                   webrtc::ConnectionState state,
                                   uint64_t clientTransportGeneration);
    void handlePeerDataChannelState(const std::shared_ptr<PeerSession> &peer,
                                    bool open,
                                    uint64_t clientTransportGeneration);
    void startSignalingRecovery();
    void stopSignalingRecoveryThread();
    void startVideoMaintenanceThread();
    void stopVideoMaintenanceThread();
    void startEncodeThread();
    void stopEncodeThread();
    void startAlphaEncodeThread();
    void stopAlphaEncodeThread();
    void clearAlphaEncodeQueues();
    AlphaFrameAdmission queueAlphaEncodeFrame(int width,
                                              int height,
                                              int64_t timestamp,
                                              std::vector<uint8_t> gray);
    void queueAlphaEncoderReconfigure(versus::video::EncoderConfig config);
    bool takeNextAlphaPacket(ExactAlphaFramePacket &packet);
    void reservePeerAlphaAdmissionCutoff(const std::shared_ptr<PeerSession> &peer);
    void refreshPeerTrackObservations(bool observeVideo, bool observeAudio) const;
    bool hasAnyActiveVideoTrack() const;
    bool hasAnyActiveAudioTrack() const;
    void sendAudioPacketToPeers(const versus::webrtc::EncodedAudioPacket &packet);
    bool applyRuntimeVideoControl(int bitrateKbps,
                                  int &width,
                                  int &height,
                                  int fps,
                                  bool vdoScaleResolutionRequest = false,
                                  bool vdoScaleResolutionCover = false);
    bool applyRuntimeAudioControl(int bitrateKbps);
    void handlePeerDataMessage(const std::shared_ptr<PeerSession> &peer, const std::string &message);
    bool tryHandlePeerSignalMessage(const std::shared_ptr<PeerSession> &peer, const std::string &message);
    void sendPeerDataInfo(const std::shared_ptr<PeerSession> &peer, bool includeMiniStats);
    void sendPeerRemoteStats(const std::shared_ptr<PeerSession> &peer);
    void sendPeerAudioOptions(const std::shared_ptr<PeerSession> &peer);
    void sendPeerVideoOptions(const std::shared_ptr<PeerSession> &peer);
    void sendPeerMediaDevices(const std::shared_ptr<PeerSession> &peer);
    void sendPeerConnectionMap(const std::shared_ptr<PeerSession> &requestingPeer,
                               const nlohmann::json &request,
                               bool authorized);
    void sendPeerMediaDeviceChange(const std::shared_ptr<PeerSession> &peer,
                                   const char *kind,
                                   bool ok,
                                   const std::string &deviceId,
                                   const std::string &error);
    bool handleDuplicatePeerOfferRequest(const std::shared_ptr<PeerSession> &peer,
                                         const char *reason);
    bool startDuplicateOfferRecheckScheduler();
    void stopDuplicateOfferRecheckScheduler();
    void resetDuplicateOfferRecheckSchedulerForLive();
    void cancelDuplicateOfferRechecks(bool disableAdmission, const char *reason);
    void cancelDuplicateOfferRecheck(const std::shared_ptr<PeerSession> &peer,
                                     const char *reason);
    bool scheduleDuplicateOfferRecheck(const std::shared_ptr<PeerSession> &peer,
                                       const char *reason);
    void duplicateOfferRecheckSchedulerLoop();
    void runDuplicateOfferRecheck(const PendingDuplicateOfferRecheck &job);
    void completeDuplicateOfferRecheck(
        const PendingDuplicateOfferRecheck &job,
        DuplicateOfferRecheckDisposition disposition,
        const char *detail);
    void cancelDuplicateOfferRecheckJob(
        const PendingDuplicateOfferRecheck &job,
        DuplicateOfferRecheckDisposition disposition,
        const char *detail);
    void handleDuplicateOfferRecheckExecutorCompletion(
        const PendingDuplicateOfferRecheck &job,
        GenerationTaggedPeerOperationExecutor::CompletionDisposition disposition);
    bool dispatchPeerOfferToSignaling(
        const std::shared_ptr<PeerSession> &peer,
        const signaling::SignalOffer &offer,
        uint64_t offerGeneration,
        uint64_t transportGeneration,
        const std::string &reason);
    bool dispatchPeerCandidateToSignaling(
        const std::shared_ptr<PeerSession> &peer,
        const signaling::SignalCandidate &candidate,
        bool relayCandidate);
    bool sendPeerOffer(const std::shared_ptr<PeerSession> &peer, const char *reason, bool rebuildPeerConnection = false);
    void runQueuedPeerTransition(const std::shared_ptr<PeerSession> &peer, const char *trigger);
    void applyPeerAnswer(const std::shared_ptr<PeerSession> &peer,
                         const std::string &sdp,
                         const char *source,
                         const std::string &expectedWireSession = {});
    int renegotiatePeersForH264CodecFallback(const char *reason);
    bool fallbackCodecAfterRejectedVideoAnswer(const std::shared_ptr<PeerSession> &peer, const char *source);
    void applyPeerMediaPlan(const std::shared_ptr<PeerSession> &peer, const char *reason);
    RoomQualityDecision syncRoomQualityDecision();
    RoomQualityDecision commitRoomQualityDecisionLocked(
        const std::string &activeRoom,
        bool requested,
        bool *enteredCodecUnavailable = nullptr,
        uint64_t *committedGeneration = nullptr);
    RoomQualityDecision updateRoomQualityDecisionForCodecLocked(
        bool *enteredCodecUnavailable = nullptr,
        uint64_t *committedGeneration = nullptr);
    RoomQualityDecision roomQualityDecisionSnapshot() const;
    bool lqRoutingAllowedLocked(const RoomQualityDecision &decision) const;
    StreamTier roomQualityPeerTierLocked(
        const std::shared_ptr<PeerSession> &peer,
        const RoomQualityDecision &decision,
        bool lqRoutingAllowed) const;
    void refreshRoomQualityPeerTiersLocked(const RoomQualityDecision &decision);
    void emitRoomQualityCodecUnavailable(const RoomQualityWarningTicket &ticket);
    RoomQualityWarningTicket transitionRoomQualityLifecycle(
        const StartOptions *activationOptions,
        const std::string &sessionSalt);
    void applyPeerInitState(const std::shared_ptr<PeerSession> &peer,
                            bool roleValid,
                            PeerRole role,
                            bool videoEnabled,
                            bool audioEnabled);
    bool applyPeerInitFallbackIfPending(const std::shared_ptr<PeerSession> &peer,
                                        bool videoEnabled,
                                        bool audioEnabled);
    void pruneTimedOutPeerInits(int64_t nowMs);
    bool ensureLqEncoderInitializedLocked();
    void shutdownLqEncoderLocked();
    bool isControlMessageAuthorized(const std::shared_ptr<PeerSession> &peer, const std::string &token) const;
    bool encodeAndSendVideoFrame(
        const versus::video::CapturedFrame &frame,
        bool forceKeyframe,
        int64_t outputTimestamp = std::numeric_limits<int64_t>::min(),
        versus::diag::FramePhases *phases = nullptr);
    bool adaptHqEncoderToFrameLocked(const versus::video::CapturedFrame &frame, int64_t nowMs);
    int activeCameraFpsCapLocked() const;
    versus::video::EncoderConfig primaryEncoderConfigForActiveSource(
        const versus::video::EncoderConfig &config) const;
    bool packAlphaFrameForHq(const versus::video::CapturedFrame &frame);
    bool prepareOpaqueTextureFrameForHq(const versus::video::CapturedFrame &frame,
                                        int dstWidth,
                                        int dstHeight,
                                        ID3D11Texture2D *&surfaceOut,
                                        bool &handoffOut);
    std::shared_ptr<const versus::video::CapturedFrame> getCachedVideoFrame();
    std::string makePeerKey(const std::string &uuid, const std::string &session) const;
    std::shared_ptr<PeerSession> findPeerSessionForSignalLocked(const std::string &uuid,
                                                                const std::string &session) const;
    // Count only peers that still hold or are actively rebuilding a transport. Terminally retired
    // peers kept for the recovery grace period must not consume max_viewers slots.
    bool hasViewerCapacityLocked(int maxViewers) const;
    static bool isPeerTerminallyRetired(const PeerSession &peer);
    void handlePeerRemoteCandidate(const std::shared_ptr<PeerSession> &peer,
                                   const signaling::SignalCandidate &cand,
                                   const char *source);
    void queuePendingRemoteCandidateLocked(const signaling::SignalCandidate &cand,
                                           int64_t nowMs,
                                           uint64_t offerGeneration = 0,
                                           uint64_t transportGeneration = 0);
    std::vector<PendingRemoteCandidate> takePendingRemoteCandidatesLocked(const std::string &uuid,
                                                                          const std::string &session,
                                                                          int64_t nowMs,
                                                                          uint64_t offerGeneration,
                                                                          uint64_t transportGeneration);
    void drainPendingRemoteCandidates(const std::shared_ptr<PeerSession> &peer,
                                      uint64_t offerGeneration,
                                      uint64_t transportGeneration,
                                      const char *reason);
    void shutdownPeerClientAsync(const std::shared_ptr<PeerSession> &peer);
    void reapCompletedPeerShutdowns();
    void waitForPendingPeerShutdowns();
    void removePeerSession(const std::shared_ptr<PeerSession> &peer, const char *reason);
    void clearPeerSessions();
    void emitRuntimeEvent(const std::string &message, bool fatal);
    void handleVideoFrame(versus::video::CapturedFrame frame);
    void recordPeerEvent(const std::shared_ptr<PeerSession> &peer, const std::string &event) const;
    void recordPeerVideoSendFailure(webrtc::VideoSendFailure reason);
    PeerCounts collectPeerCounts() const;
    RoomQualityDiagnosticsSnapshot roomQualityDiagnosticsSnapshot() const;
    void refreshDiagnosticsTrackObservationsForTesting() const;
    VideoStateSnapshot buildVideoStateSnapshotLocked() const;
    void publishVideoStateSnapshotLocked() const;
    VideoStateSnapshot videoStateSnapshot() const;
    webrtc::SelectedIcePath selectedIcePathSnapshot() const;
    std::optional<int> worstPeerRoundTripTimeMs() const;
    LifecycleStateSnapshot lifecycleStateSnapshot() const;

    std::atomic<bool> live_{false};
    std::atomic<std::shared_ptr<output::Session>> externalOutput_;
    std::atomic<bool> capturing_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> reconnecting_{false};
    std::atomic<bool> videoTrackActive_{false};
    std::atomic<bool> pendingGlobalKeyframe_{false};
    std::atomic<bool> captureBackendFailureNotified_{false};
    // One notice per live session when a Spout sender stalls past its policy
    // window and the stream is ended so receivers release the frozen avatar.
    std::atomic<bool> spoutStallStopNotice_{false};
    std::atomic<int64_t> lastKeyframeSendMs_{0};
    std::atomic<int64_t> lastPrimaryAudioChunkMs_{0};
    std::atomic<int64_t> lastAdditionalAudioChunkMs_{0};
    std::atomic<int64_t> lastMixedAudioChunkMs_{0};
    GenerationTaggedPeerOperationExecutor peerOperationExecutor_;
    std::atomic<int64_t> lastPeerOperationOverloadLogMs_{0};
    mutable std::mutex peerCallbackTestHookMutex_;
    std::function<void(const std::string &, uint64_t)> beforePeerCallbackEnqueueForTesting_;
    std::function<bool(const std::string &, const std::string &, uint64_t)>
        peerCallbackOperationForTesting_;
    mutable std::mutex duplicateOfferRecheckTestHookMutex_;
    std::function<void(uint64_t)>
        afterDuplicateOfferRecheckMapInsertForTesting_;
    std::function<void(uint64_t)>
        beforeDuplicateOfferRecheckExecutionForTesting_;
    std::function<void(uint64_t)>
        beforeDuplicateOfferRecheckSendForTesting_;
    StartOptions startOptions_;
    std::string streamId_;
    std::string room_;
    std::string password_;
    std::string salt_;
    std::string remoteControlToken_;
    std::string selectedWindowId_;
    VideoSourceMode videoSourceMode_ = VideoSourceMode::Window;
    std::atomic<VideoSourceMode> activeVideoSourceMode_{VideoSourceMode::Window};
    std::atomic<int64_t> audioPts100ns_{0};
    audio::SampleClockFraction audioPtsFraction_; // Protected by audioEncodeMutex_.
    std::atomic<float> audioLevelRms_{0.0f};
    std::atomic<float> audioPeak_{0.0f};
    std::atomic<float> primaryAudioLevelRms_{0.0f};
    std::atomic<float> primaryAudioPeak_{0.0f};
    std::atomic<float> additionalAudioLevelRms_{0.0f};
    std::atomic<float> additionalAudioPeak_{0.0f};
    std::atomic<bool> microphoneMuted_{false};
    std::atomic<bool> primaryAudioMuted_{false};
    std::atomic<float> primaryAudioGain_{1.0f};
    std::atomic<float> additionalAudioGain_{1.0f};
    std::atomic<bool> audioLimiterEnabled_{true};
    std::atomic<uint64_t> videoBytesSent_{0};
    std::atomic<uint64_t> audioBytesSent_{0};
    std::atomic<uint64_t> videoFramesCaptured_{0};
    std::atomic<uint64_t> videoFramesSent_{0};
    std::atomic<uint64_t> videoFramesDropped_{0};
    std::atomic<uint64_t> videoFramesDroppedExpiredSlot_{0};
    // Frames that actually reached at least one peer, counted once per distinct
    // source PTS per frame cycle. videoFramesSent_ counts encodes, which is a
    // different number whenever there is more than one viewer or a mailbox
    // overwrite, so the two must never be reported as the same figure.
    std::atomic<uint64_t> primaryFramesDeliveredToPeers_{0};
    std::atomic<uint64_t> audioPacketsSent_{0};
    std::atomic<uint64_t> videoEncodeFailures_{0};
    std::atomic<uint64_t> videoEncodeTimeouts_{0};
    std::atomic<uint64_t> videoEncodeHardFailures_{0};
    std::atomic<uint64_t> videoSendFailures_{0};
    // Per-reason breakdown for diagnostics; the aggregate above stays the
    // contract for existing consumers. Index 0 (None) is unused.
    std::array<std::atomic<uint64_t>,
               static_cast<std::size_t>(webrtc::VideoSendFailure::Count)>
        peerVideoSendFailures_{};
    std::atomic<uint64_t> alphaPacketsSent_{0};
    std::atomic<uint64_t> alphaEncodeFailures_{0};
    std::atomic<uint64_t> alphaEncodeTimeouts_{0};
    std::atomic<uint64_t> alphaFramesQueued_{0};
    std::atomic<uint64_t> alphaFramesDropped_{0};
    std::atomic<uint64_t> alphaSendFailures_{0};
    std::atomic<uint64_t> audioSendFailures_{0};
    // The requested send-pacing state. Stored before it is pushed anywhere so a
    // peer created later inherits it from its PeerConfig rather than from a walk.
    std::atomic<bool> sendPacingEnabled_{false};
    std::atomic<bool> packedAlphaShoulderClampEnabled_{false};
    // The queue's latency bound in milliseconds. Stored beside the toggle it
    // belongs to, so a peer created later inherits both together.
    std::atomic<int> sendPacingMaxQueueMs_{
        static_cast<int>(webrtc::kSendPacingMaxQueueSeconds * 1000.0)};
    // One pacing timer shared by every peer WebRtcClient, so concurrent viewers
    // do not each start a PacerScheduler thread. Clients fall back to a local
    // scheduler when none is injected; its thread starts with the first pacer.
    std::shared_ptr<webrtc::PacerScheduler> pacerScheduler_ =
        std::make_shared<webrtc::PacerScheduler>();
    std::atomic<int> audioEncoderBitrateKbps_{defaults::AudioBitrateKbps};
    std::atomic<int> configuredAudioBitrateKbps_{defaults::AudioBitrateKbps};
    std::atomic<int> audioOutputChannels_{2};
    std::atomic<bool> pcmAudio_{false};
    std::atomic<bool> audioRed_{false};
    std::atomic<int64_t> metricsStartMs_{0};
    std::atomic<int> lastSentWidth_{0};
    std::atomic<int> lastSentHeight_{0};
    std::atomic<int> maxViewers_{10};
    std::atomic<bool> autoCodecFallbackEnabled_{true};
    std::atomic<bool> remoteControlEnabled_{false};
    std::atomic<int64_t> lastPacketLossWarningMs_{0};
    std::atomic<int64_t> lastAlphaWarningMs_{0};
    std::atomic<int64_t> pliWindowStartMs_{0};
    std::atomic<int> pliWindowCount_{0};
    std::atomic<int64_t> lastCpuWarningMs_{0};
    std::atomic<int> softwareOverloadSamples_{0};
    enum class EncodeStage : uint8_t {
        Idle = 0,
        LockWait,
        Adapt,
        PrepareGpu,
        EncodeHq,
        EncodeLq,
        SendPeers,
    };
    static const char *encodeStageName(EncodeStage stage);
    std::atomic<uint8_t> encodeStage_{static_cast<uint8_t>(EncodeStage::Idle)};
    std::atomic<int64_t> encodeStageEnteredMs_{0};
    std::atomic<int64_t> lastEncodeStallWarningMs_{0};
    std::vector<versus::webrtc::IceServerConfig> resolvedIceServers_;
    versus::webrtc::TurnRegistryProvenance resolvedTurnRegistry_;
    versus::webrtc::IceMode iceMode_ = versus::webrtc::IceMode::All;
    std::thread signalingRecoveryThread_;
    std::thread videoMaintenanceThread_;
    std::atomic<bool> videoMaintenanceRunning_{false};
    std::thread encodeThread_;
    std::atomic<bool> encodeThreadRunning_{false};
    std::mutex encodeNotifyMutex_;
    bool encodeFrameReady_ = false;
    // Per-phase encode-loop counters. Owned by the encode thread; only its
    // record() and report() are called, and both are no-ops unless
    // GAME_CAPTURE_PIPELINE_DIAG is set.
    versus::diag::PipelineDiag pipelineDiag_;
    // Last reading of primaryFramesDeliveredToPeers_ taken at the record site,
    // so the diagnostic reports a per-window delta instead of a running total.
    // Never written back to the counter itself.
    uint64_t primaryFramesDeliveredToPeersSeen_ = 0;
    struct AlphaEncodeJob {
        std::vector<uint8_t> gray;
        int width = 0;
        int height = 0;
        AlphaFrameAdmission admission;
    };
    std::thread alphaEncodeThread_;
    std::atomic<bool> alphaEncodeThreadRunning_{false};
    std::mutex alphaEncodeMutex_;
    std::condition_variable alphaEncodeCV_;
    AlphaEncodeJob pendingAlphaEncodeJob_;
    bool pendingAlphaEncodeJobReady_ = false;
    versus::video::EncoderConfig pendingAlphaEncoderConfig_{};
    bool pendingAlphaEncoderReconfigure_ = false;
    std::mutex alphaEncoderMutex_;
    std::mutex alphaPacketMutex_;
    std::deque<ExactAlphaFramePacket> completedAlphaPackets_;
    uint64_t primaryPacketSequence_ = 0; // Guarded by videoSendMutex_.
    std::atomic<uint64_t> alphaPipelineGeneration_{1};
    AlphaFrameAdmissionTracker alphaFrameAdmissionTracker_{256};
    ExactAlphaFramePairer alphaFramePairer_{16};
    AlphaContractRecoveryController alphaContractRecovery_{1000};
    std::atomic<int64_t> lastAlphaContractDiagnosticMs_{0};
    mutable std::mutex peerSessionsMutex_;
    std::mutex peerShutdownTasksMutex_;
    mutable std::mutex lifecycleStateMutex_;
    mutable std::mutex signalingOpsMutex_;
    mutable std::mutex iceConfigMutex_;
    mutable std::mutex runtimeEventMutex_;
    mutable std::mutex roomQualityDecisionMutex_;
    mutable std::mutex roomQualitySyncTestHookMutex_;
    mutable std::mutex roomQualityArchitectureTestHookMutex_;
    mutable std::mutex additionalAudioMutex_;
    std::mutex audioEncodeMutex_;
    mutable std::mutex healthStateMutex_;
    mutable std::mutex sourceHealthMutex_;
    SourceHealth sourceHealth_;
    mutable std::mutex metricsWindowMutex_;
    mutable int64_t recentMetricsLastMs_ = 0;
    mutable uint64_t recentMetricsLastVideoBytes_ = 0;
    mutable uint64_t recentMetricsLastAudioBytes_ = 0;
    mutable uint64_t recentMetricsLastVideoFrames_ = 0;
    mutable uint64_t recentMetricsLastDroppedFrames_ = 0;
    mutable double recentVideoBitrateKbps_ = 0.0;
    mutable double recentAudioBitrateKbps_ = 0.0;
    mutable double recentFrameRate_ = 0.0;
    mutable double recentDroppedFrameRate_ = 0.0;
    mutable bool recentMetricsInitialized_ = false;
    mutable std::mutex systemResourceMutex_;
    mutable bool systemCpuSampleInitialized_ = false;
    mutable uint64_t lastSystemIdleTime_ = 0;
    mutable uint64_t lastSystemKernelTime_ = 0;
    mutable uint64_t lastSystemUserTime_ = 0;
    mutable double lastSystemCpuPercent_ = -1.0;
    std::string lastPeerDisconnectReason_;
    RuntimeEventCallback runtimeEventCallback_;
    std::function<void()> beforeRoomQualityDecisionCommitForTesting_;
    std::function<void()> beforePeerActiveVideoTrackQueryForTesting_;
    std::function<bool()> beforeLqEncoderInitializeForTesting_;
    std::function<void()> duringRoomQualityLifecycleMutationForTesting_;
    std::function<void()> afterRoomQualityLifecycleMutationForTesting_;
    std::function<void()> afterDiagnosticsVideoSnapshotForTesting_;
    std::function<bool()> peerActiveVideoTrackForDiagnosticsTesting_;
    struct PendingCandidate {
        std::string candidate;
        std::string mid;
        int mlineIndex;
        uint64_t clientTransportGeneration = 0;
    };
    struct OfferDispatchObservation {
        uint64_t sequence = 0;
        uint64_t offerGeneration = 0;
        uint64_t transportGeneration = 0;
        std::string wireSession;
        std::string sdpSha256;
        std::string reason;
    };
    struct PeerSession {
        std::string uuid;
        // Immutable owner key. The active VDO.Ninja wire session is separate
        // because a logical UUID owner can replace its PeerConnection.
        std::string session;
        std::string streamId;
        // VDO.Ninja uses this as a routing hint ("local" vs "remote"), not candidate transport type.
        std::string candidateType = "local";
        int64_t createdAtMs = 0;
        bool answerReceived = false;
        bool offerDispatched = false;
        bool roomMode = false;
        std::atomic<bool> initReceived{false};
        std::atomic<bool> roleValid{false};
        std::atomic<PeerRole> role{PeerRole::Unknown};
        std::atomic<StreamTier> assignedTier{StreamTier::None};
        std::atomic<bool> videoEnabled{true};
        std::atomic<bool> audioEnabled{true};
        std::atomic<int64_t> initDeadlineMs{0};
        // Serializes explicit role initialization with the timeout fallback.
        // Recursive entry lets the fallback reuse applyPeerInitState while
        // keeping its pending check and state update atomic.
        std::recursive_mutex initStateMutex;
        std::string peerLabel;
        std::string systemApp;
        std::string systemVersion;
        std::string systemPlatform;
        std::string systemBrowser;
        std::string alphaReceiveMode;
        std::atomic<bool> alphaAllowed{false};
        std::atomic<bool> sawPeerInfoMessage{false};
        std::atomic<bool> waitingForKeyframe{true};
        // Wire/RTP clock watermark. This must never be compared with a source
        // capture timestamp because late exact pairs receive a newer wire PTS.
        std::atomic<int64_t> lastPrimaryPtsSent{std::numeric_limits<int64_t>::min()};
        std::atomic<uint64_t> lastAlphaPrimaryEncodedSequence{0};
        // Reserved before any wire send, including failed alpha-first pairs,
        // so a later frame can never reuse a timestamp already exposed to the
        // receiver on either track.
        std::atomic<int64_t> lastVideoWirePtsReserved{std::numeric_limits<int64_t>::min()};
        // Captured-frame watermark reserved by reset/capability transitions.
        // A pair at or before it is pre-transition content even if the pairer
        // later assigns that pair a larger transport PTS.
        std::atomic<int64_t> alphaSourceCutoffTimestamp{std::numeric_limits<int64_t>::min()};
        std::atomic<uint64_t> alphaAdmissionCutoffSequence{0};
        std::atomic<bool> dataChannelOpen{false};
        std::atomic<int64_t> disconnectedSinceMs{0};
        std::atomic<bool> statsContinuous{false};
        std::atomic<bool> lastObservedVideoTrackActive{false};
        std::atomic<bool> lastObservedAudioTrackActive{false};
        std::atomic<int> requestedVideoBitrateKbps{-1};
        std::atomic<int> requestedAudioBitrateKbps{-1};
        std::atomic<bool> renegotiationQueued{false};
        std::atomic<int> codecFallbackSteps{0};
        std::atomic<int64_t> lastStateChangeMs{0};
        std::atomic<int> offerCount{0};
        std::atomic<int> recoveryOfferCount{0};
        std::atomic<int> answerCount{0};
        std::atomic<int> localCandidatesSent{0};
        std::atomic<int> localCandidateSendFailures{0};
        std::atomic<int> remoteCandidatesApplied{0};
        std::atomic<int> rejectedControlCount{0};
        std::atomic<uint64_t> videoBytesSent{0};
        std::atomic<uint64_t> videoFramesSent{0};
        std::atomic<uint64_t> audioBytesSent{0};
        std::atomic<uint64_t> audioPacketsSent{0};
        std::atomic<bool> duplicateOfferRecheckPending{false};
        std::atomic<uint64_t> duplicateOfferRechecksScheduled{0};
        std::atomic<uint64_t> duplicateOfferRechecksCoalesced{0};
        std::atomic<uint64_t> duplicateOfferRechecksFired{0};
        std::atomic<uint64_t> duplicateOfferRechecksRebuilt{0};
        std::atomic<uint64_t> duplicateOfferRechecksIgnoredConnected{0};
        std::atomic<uint64_t> duplicateOfferRechecksStale{0};
        std::atomic<uint64_t> duplicateOfferRechecksCanceled{0};
        // Persistent within this logical owner. Admission updates every same-
        // UUID owner so diagnostics retain evidence of even a brief overlap.
        std::atomic<int> uuidOwnerHighWatermark{1};
        // Guards state decisions only. Never hold it across signaling or
        // WebRTC calls, both of which can synchronously re-enter app callbacks.
        std::mutex negotiationMutex;
        // Leases the current client generation across an executor-dispatched
        // App handler and serializes replacement/teardown against that lease.
        // Recursive entry permits a current data-channel handler to request its
        // own restart. Encode/send paths never acquire this mutex.
        std::recursive_mutex callbackOperationMutex;
        // Serializes WebRtcClient use with async teardown. Recursive re-entry
        // is needed for callbacks delivered synchronously by libdatachannel.
        std::recursive_mutex clientOperationMutex;
        // Preserve info-message ordering across the maintenance thread and
        // Control Center handlers so an older snapshot cannot arrive last.
        std::mutex dataInfoSendMutex;
        bool sessionInitializing = true;
        bool removed = false;
        bool offerCreationInProgress = false;
        bool answerApplicationInProgress = false;
        bool mediaPlanApplicationInProgress = false;
        bool transportRetired = false;
        bool queuedOfferTransition = false;
        bool queuedOfferRebuild = false;
        bool queuedMediaPlan = false;
        bool directFailureNoticeEmitted = false;
        std::string queuedOfferReason;
        uint64_t activeOfferGeneration = 0;
        uint64_t activeTransportGeneration = 0;
        uint64_t clientTransportGeneration = 0;
        uint64_t answeredOfferGeneration = 0;
        webrtc::IceMode activeIceMode = webrtc::IceMode::All;
        // Guarded by negotiationMutex. VDO.Ninja assigns one publisher-owned
        // session per PeerConnection, so a full transport replacement rotates
        // this value while ordinary renegotiation retains it.
        std::string activeWireSession;
        std::string lastLocalOfferSdp;
        mutable std::mutex diagnosticsMutex;
        std::string lastConnectionState = "new";
        std::string lastOfferReason;
        std::string lastAnswerSource;
        std::string lastRemovalReason;
        std::string selectedIcePath = "UNKNOWN";
        std::deque<std::string> timeline;
        uint64_t offerDispatchSequence = 0;
        std::deque<OfferDispatchObservation> offerDispatches;
        std::vector<PendingCandidate> pendingCandidates;
        std::unique_ptr<versus::webrtc::WebRtcClient> client;
    };
    enum class DuplicateOfferRecheckDisposition {
        None,
        Stale,
        Connected,
        Rebuilt,
        RebuildFailed,
        Canceled,
        ExecutorEvicted,
        ExecutorRejected,
        ExecutorDropped,
        ExecutorSuperseded,
        ExecutorStale,
        ExecutorThrew,
    };
    struct DuplicateOfferRecheckControl {
        std::mutex barrierMutex;
        bool canceled = false;
        DuplicateOfferRecheckDisposition disposition =
            DuplicateOfferRecheckDisposition::None;
    };
    struct PendingDuplicateOfferRecheck {
        enum class State {
            Waiting,
            Dispatched,
            Canceling,
        };

        std::weak_ptr<PeerSession> peer;
        std::string ownerKey;
        std::string uuid;
        std::string ownerSession;
        std::string activeWireSession;
        std::string reason;
        int64_t deadlineMs = 0;
        uint64_t offerGeneration = 0;
        uint64_t transportGeneration = 0;
        uint64_t clientGeneration = 0;
        uint64_t serial = 0;
        uint64_t schedulerEpoch = 0;
        State state = State::Waiting;
        std::shared_ptr<DuplicateOfferRecheckControl> control;
    };
    std::unordered_map<std::string, std::shared_ptr<PeerSession>> peerSessions_;
    std::unordered_map<std::string, std::vector<PendingRemoteCandidate>> pendingRemoteCandidates_;
    std::mutex duplicateOfferRecheckMutex_;
    std::condition_variable duplicateOfferRecheckCv_;
    std::thread duplicateOfferRecheckThread_;
    std::unordered_map<std::string, PendingDuplicateOfferRecheck>
        duplicateOfferRechecks_;
    bool duplicateOfferRecheckRunning_ = false;
    bool duplicateOfferRecheckStopRequested_ = false;
    bool duplicateOfferRecheckAccepting_ = false;
    uint64_t duplicateOfferRecheckRevision_ = 0;
    uint64_t duplicateOfferRecheckEpoch_ = 0;
    uint64_t duplicateOfferRecheckSerial_ = 0;
    std::vector<std::future<void>> peerShutdownFutures_;
    versus::video::EncoderConfig videoConfig_{};
    int cameraCaptureWidth_ = 0;
    int cameraCaptureHeight_ = 0;
    int cameraCaptureFps_ = 0;
    mutable std::mutex captureErrorMutex_;
    std::string lastCaptureError_;
    std::atomic<int> configuredVideoBitrateKbps_{defaults::VideoBitrateKbps};
    mutable std::mutex videoSendMutex_;
    // Serialize remote preparations without blocking the output worker.
    std::mutex runtimeVideoControlMutex_;
    mutable std::mutex videoStateSnapshotMutex_;
    mutable VideoStateSnapshot cachedVideoStateSnapshot_;
    std::mutex latestVideoFrameMutex_;
    std::deque<std::shared_ptr<const versus::video::CapturedFrame>> pendingVideoFrames_;
    std::shared_ptr<const versus::video::CapturedFrame> cachedVideoFrame_;
    int activeHqWidth_ = 0;
    int activeHqHeight_ = 0;
    int lastCaptureWidth_ = 0;
    int lastCaptureHeight_ = 0;
    int64_t lastCaptureResizeMs_ = 0;
    int64_t lastHqReconfigureMs_ = 0;
    int64_t lastResizeKeyframeRequestMs_ = 0;
    bool hqAspectLocked_ = false;
    int hardwareEncodeSampleCount_ = 0;
    int hardwareEncodeFailCount_ = 0;
    int hardwareRecoveryAttemptCount_ = 0;
    bool hardwareAutoFallbackTriggered_ = false;
    int softwareExternalEncodeFailCount_ = 0;
    int64_t softwareExternalFailWindowStartMs_ = 0;
    std::atomic<bool> lqEncoderInitialized_{false};
    int64_t lastLqFrameSlot_ = std::numeric_limits<int64_t>::min(); // videoSendMutex_
    struct RoomQualityState {
        uint64_t generation = 0;
        std::string activeRoom;
        bool roomMode = false;
        versus::video::VideoCodec codec = versus::video::VideoCodec::H264;
        bool alphaWorkflowEnabled = false;
        RoomQualityDecision decision{
            true,
            false,
            RoomQualityReason::NotInRoom};
    };
    RoomQualityState roomQualityState_;
    AudioSourceMode audioSourceMode_ = AudioSourceMode::SelectedWindow;
    bool includeMicrophone_ = false;
    std::string microphoneDeviceId_;
    std::string activeMicrophoneSourceName_ = "default-microphone";
    std::deque<float> additionalAudioBuffer_;
    uint32_t additionalAudioSampleRate_ = 0;
    uint32_t additionalAudioChannels_ = 0;

    // Fused pack-and-convert pass, held unconditionally: cheap when D3D11 is absent
    // and false instead of throwing, so available() signals the CPU fallback.
    // Declared before every submitter so it outlives them (reverse destruction; the
    // Spout receiver keeps the device adopted until ~SpoutCapture joins).
    versus::video::GpuAlphaPacker gpuPacker_;
    versus::video::WindowCapture windowCapture_;
    versus::video::SpoutCapture spoutCapture_;
    versus::video::CameraCapture cameraCapture_;
    versus::video::VideoEncoder videoEncoder_;
    versus::video::VideoEncoder videoEncoderLq_;
    versus::video::VideoEncoder videoEncoderAlpha_;
    std::vector<uint8_t> alphaGrayBuffer_;
    // HQ packed frame: 2W x H, colour left / alpha right. Member with reused
    // `data` so a per-frame value would not copy the whole buffer; resized only
    // when the packed dimensions change.
    versus::video::CapturedFrame packedFrame_;
    // Texture from the last zero-copy hand-off, held until the encoder confirms
    // release: the pool's use_count cannot see Media Foundation's COM reference.
    std::shared_ptr<ID3D11Texture2D> handedSourceTexture_;
    // Sender's packed alpha association: decided once from the first classifiable
    // frame and cached, reset on packing reconfigure/restart. Atomic for the
    // diagnostics reader without videoSendMutex_.
    enum class AlphaSourceAssociation {
        Undecided,
        Straight,
        Premultiplied,
    };
    std::atomic<AlphaSourceAssociation> packedAlphaAssociation_{AlphaSourceAssociation::Undecided};
    // Whether the packed stream's geometry (base -> packed) has been stated once
    // in the log. A positive success-path line, because the geometry only
    // otherwise appears when the encoder ceiling is exceeded and a working run
    // would have nothing to read. Reset with the alpha association, so a
    // reconfigured packed stream states its own dimensions.
    std::atomic<bool> packedGeometryLogged_{false};
    versus::audio::WindowAudioCaptureCore audioCapture_;
    versus::audio::AudioResamplerState primaryAudioResampler_;
    versus::audio::AudioResamplerState additionalAudioResampler_;
    versus::audio::WindowAudioCaptureCore microphoneAudioCapture_;
    versus::audio::OpusEncoder opusEncoder_;
    versus::audio::OpusEncoder stereoFallbackEncoder_;
    versus::audio::PcmEncoder pcmEncoder_;
    versus::signaling::VdoSignaling signaling_;
};

}  // namespace versus::app

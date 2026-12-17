#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <rtc/common.hpp>

#include "versus/webrtc/ice_config.h"
#include "versus/webrtc/send_pacer.h"

namespace versus::webrtc {

struct EncodedVideoPacket {
    std::vector<uint8_t> data;
    int64_t pts = 0;
    bool isKeyframe = false;
};

// Local send admission/failure diagnostics, not a signaling protocol field.
// A closed or retired track is still a failed send for the existing bool API.
enum class VideoSendFailure {
    None,
    TransportUnavailable,
    EmptyPacket,
    TrackUnavailable,
    PacketizerUnavailable,
    PacerFailed,
    SendFailed,
    TrackClosedDuringSend,
    Count
};

const char *videoSendFailureName(VideoSendFailure reason);

struct EncodedAudioPacket {
    std::vector<uint8_t> data;
    int64_t pts = 0;
    uint32_t sampleRate = 48000;
    uint16_t channels = 2;
    bool pcm = false;
};

struct PeerConfig {
    std::vector<IceServerConfig> iceServers;
    IceMode iceMode = IceMode::All;
    // WHIP may need an offer to discover TURN credentials in the POST response.
    // The transport still enforces Relay policy; no direct pair is permitted.
    bool allowRelayDiscovery = false;
    TurnRegistryProvenance turnRegistry;
    enum class VideoCodec {
        H264,
        H265,
        AV1,
        VP9
    };
    VideoCodec videoCodec = VideoCodec::H264;
    bool enableAlphaTrack = false;
    bool enableDataChannel = true;
    bool initialVideo = false;
    bool initialAudio = false;
    int audioChannels = 2;
    bool pcmAudio = false;
    bool audioRed = false;
    // Native WHIP only; VDO.Ninja retains its existing transport policy.
    int videoBitrateKbps = 0;
    int recoveryHistoryMs = 1500;
    int playoutDelayMs = 500;
    bool initialAlpha = false;
    // Keep an inactive alpha m-line before data until the receiver opts in.
    bool reserveAlphaTrack = false;
    // True when the video frame carries horizontal side-by-side alpha (2W x H),
    // so H.264 SDP level selection escalates past Level 4.2 when the doubled
    // coded width requires Annex-A Level 5.0+ (while keeping 4.2 as a floor).
    bool packedAlpha = false;
    int videoWidth = 1920;
    int videoHeight = 1080;
    int videoFps = 60;
    // Pace the outgoing video and alpha chains. Off by default: with pacing off
    // no pacer is constructed at all, so the send path is exactly the one that
    // shipped before this feature. Audio is never paced, whatever this says.
    bool enableSendPacing = false;
    // The pacer's rate in kbps, exactly as sendPacingKbps() computes it (see
    // pacing_policy.h). The client does not re-derive it: the rate depends on
    // encoder configuration this layer does not own. A pacer left at zero does
    // not stall and does not pace -- it releases every packet unpaced.
    int sendPacingKbps = 0;
    // How much added latency the send queue may represent, in milliseconds of the
    // configured rate. The operator's latency-versus-smoothness trade; it defaults
    // to kSendPacingMaxQueueSeconds, so a caller that never sets it keeps the
    // behaviour this feature shipped with. A non-positive value means the default.
    int sendPacingMaxQueueMs =
        static_cast<int>(kSendPacingMaxQueueSeconds * 1000.0);
};

enum class ConnectionState {
    Disconnected,
    Connecting,
    Connected,
    Failed,
    Closed
};

enum class SelectedIcePath {
    Unknown,
    Host,
    Stun,
    TurnRelay
};

const char *selectedIcePathName(SelectedIcePath path);

struct ReceiverFeedbackStatus {
    int64_t ageMs = -1;
    int64_t timeoutMs = 0;
    uint64_t reports = 0;
    int videoPlayoutMs = 0;
    bool videoNack = false, videoPli = false, videoRtx = false, audioRed = false;
    uint64_t retransmitted = 0, repairMisses = 0;
};

// Video-only RTCP receiver-report telemetry. lossPercent and rttMs are -1 when
// no usable report is current (never received, no LSR, or older than 10 s);
// retransmitted is the cumulative count of repair packets handed to the
// transport on the video chains.
struct VideoTransportStats {
    double lossPercent = -1.0;
    double rttMs = -1.0;
    uint64_t retransmitted = 0;
};

struct MediaPlanChange {
    bool changed = false;
    bool videoAdded = false;
    bool alphaAdded = false;
    bool alphaDirectionChanged = false;
    bool audioAdded = false;
};

class WebRtcClientTestAccess;

class WebRtcClient {
  public:
    using IceCandidateCallback = std::function<void(const std::string &candidate,
                                                    const std::string &mid,
                                                    int mlineIndex,
                                                    uint64_t transportGeneration)>;
    using StateCallback = std::function<void(ConnectionState, uint64_t transportGeneration)>;
    using KeyframeRequestCallback = std::function<void(uint64_t transportGeneration)>;
    using DataMessageCallback = std::function<void(const std::string &message,
                                                   uint64_t transportGeneration)>;
    using DataChannelStateCallback = std::function<void(bool open, uint64_t transportGeneration)>;

    WebRtcClient();
    ~WebRtcClient();
    WebRtcClient(const WebRtcClient &) = delete;
    WebRtcClient &operator=(const WebRtcClient &) = delete;
    WebRtcClient(WebRtcClient &&) = delete;
    WebRtcClient &operator=(WebRtcClient &&) = delete;

    // `pacerScheduler` lets the owner share one pacing timer across clients;
    // null keeps a client-local PacerScheduler (the standalone/test default).
    bool initialize(const PeerConfig &config,
                    std::shared_ptr<PacerScheduler> pacerScheduler = {});
    void shutdown();
    bool resetPeerConnection(bool initialVideo = false, bool initialAudio = false, bool initialAlpha = false);
    void setVideoCodec(PeerConfig::VideoCodec codec, bool enableAlphaTrack = false);

    bool setRemoteDescription(const std::string &sdp, const std::string &type);
    std::string createOffer();
    // WHIP can post a complete offer after gathering, without trickle PATCHes.
    bool iceGatheringComplete() const;
    std::string localDescriptionWithCandidates() const;
    std::string createAnswer(const std::string &offer);
    bool addRemoteCandidate(const std::string &candidate, const std::string &mid, int mlineIndex);

    void prepareForShutdown();
    void setIceCandidateCallback(IceCandidateCallback cb);
    void setStateCallback(StateCallback cb);
    void setKeyframeRequestCallback(KeyframeRequestCallback cb);
    void setDataMessageCallback(DataMessageCallback cb);
    void setDataChannelStateCallback(DataChannelStateCallback cb);
    MediaPlanChange ensureMediaTracks(bool enableVideo, bool enableAudio, bool enableAlpha);

    // Turn send pacing on or off for the current video and alpha chains, and set
    // the rate in kbps and the queue's latency bound in milliseconds. Pacing is
    // off until PeerConfig::enableSendPacing or this call says otherwise; turning
    // it off releases everything still queued rather than stranding it, so
    // mid-stream disable never costs a packet.
    //
    // Enabling is not just a flag flip: if the current transport was built while
    // pacing was off it has no pacer, and this call installs one into the live
    // video chain through the same path a paced track build uses, under the
    // chain's own lock. An enable therefore takes effect immediately rather than
    // at the next renegotiation.
    //
    // The stored state is inherited by transports built later, so a renegotiation
    // keeps pacing; a pacer is only ever installed on a codec that has a
    // packetizer, which excludes VP9 -- there an enable installs nothing and
    // sendPacingActive() stays false while the stored intent is true. A kbps
    // argument of zero or less keeps the rate that is already configured, and a
    // queue-ms argument of zero or less keeps the bound that is already
    // configured, so a caller that only means to toggle cannot disturb either.
    void setSendPacingEnabled(bool enabled, int kbps, int queueMs = 0);
    // The stored intent: what PeerConfig::enableSendPacing or the last
    // setSendPacingEnabled call asked for. It stays true across a transport
    // rebuilt for a codec that refuses pacing.
    bool sendPacingEnabled() const;
    // The effective state: true only when the current transport actually carries
    // an enabled pacer, i.e. pacing is genuinely in effect. It differs from
    // sendPacingEnabled() exactly when the codec refuses pacing -- on a VP9
    // transport the intent is true and this is false. Diagnostics that report
    // whether packets are being paced must read this one.
    bool sendPacingActive() const;
    // The rate, in kbps, that this client's pacers are configured with: the
    // PeerConfig::sendPacingKbps it was initialized with, or the most recent
    // non-zero argument to setSendPacingEnabled. It is the rate a pacer is
    // constructed with and the rate it is handed on every update. Zero means no
    // rate has been configured; the pacer floors that to
    // kSendPacingMinBitrateKbps, so a pacer built from a zero stored rate still
    // paces rather than overflowing every packet. Disabling does not clear it: the
    // pacer persists with its rate.
    //
    // This is the STORED figure, not proof of what a pacer is running at: a change
    // that stopped handing the rate to the pacer would leave this reporting the new
    // rate while every pacer kept the old one. Diagnostics that must report the
    // rate actually in effect read sendPacingEffectiveKbps().
    int sendPacingKbps() const;
    // The rate the current transport's pacer is actually running at, in kbps, read
    // from the pacer itself -- or 0 when this transport has no pacer (pacing off,
    // or a codec sendPacingSupported() refuses). It is the number to report when
    // "is the stream being paced at the rate we think" has to be answerable: the
    // stored rate and the live one are different quantities and can diverge.
    int sendPacingEffectiveKbps() const;
    // The latency bound the pacers are actually running at, in milliseconds, read
    // from the pacer itself -- or 0 when this transport has no pacer. The stored
    // setting and the live bound are different quantities for the same reason the
    // rate's are: a change that stopped handing the setting over would leave the
    // stored value looking right while the queue kept the old bound.
    int sendPacingEffectiveQueueMs() const;
    // Depth and counters with the video and alpha pacers summed. All zeros when
    // the current transport has no pacer.
    //
    // Disabling does not destroy a pacer, it releases its queue: while pacing is
    // off the depth above is therefore zero, but releasedPackets, overflowPackets
    // and sendFailures keep every count the pacer has accumulated and a later
    // enable continues from those values.
    //
    // Each counter is cumulative for the life of one pacer, and the pacers belong
    // to a transport generation, so these totals reset on every renegotiation: a
    // rebuilt transport gets a fresh pacer and the retired one's counters are
    // destroyed with its transport. They are not totals for the client's lifetime.
    SendPacerStats sendPacingStats() const;

    bool sendVideo(const EncodedVideoPacket &packet, VideoSendFailure *failure = nullptr);
    bool sendAlphaVideo(const EncodedVideoPacket &packet);
    bool sendAudio(const EncodedAudioPacket &packet, size_t *payloadBytesSent = nullptr);
    bool sendDataMessage(const std::string &message);
    bool isDataChannelOpen() const;
    ConnectionState connectionState() const;
    uint64_t transportGeneration() const;
    bool hasActiveVideoTrack() const;
    bool hasActiveAlphaVideoTrack() const;
    bool hasActiveAudioTrack() const;
    bool hasConfiguredVideoTrack() const;
    // True when this transport has an alpha video track at all, whether or not it
    // is open. The presence guard for the "the alpha chain carries no pacer" cases:
    // those walk the chain and are satisfied by a null chain, so a test that asserts
    // only the absence proves nothing unless it first asserts the chain is there.
    bool hasConfiguredAlphaVideoTrack() const;
    bool hasConfiguredAudioTrack() const;
    SelectedIcePath selectedIcePath() const;
    // Round-trip time of the SCTP association carried over the selected ICE
    // candidate pair, in milliseconds. This is a transport measurement of the
    // same path the media takes, not an RTCP-derived media latency. It is absent
    // when the association is not connected, and also whenever usrsctp reports a
    // zero, because a zero is ambiguous at this layer: usrsctp truncates its
    // microsecond RTT to whole milliseconds and also zeroes the field when no
    // primary destination exists. See round_trip_time_policy.h.
    std::optional<int> roundTripTimeMs() const;
    ReceiverFeedbackStatus receiverFeedback() const;
    // RFC 3550 receiver-report loss/RTT for the primary video SSRC plus the
    // video-chain retransmission count; independent of receiverFeedback().
    VideoTransportStats videoTransportStats() const;

  private:
    friend class WebRtcClientTestAccess;
    void configureAudioFromDescription(const std::string &sdp);

    void setConcurrencyTestHooks(std::function<void(uint64_t)> beforeVideoSend,
                                 std::function<void(uint64_t)> beforeCallbackAdmission,
                                 std::function<void(uint64_t)> afterTransportClose,
                                 std::function<void(uint64_t)> beforeStateCommit);
    void invokeDataMessageCallbackForTesting(const std::string &message,
                                             uint64_t transportGeneration);
    void invokeIceCandidateCallbackForTesting(
        const std::string &candidate,
        const std::string &mid,
        int mlineIndex,
        uint64_t transportGeneration);
    void invokeStateCallbackForTesting(ConnectionState state,
                                       uint64_t transportGeneration);
    void invokeDataChannelStateCallbackForTesting(bool open,
                                                  uint64_t transportGeneration);
    std::size_t callbacksInFlightForTesting() const;
    std::pair<uint16_t, uint16_t> vp9SequenceNumbersForTesting() const;

    // Send-pacing seams for WebRtcClientTestAccess. Impl and TransportState are
    // defined in webrtc_client.cpp, so a friend class in the tests can only reach
    // them through these.
    bool videoPacerEnabledForTesting() const;
    std::size_t pacerCountForTesting() const;
    // The current transport's video pacer, or null. Video only, and shared: a caller
    // may hold it across a transport reset -- which is what lets a test observe the
    // release that happens during teardown, since the client's own stats accessors
    // deliberately stop reporting a retired transport's pacer the moment it is
    // retired.
    std::shared_ptr<SendPacer> videoPacerForTesting() const;
    // Every pacer of the current transport, video and alpha, in that order. Used to
    // pin the effective rate against all of them rather than only the one the
    // accessor happens to read.
    std::vector<std::shared_ptr<SendPacer>> pacersForTesting() const;
    // Structural: walks the video chain from its head through MediaHandler::next()
    // to last(), and is true only when that chain contains exactly one pacer and
    // this transport's pacer is its tail. Proves the pacer was appended to the
    // chain rather than constructed beside it, put in place of it, or appended
    // twice.
    bool videoChainEndsWithPacerForTesting() const;
    // The video chain's counterpart for audio, which must never carry a pacer.
    bool audioChainContainsPacerForTesting() const;
    // And for the alpha chain, which is VP9 by construction and so must never
    // carry one either.
    bool alphaChainContainsPacerForTesting() const;
    // What configureAudioFromDescription resolved for the current transport's
    // accepted audio m-line. The flags and the retargeted payload live in Impl,
    // which webrtc_client.cpp does not expose, so this is the only way a test can
    // observe whether a multiopus answer won or fell back to ordinary Opus.
    struct AudioNegotiation {
        bool negotiated = false;
        bool multichannel = false;
        // The payload type the audio RTP config was retargeted to, or 0 when the
        // transport carries no audio config to read.
        int payloadType = 0;
    };
    AudioNegotiation audioNegotiationForTesting() const;
    // Stops the pacing thread so a test can assert queue depth without racing a
    // tick. Only a test calls it, from the thread that would otherwise drive the
    // scheduler's start/stop.
    void pauseSendPacingForTesting();
    // The scheduler this client drains through: the injected shared one or the
    // lazily created local fallback. Null until a paced transport exists.
    std::shared_ptr<PacerScheduler> pacerSchedulerForTesting() const;

    struct Impl;
    // libdatachannel callbacks can finish after a transport has been retired.
    // Keeping Impl shared lets callbacks hold only a weak reference instead of
    // dereferencing a destroyed WebRtcClient.
    std::shared_ptr<Impl> impl_;
};

}  // namespace versus::webrtc

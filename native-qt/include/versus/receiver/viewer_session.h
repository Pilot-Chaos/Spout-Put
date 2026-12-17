#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "versus/receiver/packed_alpha_protocol.h"
#include "versus/receiver/receive_media_pipeline.h"

// The viewer half of VDO.Ninja: join a room, play one stream, answer its offer, and get a receive
// video track plus the packed-alpha handshake.
//
// This is the component Task 10 was missing. It owns no decode, no Spout and no audio: it hands the
// worker a track, the codec that track carries, and the alpha announcement state.
//
// Signalling is not re-implemented here. ViewerSignalingPort is an interface and the production
// implementation wraps versus::signaling::VdoSignaling, so there is one websocket client and one
// password/salt derivation in the product. The interface exists so the sequence below can be tested
// without a live VDO.Ninja server.
//
// RTCP ordering: rtc::RtcpReceivingSession must be installed on the receive track BEFORE the media
// handler chain, because ReceiveMediaPipeline::attach chains the previous handler behind its own and
// dispatches the chain tail first. installViewerReceivePath() is the one place that order is
// written, and it is the only way the worker is expected to attach a pipeline.

namespace rtc {
class Track;
class DataChannel;
class PeerConnection;
}  // namespace rtc

namespace versus::receiver {

enum class ViewerCodec {
    None,
    H264,
    H265,
    AV1,
};

[[nodiscard]] const char *viewerCodecName(ViewerCodec codec);

// From an SDP media mime type as libdatachannel reports it: "H264", "H265", "AV1" (also "HEVC").
// Case-insensitive; anything else, including VP8/VP9, is None because the receiver only decodes the
// three codecs the plan names.
[[nodiscard]] ViewerCodec viewerCodecFromMimeType(std::string_view mimeType);

// The codec an SDP offers for video, from its a=rtpmap lines (RTX entries ignored). None when the
// stream carries none of the three codecs the receiver decodes.
[[nodiscard]] ViewerCodec viewerCodecFromSdp(std::string_view sdp);

// The reorder pipeline's codec for a viewer codec. AV1 has no libdatachannel depacketizer, so the
// worker drives Av1Depacketizer with its own reorder and this returns nullopt for it.
[[nodiscard]] std::optional<ReceiveCodec> receiveCodecFor(ViewerCodec codec);

// What a received track is, decided from its media description type ("video" / "audio"). The viewer
// answers both: video feeds the decode path, audio feeds the renderer.
enum class ViewerTrackKind {
    Video,
    Audio,
    Other,
};

[[nodiscard]] ViewerTrackKind viewerTrackKind(std::string_view mediaType);

enum class ViewerState {
    Idle,
    Connecting,
    WaitingOffer,
    Live,
    Closed,
    Failed,
};

[[nodiscard]] const char *viewerStateName(ViewerState state);

struct ViewerConfig {
    std::string streamId;
    std::string room;
    std::string password;
    std::string salt = "vdo.ninja";
    std::string wss = "wss://wss.vdo.ninja";
    // A link can disable the password; the salted ids must then be derived without hashing.
    bool passwordDisabled = false;
};

// The signalling the session needs, and nothing more. Callbacks arrive on the signalling thread, so
// an implementation must not block inside them.
class ViewerSignalingPort {
  public:
    struct Callbacks {
        std::function<void()> onConnected;
        std::function<void(const std::string &reason)> onError;
        std::function<void(const std::string &uuid, const std::string &session,
                           const std::string &sdp)>
            onOffer;
        std::function<void(const std::string &uuid, const std::string &session,
                           const std::string &candidate, const std::string &mid, int mline)>
            onCandidate;
    };

    virtual ~ViewerSignalingPort() = default;
    virtual void setCallbacks(Callbacks callbacks) = 0;
    virtual bool connect(const std::string &server) = 0;
    virtual void disconnect() = 0;
    virtual bool joinRoom(const ViewerConfig &config) = 0;
    virtual bool requestStream(const std::string &streamId) = 0;
    virtual bool sendAnswer(const std::string &uuid, const std::string &session,
                            const std::string &sdp) = 0;
    virtual bool sendCandidate(const std::string &uuid, const std::string &session,
                               const std::string &candidate, const std::string &mid, int mline) = 0;
    // The salted play id the session sends. Exposed for logging and for the tests.
    [[nodiscard]] virtual std::string plannedPlayId(const std::string &streamId) const = 0;
};

// The production port: wraps versus::signaling::VdoSignaling, the app's only websocket client.
[[nodiscard]] std::unique_ptr<ViewerSignalingPort> makeVdoSignalingPort();

class ViewerSession {
  public:
    // The caller keeps ownership of the port; a null port makes start() fail by name.
    ViewerSession(ViewerSignalingPort *signaling, ViewerConfig config);
    ~ViewerSession();

    ViewerSession(const ViewerSession &) = delete;
    ViewerSession &operator=(const ViewerSession &) = delete;

    // Connects, joins the room and sends the play. False with `error` set when signalling refuses or
    // the config is unusable; state() is then Failed.
    bool start(std::string *error = nullptr);
    // Safe before start and safe twice. Leaves the peer connection closed.
    void stop();

    [[nodiscard]] ViewerState state() const;
    [[nodiscard]] std::string lastError() const;
    [[nodiscard]] ViewerCodec codec() const;
    // The receive video track, once the answer has created it; null before that.
    [[nodiscard]] std::shared_ptr<rtc::Track> videoTrack() const;
    // The receive audio track (Opus), once the answer has created it; null before that. The worker
    // depacketizes it with rtc::OpusRtpDepacketizer, which is AudioRtpDepacketizer<48000>.
    [[nodiscard]] std::shared_ptr<rtc::Track> audioTrack() const;
    // The negotiated audio MID and the opus/48000/2 payload type the offer named, or empty/-1 when
    // the offer carried no audio.
    [[nodiscard]] std::string audioMid() const;
    [[nodiscard]] int audioPayloadType() const;
    // The negotiated video MID the alpha announcement names (a=mid of the first m=video section).
    [[nodiscard]] std::string videoMid() const;
    // True once the publisher's announcement was acknowledged; false when it never came.
    [[nodiscard]] bool alphaAcknowledged() const;
    [[nodiscard]] const PackedAlphaMeta &alphaMeta() const;
    // The decode size the publisher announced, or 0 when it announced none.
    [[nodiscard]] int announcedDisplayWidth() const;
    [[nodiscard]] int announcedDisplayHeight() const;

    // Fired on the signalling thread when the video track arrives, with the codec already mapped.
    void setOnVideoTrack(std::function<void()> callback);
    // Fired on the signalling thread when the audio track arrives. A viewer answers audio recvonly,
    // so an audio-first track is expected and must not be taken for the video track.
    void setOnAudioTrack(std::function<void()> callback);

    // Called when the data channel opens: sends the packed-alpha announcement for videoMid().
    // Returns the message it sent, empty when there is nothing to announce yet.
    std::string onDataChannelOpen();
    // Handles one data-channel message; returns an acknowledgement to send, or empty.
    std::string handleDataChannelMessage(std::string_view text);

    // Test seam in place of a live data channel: returns false when the send failed.
    void setDataChannelSenderForTesting(std::function<bool(std::string_view)> sender);

  private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

// Installs rtc::RtcpReceivingSession on the track, then runs `installMediaHandler`. That order is
// the contract: attach() preserves the previous handler and dispatches the chain tail first, so an
// RTCP session installed afterwards would replace the media handler instead of trailing it.
void installViewerReceivePath(rtc::Track &track,
                              const std::function<void(rtc::Track &)> &installMediaHandler);

}  // namespace versus::receiver

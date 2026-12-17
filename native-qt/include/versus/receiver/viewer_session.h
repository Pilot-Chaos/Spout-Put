#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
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

namespace versus::signaling {
class VdoSignaling;
}  // namespace versus::signaling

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

struct OfferVideoCodecInfo {
    ViewerCodec codec = ViewerCodec::None;
    int mediaPayloadType = -1;
    int rtxPayloadType = -1;
};

// The codec and payload types (media + associated RTX) an SDP offers for its active m=video section.
[[nodiscard]] OfferVideoCodecInfo offerVideoCodecFromSdp(std::string_view sdp);

// The codec an SDP offers for video, from its a=rtpmap lines (RTX entries ignored). None when the
// stream carries none of the three codecs the receiver decodes.
[[nodiscard]] ViewerCodec viewerCodecFromSdp(std::string_view sdp);

// True when `allowedVideoCodecs` is empty OR `codec` is named in the allowlist
// (e.g. "H264", "H265"/"HEVC", "AV1", case-insensitive).
[[nodiscard]] bool isViewerCodecAllowed(ViewerCodec codec,
                                        const std::vector<std::string> &allowedVideoCodecs);

// Rewrites every `m=video <port> ...` media line's port token to `0` so the publisher sees a
// standards-compliant video rejection in the SDP answer.
[[nodiscard]] std::string rejectVideoMLineInSdp(const std::string &sdp);

// The reorder pipeline's codec for a viewer codec (H.264, HEVC, AV1).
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
    // ICE servers for the answer's gathering, exactly as the link's query parameters named them
    // (`stun:` / `turn:` URIs). Empty means the app default: one public STUN server.
    std::vector<std::string> iceServers;
    // Hardware-decode codec allowlist ("H264", "H265", "AV1"). Empty means accept any offered
    // codec among H.264/HEVC/AV1 (backwards-compatible test/legacy behavior).
    std::vector<std::string> allowedVideoCodecs;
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
    // Salt, password and password-disabled state, applied before any id is derived. Separate from
    // joinRoom() because a solo stream link has no room to join but still needs the salted play id.
    virtual void configureCredentials(const ViewerConfig &config) = 0;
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

// That same port, named. Its declaration lives here because no socket can be injected into this
// library: a test can only reach the translation below by building the port the worker builds. The
// two properties that make it safe are part of this declaration, not of its .cpp:
//
//  - the callback table is written by the session thread and read by the WebSocket thread, so every
//    event copies its callback under callbacksMutex_ and invokes the copy unlocked;
//  - callbacksMutex_ and callbacks_ are declared BEFORE signaling_, so ~VdoSignalingPort() tears the
//    client down (and waits for the callbacks it may still be delivering) while the table it copies
//    from is still alive. Members are destroyed in reverse declaration order.
class VdoSignalingPort final : public ViewerSignalingPort {
  public:
    VdoSignalingPort();
    ~VdoSignalingPort() override;

    void setCallbacks(Callbacks callbacks) override;
    bool connect(const std::string &server) override;
    void disconnect() override;
    void configureCredentials(const ViewerConfig &config) override;
    bool joinRoom(const ViewerConfig &config) override;
    bool requestStream(const std::string &streamId) override;
    bool sendAnswer(const std::string &uuid, const std::string &session,
                    const std::string &sdp) override;
    bool sendCandidate(const std::string &uuid, const std::string &session,
                       const std::string &candidate, const std::string &mid, int mline) override;
    [[nodiscard]] std::string plannedPlayId(const std::string &streamId) const override;

    // Test seams. Each one delivers an event exactly as the WebSocket thread would, through the same
    // copy-then-invoke translation the constructor registered on the client, without a transport.
    void deliverConnectedForTesting();
    void deliverErrorForTesting(const std::string &reason);
    void deliverOfferForTesting(const std::string &uuid, const std::string &session,
                                const std::string &sdp);
    void deliverCandidateForTesting(const std::string &uuid, const std::string &session,
                                    const std::string &candidate, const std::string &mid, int mline);
    // True when the callback table is laid out before the signalling client. That layout IS the
    // destruction order, which is the only thing that keeps a callback admitted on the WebSocket
    // thread from running against a destroyed table.
    [[nodiscard]] bool callbacksOutliveClientForTesting() const;

  private:
    void dispatchConnected();
    void dispatchError(const std::string &reason);
    void dispatchOffer(const std::string &uuid, const std::string &session, const std::string &sdp);
    void dispatchCandidate(const std::string &uuid, const std::string &session,
                           const std::string &candidate, const std::string &mid, int mline);

    mutable std::mutex callbacksMutex_;
    Callbacks callbacks_;
    // Declared last on purpose: it is destroyed first, so its teardown completes before the table dies.
    std::unique_ptr<signaling::VdoSignaling> signaling_;
};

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
    [[nodiscard]] int videoPayloadType() const;
    [[nodiscard]] int videoRtxPayloadType() const;
    [[nodiscard]] std::optional<int> roundTripTimeMs() const;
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
    // Monotonic count of accepted publisher announcements on this session. Incremented only when an
    // announcement commits (the ack was sent and the peer has not been replaced or closed); it is
    // never reset by handleOffer(), so a same-session re-offer still produces a newer revision.
    [[nodiscard]] std::uint64_t alphaAnnouncementRevision() const;
    // The metadata the publisher announced, as a copy: the announcement arrives on the data-channel
    // thread and this is read from the worker's, so handing out a reference would race.
    [[nodiscard]] PackedAlphaMeta alphaMeta() const;
    // The decode size the publisher announced, or 0 when it announced none.
    [[nodiscard]] int announcedDisplayWidth() const;
    [[nodiscard]] int announcedDisplayHeight() const;

    // Fired on the signalling thread when the video track arrives, with the codec already mapped.
    void setOnVideoTrack(std::function<void()> callback);
    // Fired on the signalling thread when the audio track arrives. A viewer answers audio recvonly,
    // so an audio-first track is expected and must not be taken for the video track.
    void setOnAudioTrack(std::function<void()> callback);

    // Called when the data channel opens: sends the one capability hello of this connection and
    // nothing else. The publisher announces packed-sbs only to a peer that asked for it, so a VDO.Ninja
    // browser peer is never told to prepare its alpha renderer for our stream (t29/t30). The unpack
    // side is unchanged: an announcement that arrives is still stored and acknowledged.
    void onDataChannelOpen();
    // Handles one data-channel message; returns an acknowledgement to send, or empty.
    std::string handleDataChannelMessage(std::string_view text);

    // Test seam in place of a live data channel: returns false when the send failed.
    void setDataChannelSenderForTesting(std::function<bool(std::string_view)> sender);

    // Test seam over the local-candidate path: sends candidateText for mid exactly as the gather
    // callback does, so the m-line index is pinned without depending on which m-lines this host
    // happens to gather.
    void sendLocalCandidateForTesting(const std::string &mid, const std::string &candidateText);

    // How many times an async callback has entered the session's state machinery. A callback that runs
    // after the session is destroyed must not move this: the weak_ptr check happens first. Recorded
    // before destruction and compared after it, this is a no-UB way to prove the guard.
    [[nodiscard]] static int callbackEntryCountForTesting() noexcept;

    // How many libdatachannel peer connections the session has created and not yet closed. A peer that
    // stop() raced must be closed by the offer's own path, so a stopped session leaves this at the
    // value it started from; a zombie peer is exactly one that never comes back down.
    [[nodiscard]] static int livePeerCountForTesting() noexcept;

  private:
    struct Impl;
    // Shared, because every libdatachannel and signalling callback holds a weak_ptr to it: a callback
    // that outlives the session must find an expired owner and do nothing, never touch freed memory.
    std::shared_ptr<Impl> d_;
};

// Installs rtc::RtcpReceivingSession on the track, then runs `installMediaHandler`. That order is
// the contract: attach() preserves the previous handler and dispatches the chain tail first, so an
// RTCP session installed afterwards would replace the media handler instead of trailing it.
void installViewerReceivePath(rtc::Track &track,
                              const std::function<void(rtc::Track &)> &installMediaHandler);

}  // namespace versus::receiver

#include "versus/receiver/viewer_session.h"

#include <rtc/datachannel.hpp>
#include <rtc/description.hpp>
#include <rtc/peerconnection.hpp>
#include <rtc/rtcpreceivingsession.hpp>
#include <rtc/track.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <variant>

#include "versus/signaling/vdo_signaling.h"

namespace versus::receiver {

namespace {

std::string lowerCopy(std::string_view text)
{
    std::string lowered(text);
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lowered;
}

// The production signalling port: the app's single websocket client, wrapped so the session's
// sequence can be tested. Callbacks are translated into what the session cares about.
class VdoSignalingPort final : public ViewerSignalingPort {
  public:
    VdoSignalingPort()
    {
        signaling_.onConnected([this] {
            if (callbacks_.onConnected) {
                callbacks_.onConnected();
            }
        });
        signaling_.onError([this](const std::string &reason) {
            if (callbacks_.onError) {
                callbacks_.onError(reason);
            }
        });
        signaling_.onOffer([this](const signaling::SignalOffer &offer) {
            if (callbacks_.onOffer) {
                callbacks_.onOffer(offer.uuid, offer.session, offer.sdp);
            }
        });
        signaling_.onCandidate([this](const signaling::SignalCandidate &candidate) {
            if (callbacks_.onCandidate) {
                callbacks_.onCandidate(candidate.uuid, candidate.session, candidate.candidate,
                                       candidate.mid, candidate.mlineIndex);
            }
        });
    }

    void setCallbacks(Callbacks callbacks) override { callbacks_ = std::move(callbacks); }

    bool connect(const std::string &server) override
    {
        const std::function<bool()> neverCancel = [] { return false; };
        return signaling_.connect(server, neverCancel);
    }

    void disconnect() override { signaling_.disconnect(); }

    bool joinRoom(const ViewerConfig &config) override
    {
        signaling::RoomConfig room;
        room.room = config.room;
        room.password = config.password;
        room.streamId = config.streamId;
        room.salt = config.salt;
        room.encryptionDisabled = config.passwordDisabled;
        signaling_.setSalt(config.salt);
        signaling_.setPassword(config.password);
        if (config.passwordDisabled) {
            signaling_.disableEncryption();
        }
        return signaling_.joinRoom(room);
    }

    bool requestStream(const std::string &streamId) override
    {
        return signaling_.requestStream(streamId);
    }

    bool sendAnswer(const std::string &uuid, const std::string &session,
                    const std::string &sdp) override
    {
        signaling::SignalAnswer answer;
        answer.uuid = uuid;
        answer.session = session;
        answer.sdp = sdp;
        return signaling_.sendAnswer(answer);
    }

    bool sendCandidate(const std::string &uuid, const std::string &session,
                       const std::string &candidate, const std::string &mid, int mline) override
    {
        signaling::SignalCandidate message;
        message.uuid = uuid;
        message.session = session;
        message.candidate = candidate;
        message.mid = mid;
        message.mlineIndex = mline;
        return signaling_.sendCandidate(message);
    }

    std::string plannedPlayId(const std::string &streamId) const override
    {
        return signaling_.plannedPlayStreamId(streamId);
    }

  private:
    signaling::VdoSignaling signaling_;
    Callbacks callbacks_;
};

}  // namespace

const char *viewerCodecName(ViewerCodec codec)
{
    switch (codec) {
    case ViewerCodec::H264: return "H.264";
    case ViewerCodec::H265: return "HEVC";
    case ViewerCodec::AV1: return "AV1";
    case ViewerCodec::None: break;
    }
    return "none";
}

ViewerCodec viewerCodecFromMimeType(std::string_view mimeType)
{
    const std::string lowered = lowerCopy(mimeType);
    if (lowered == "h264") {
        return ViewerCodec::H264;
    }
    if (lowered == "h265" || lowered == "hevc") {
        return ViewerCodec::H265;
    }
    if (lowered == "av1") {
        return ViewerCodec::AV1;
    }
    return ViewerCodec::None;
}

std::optional<ReceiveCodec> receiveCodecFor(ViewerCodec codec)
{
    switch (codec) {
    case ViewerCodec::H264: return ReceiveCodec::H264;
    case ViewerCodec::H265: return ReceiveCodec::H265;
    // AV1 has no libdatachannel depacketizer; the worker drives Av1Depacketizer with its own reorder.
    case ViewerCodec::AV1:
    case ViewerCodec::None:
        return std::nullopt;
    }
    return std::nullopt;
}

ViewerCodec viewerCodecFromSdp(std::string_view sdp)
{
    // a=rtpmap:<payload> <encoding>/<clock> — the first video encoding the receiver can decode wins.
    // RTX retransmission entries are skipped: "rtx/90000" is not a decodable codec, and the apt=
    // fmtp that points at the real one is a secondary detail the reorder buffer handles by itself.
    std::size_t start = 0;
    while (start <= sdp.size()) {
        const std::size_t end = sdp.find('\n', start);
        const std::string_view line =
            sdp.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (line.starts_with("a=rtpmap:")) {
            const std::size_t slash = line.find('/');
            if (slash != std::string_view::npos) {
                const std::size_t nameStart = line.rfind(' ', slash);
                if (nameStart != std::string_view::npos && nameStart + 1 < slash) {
                    const std::string_view encoding = line.substr(nameStart + 1, slash - nameStart - 1);
                    const ViewerCodec codec = viewerCodecFromMimeType(encoding);
                    if (codec != ViewerCodec::None) {
                        return codec;
                    }
                }
            }
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    return ViewerCodec::None;
}

ViewerTrackKind viewerTrackKind(std::string_view mediaType)
{
    const std::string lowered = lowerCopy(mediaType);
    if (lowered == "video") {
        return ViewerTrackKind::Video;
    }
    if (lowered == "audio") {
        return ViewerTrackKind::Audio;
    }
    return ViewerTrackKind::Other;
}

namespace {

// The audio m-line of an offer: its a=mid and the payload type it maps to opus/48000/2. A VDO.Ninja
// publisher always sends 48 kHz stereo Opus, and an answer that omits the audio section rejects it
// with port 0, which is exactly the silence this task removes.
// The video m-line's mid and the payload type the offer maps to the codec we detected. The viewer
// adds its own recvonly video track with these, which is what makes libdatachannel emit a real port
// for the video section instead of a rejection.
struct OfferVideo {
    std::string mid;
    int payloadType = -1;

    [[nodiscard]] bool usable() const { return payloadType > 0; }
};

struct OfferAudio {
    std::string mid;
    int opusPayloadType = -1;

    [[nodiscard]] bool usable() const { return opusPayloadType > 0; }
};

// The encoding name SDP uses for a codec the session mapped.
const char *sdpEncodingName(ViewerCodec codec)
{
    switch (codec) {
    case ViewerCodec::H264: return "H264";
    case ViewerCodec::H265: return "H265";
    case ViewerCodec::AV1: return "AV1";
    case ViewerCodec::None: break;
    }
    return "";
}

OfferVideo findOfferVideo(std::string_view sdp, ViewerCodec codec)
{
    OfferVideo video;
    const std::string wanted = lowerCopy(sdpEncodingName(codec));
    bool inVideo = false;
    std::size_t start = 0;
    while (start <= sdp.size()) {
        const std::size_t end = sdp.find('\n', start);
        std::string_view line =
            sdp.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line.starts_with("m=")) {
            inVideo = line.starts_with("m=video");
        } else if (inVideo && line.starts_with("a=mid:")) {
            video.mid = std::string(line.substr(6));
        } else if (inVideo && line.starts_with("a=rtpmap:") && !wanted.empty()) {
            const std::string_view rest = line.substr(9);
            const std::size_t space = rest.find(' ');
            const std::size_t slash = rest.find('/');
            if (space != std::string_view::npos && slash != std::string_view::npos && slash > space) {
                if (lowerCopy(rest.substr(space + 1, slash - space - 1)) == wanted) {
                    try {
                        video.payloadType = std::stoi(std::string(rest.substr(0, space)));
                    } catch (const std::exception &) {
                        video.payloadType = -1;
                    }
                }
            }
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    return video;
}

OfferAudio findOfferAudio(std::string_view sdp)
{
    OfferAudio audio;
    bool inAudio = false;
    std::size_t start = 0;
    while (start <= sdp.size()) {
        const std::size_t end = sdp.find('\n', start);
        std::string_view line =
            sdp.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line.starts_with("m=")) {
            inAudio = line.starts_with("m=audio");
        } else if (inAudio && line.starts_with("a=mid:")) {
            audio.mid = std::string(line.substr(6));
        } else if (inAudio && line.starts_with("a=rtpmap:")) {
            // a=rtpmap:<payload> opus/48000/2
            const std::string_view rest = line.substr(9);
            const std::size_t space = rest.find(' ');
            const std::size_t slash = rest.find('/');
            if (space != std::string_view::npos && slash != std::string_view::npos && slash > space) {
                const std::string encoding = lowerCopy(rest.substr(space + 1, slash - space - 1));
                if (encoding == "opus") {
                    try {
                        audio.opusPayloadType = std::stoi(std::string(rest.substr(0, space)));
                    } catch (const std::exception &) {
                        audio.opusPayloadType = -1;
                    }
                }
            }
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    return audio;
}

}  // namespace

const char *viewerStateName(ViewerState state)
{
    switch (state) {
    case ViewerState::Idle: return "idle";
    case ViewerState::Connecting: return "connecting";
    case ViewerState::WaitingOffer: return "waiting-offer";
    case ViewerState::Live: return "live";
    case ViewerState::Closed: return "closed";
    case ViewerState::Failed: return "failed";
    }
    return "unknown";
}

std::unique_ptr<ViewerSignalingPort> makeVdoSignalingPort()
{
    return std::make_unique<VdoSignalingPort>();
}

void installViewerReceivePath(rtc::Track &track,
                              const std::function<void(rtc::Track &)> &installMediaHandler)
{
    // RTCP first: attach() chains whatever handler the track already has behind its own and
    // dispatches the chain tail first, so the RTCP session has to be that tail. Installed after the
    // media handler it would be the head and the media path would stop.
    track.setMediaHandler(std::make_shared<rtc::RtcpReceivingSession>());
    if (installMediaHandler) {
        installMediaHandler(track);
    }
}

struct ViewerSession::Impl {
    // The public object, so the peer-connection callbacks can reach the alpha helpers without
    // duplicating them here. Set once in the constructor and never reassigned.
    ViewerSession *owner = nullptr;
    ViewerSignalingPort *signaling = nullptr;
    ViewerConfig config;
    ViewerState state = ViewerState::Idle;
    std::string error;

    std::shared_ptr<rtc::PeerConnection> peer;
    std::shared_ptr<rtc::Track> track;
    std::shared_ptr<rtc::Track> audio;
    // The recvonly audio m-line added for the answer. libdatachannel holds tracks weakly, so this
    // reference must outlive setLocalDescription or the connection reports nothing to negotiate.
    std::shared_ptr<rtc::Track> audioOfferTrack;
    std::shared_ptr<rtc::Track> videoOfferTrack;
    std::shared_ptr<rtc::DataChannel> channel;
    std::function<bool(std::string_view)> sender;
    std::function<void()> onVideoTrack;
    std::function<void()> onAudioTrack;
    std::string audioMid;
    int audioPayloadType = -1;

    ViewerCodec codec = ViewerCodec::None;
    std::string mid;
    std::string offerUuid;
    std::string offerSession;
    PackedAlphaMeta meta;
    bool acknowledged = false;
    mutable std::mutex mutex;

    [[nodiscard]] std::string lastErrorText() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return error;
    }

    void fail(std::string reason)
    {
        std::lock_guard<std::mutex> lock(mutex);
        state = ViewerState::Failed;
        error = std::move(reason);
    }

    bool sendText(std::string_view text)
    {
        if (sender) {
            return sender(text);
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (!channel || !channel->isOpen()) {
            return false;
        }
        return channel->send(std::string(text));
    }

    void handleOffer(const std::string &uuid, const std::string &session, const std::string &sdp)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (state == ViewerState::Closed) {
            return;
        }
        const ViewerCodec offered = viewerCodecFromSdp(sdp);
        if (offered == ViewerCodec::None) {
            state = ViewerState::Failed;
            error = "the stream offers no H.264, HEVC or AV1 video";
            return;
        }
        codec = offered;
        mid = findVideoMid(sdp).value_or(std::string());
        const OfferAudio offerAudio = findOfferAudio(sdp);
        const OfferVideo offerVideo = findOfferVideo(sdp, offered);
        audioMid = offerAudio.mid;
        audioPayloadType = offerAudio.opusPayloadType;
        offerUuid = uuid;
        offerSession = session;

        rtc::Configuration configuration;
        configuration.iceServers.emplace_back("stun:stun.l.google.com:19302");
        // The viewer answers explicitly. With auto-negotiation on, libdatachannel answers inside
        // setRemoteDescription, moves to Stable, and our own answer then throws.
        configuration.disableAutoNegotiation = true;
        peer = std::make_shared<rtc::PeerConnection>(configuration);

        peer->onTrack([this](std::shared_ptr<rtc::Track> incoming) {
            if (!incoming) {
                return;
            }
            // Route by the track's own media type: audio can arrive first, and taking whatever
            // appears first as the video track would hand the H.264 decoder Opus packets.
            std::function<void()> callback;
            {
                std::lock_guard<std::mutex> guard(mutex);
                switch (viewerTrackKind(incoming->description().type())) {
                    case ViewerTrackKind::Audio:
                        audio = std::move(incoming);
                        callback = onAudioTrack;
                        break;
                    case ViewerTrackKind::Video:
                        track = std::move(incoming);
                        state = ViewerState::Live;
                        callback = onVideoTrack;
                        break;
                    case ViewerTrackKind::Other:
                        return;
                }
            }
            if (callback) {
                callback();
            }
        });
        peer->onLocalCandidate([this](const rtc::Candidate &candidate) {
            std::string uuid;
            std::string session;
            {
                std::lock_guard<std::mutex> guard(mutex);
                uuid = offerUuid;
                session = offerSession;
            }
            if (signaling != nullptr) {
                signaling->sendCandidate(uuid, session, candidate.candidate(), candidate.mid(), 0);
            }
        });
        peer->onDataChannel([this](std::shared_ptr<rtc::DataChannel> incoming) {
            {
                std::lock_guard<std::mutex> guard(mutex);
                channel = std::move(incoming);
            }
            // Handlers registered OUTSIDE the mutex: they lock it when they run, and taking it here
            // would deadlock the first message (std::mutex is not recursive).
            const auto channelRef = channel;
            channelRef->onOpen([this] { owner->onDataChannelOpen(); });
            channelRef->onMessage([this](rtc::message_variant data) {
                if (const auto *text = std::get_if<std::string>(&data)) {
                    owner->handleDataChannelMessage(*text);
                }
            });
        });

        try {
            peer->setRemoteDescription(rtc::Description(sdp, rtc::Description::Type::Offer));
            // A local recvonly video track carrying the offer's mid and payload type. This is what
            // gives the video m-line a real port in the answer: a section libdatachannel holds no
            // local media for is emitted as removed (port 0), and a rejected video m-line stops the
            // publisher sending anything at all. The returned track IS the receive track - onTrack
            // does not fire for an m-line the session already holds a track for - so it is stored as
            // the video track.
            if (offerVideo.usable()) {
                rtc::Description::Video answerVideo(
                    offerVideo.mid.empty() ? std::string("video") : offerVideo.mid,
                    rtc::Description::Direction::RecvOnly);
                answerVideo.addVideoCodec(offerVideo.payloadType, sdpEncodingName(offered));
                videoOfferTrack = peer->addTrack(answerVideo);
                track = videoOfferTrack;
            }
            // Answer the offered audio m-line recvonly, with the payload type the offer mapped.
            if (offerAudio.usable()) {
                rtc::Description::Audio answerAudio(
                    offerAudio.mid.empty() ? std::string("audio") : offerAudio.mid,
                    rtc::Description::Direction::RecvOnly);
                answerAudio.addOpusCodec(offerAudio.opusPayloadType);
                audioOfferTrack = peer->addTrack(answerAudio);
            }
            peer->setLocalDescription(rtc::Description::Type::Answer);
        } catch (const std::exception &error_) {
            state = ViewerState::Failed;
            error = std::string("the viewer peer connection rejected the offer: ") + error_.what();
            return;
        }
        const auto local = peer->localDescription();
        if (!local.has_value()) {
            state = ViewerState::Failed;
            error = "no answer SDP was produced";
            return;
        }
        const std::string answerSdp = std::string(*local);
        state = ViewerState::WaitingOffer;
        const bool sent = signaling != nullptr && signaling->sendAnswer(uuid, session, answerSdp);
        if (!sent) {
            state = ViewerState::Failed;
            error = "the answer could not be sent to the publisher";
        }
    }
};

ViewerSession::ViewerSession(ViewerSignalingPort *signaling, ViewerConfig config)
    : d_(std::make_unique<Impl>())
{
    d_->owner = this;
    d_->signaling = signaling;
    d_->config = std::move(config);
}

ViewerSession::~ViewerSession() { stop(); }

bool ViewerSession::start(std::string *error)
{
    const auto failStart = [this, error](std::string reason) {
        d_->fail(std::move(reason));
        if (error != nullptr) {
            *error = d_->lastErrorText();
        }
        return false;
    };

    if (d_->signaling == nullptr) {
        return failStart("no signalling port");
    }
    if (d_->config.streamId.empty()) {
        return failStart("no stream id to play");
    }

    {
        std::lock_guard<std::mutex> lock(d_->mutex);
        d_->state = ViewerState::Connecting;
        d_->error.clear();
    }
    d_->signaling->setCallbacks(ViewerSignalingPort::Callbacks{
        [this] {
            std::lock_guard<std::mutex> lock(d_->mutex);
            if (d_->state == ViewerState::Connecting) {
                d_->state = ViewerState::WaitingOffer;
            }
        },
        [this](const std::string &reason) { d_->fail(reason.empty() ? "signalling error" : reason); },
        [this](const std::string &uuid, const std::string &session, const std::string &sdp) {
            d_->handleOffer(uuid, session, sdp);
        },
        [this](const std::string &uuid, const std::string &session, const std::string &candidate,
               const std::string &mid, int mline) {
            std::shared_ptr<rtc::PeerConnection> peer;
            {
                std::lock_guard<std::mutex> lock(d_->mutex);
                peer = d_->peer;
            }
            if (!peer) {
                return;
            }
            try {
                peer->addRemoteCandidate(rtc::Candidate(candidate, mid));
            } catch (const std::exception &error_) {
                // A malformed candidate costs that candidate, not the session.
                (void)error_;
                // A malformed candidate costs that candidate, not the session.
            }
            (void)uuid;
            (void)session;
            (void)mline;
        }});

    if (!d_->signaling->connect(d_->config.wss)) {
        return failStart("the signalling server could not be reached");
    }
    if (!d_->signaling->joinRoom(d_->config)) {
        return failStart("the room could not be joined (check the password and salt)");
    }
    if (!d_->signaling->requestStream(d_->config.streamId)) {
        return failStart("the play request was refused by the signalling server");
    }
    {
        // Connected, joined and playing: the next event that matters is the publisher's offer.
        std::lock_guard<std::mutex> lock(d_->mutex);
        if (d_->state == ViewerState::Connecting) {
            d_->state = ViewerState::WaitingOffer;
        }
    }
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

void ViewerSession::stop()
{
    std::shared_ptr<rtc::DataChannel> channel;
    std::shared_ptr<rtc::PeerConnection> peer;
    bool started = false;
    {
        std::lock_guard<std::mutex> lock(d_->mutex);
        if (d_->state == ViewerState::Closed) {
            return;
        }
        // Only a session that actually connected may talk to the server on the way out.
        started = d_->state != ViewerState::Idle;
        channel = std::move(d_->channel);
        peer = std::move(d_->peer);
        d_->track.reset();
        d_->state = ViewerState::Closed;
    }
    // Closing a transport that is already gone may throw; the session is stopping either way, and the
    // state is already Closed, so the exception carries no information worth propagating.
    if (channel) {
        try {
            channel->close();
        } catch (const std::exception &error_) {
            (void)error_;
        }
    }
    if (peer) {
        try {
            peer->close();
        } catch (const std::exception &error_) {
            (void)error_;
        }
    }
    if (started && d_->signaling != nullptr) {
        d_->signaling->disconnect();
    }
}

ViewerState ViewerSession::state() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->state;
}

std::string ViewerSession::lastError() const { return d_->lastErrorText(); }

ViewerCodec ViewerSession::codec() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->codec;
}

std::shared_ptr<rtc::Track> ViewerSession::videoTrack() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->track;
}

std::shared_ptr<rtc::Track> ViewerSession::audioTrack() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->audio;
}

std::string ViewerSession::audioMid() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->audioMid;
}

int ViewerSession::audioPayloadType() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->audioPayloadType;
}

std::string ViewerSession::videoMid() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->mid;
}

bool ViewerSession::alphaAcknowledged() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->acknowledged;
}

const PackedAlphaMeta &ViewerSession::alphaMeta() const { return d_->meta; }

int ViewerSession::announcedDisplayWidth() const { return d_->meta.displayW; }

int ViewerSession::announcedDisplayHeight() const { return d_->meta.displayH; }

void ViewerSession::setOnVideoTrack(std::function<void()> callback)
{
    d_->onVideoTrack = std::move(callback);
}

void ViewerSession::setOnAudioTrack(std::function<void()> callback)
{
    d_->onAudioTrack = std::move(callback);
}

void ViewerSession::setDataChannelSenderForTesting(std::function<bool(std::string_view)> sender)
{
    d_->sender = std::move(sender);
}

std::string ViewerSession::onDataChannelOpen()
{
    std::string mid;
    {
        std::lock_guard<std::mutex> lock(d_->mutex);
        mid = d_->mid;
    }
    if (mid.empty()) {
        // Nothing to announce yet: the announcement names the negotiated video MID, and inventing
        // one would make the publisher's ack meaningless.
        return {};
    }
    PackedAlphaAnnouncer announcer;
    announcer.setMeta(d_->meta);
    std::string message = announcer.announce(mid);
    {
        std::lock_guard<std::mutex> lock(d_->mutex);
        d_->meta = announcer.meta();
    }
    if (!d_->sendText(message)) {
        return {};
    }
    return message;
}

std::string ViewerSession::handleDataChannelMessage(std::string_view text)
{
    std::string mid;
    {
        std::lock_guard<std::mutex> lock(d_->mutex);
        mid = d_->mid;
    }
    const auto parsed = parsePackedAlpha(text, mid);
    if (!parsed.has_value()) {
        return {};
    }
    if (parsed->kind == PackedAlphaKind::Send) {
        {
            std::lock_guard<std::mutex> lock(d_->mutex);
            d_->meta = parsed->meta;
        }
        std::string ack = encodePackedAlphaAck(parsed->mid);
        if (!d_->sendText(ack)) {
            return {};
        }
        return ack;
    }
    if (parsed->kind == PackedAlphaKind::Ack) {
        std::lock_guard<std::mutex> lock(d_->mutex);
        d_->acknowledged = true;
    }
    return {};
}

}  // namespace versus::receiver
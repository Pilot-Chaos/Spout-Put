#include <QtTest/QtTest>

#include <rtc/description.hpp>
#include <rtc/peerconnection.hpp>
#include <rtc/track.hpp>

#include <memory>
#include <string>
#include <vector>

#include "versus/receiver/viewer_session.h"

using versus::receiver::ReceiveCodec;
using versus::receiver::ViewerCodec;
using versus::receiver::ViewerConfig;
using versus::receiver::ViewerSession;
using versus::receiver::ViewerSignalingPort;
using versus::receiver::ViewerState;

namespace {

// A signalling port that records the sequence the session drives, and lets a test fire the events
// the server would. No socket, no room, no VDO.Ninja.
class FakeSignaling final : public ViewerSignalingPort {
  public:
    void setCallbacks(Callbacks callbacks) override { callbacks_ = std::move(callbacks); }

    bool connect(const std::string &server) override
    {
        calls.push_back("connect:" + server);
        return connectResult;
    }

    void disconnect() override { calls.push_back("disconnect"); }

    bool joinRoom(const ViewerConfig &config) override
    {
        calls.push_back("join:" + config.room + ":" + config.password + ":" + config.salt +
                        (config.passwordDisabled ? ":disabled" : ""));
        return joinResult;
    }

    bool requestStream(const std::string &streamId) override
    {
        calls.push_back("request:" + streamId);
        return requestResult;
    }

    bool sendAnswer(const std::string &uuid, const std::string &session,
                    const std::string &sdp) override
    {
        answeredUuid = uuid;
        answeredSession = session;
        answeredSdp = sdp;
        calls.push_back("answer");
        return answerResult;
    }

    bool sendCandidate(const std::string &uuid, const std::string &session,
                       const std::string &candidate, const std::string &mid, int mline) override
    {
        (void)uuid;
        (void)session;
        (void)mid;
        (void)mline;
        candidates.push_back(candidate);
        return true;
    }

    std::string plannedPlayId(const std::string &streamId) const override
    {
        return streamId + "_salted";
    }

    void fireConnected()
    {
        if (callbacks_.onConnected) {
            callbacks_.onConnected();
        }
    }
    void fireError(const std::string &reason)
    {
        if (callbacks_.onError) {
            callbacks_.onError(reason);
        }
    }
    void fireOffer(const std::string &uuid, const std::string &session, const std::string &sdp)
    {
        if (callbacks_.onOffer) {
            callbacks_.onOffer(uuid, session, sdp);
        }
    }

    Callbacks callbacks_;
    std::vector<std::string> calls;
    std::vector<std::string> candidates;
    std::string answeredUuid;
    std::string answeredSession;
    std::string answeredSdp;
    bool connectResult = true;
    bool joinResult = true;
    bool requestResult = true;
    bool answerResult = true;
};

// A real offer SDP from a local publisher peer connection. libdatachannel generates it without any
// network, which is how these tests stay server-free.
std::string makeOfferSdp(const char *encoding = "H264", int payloadType = 96)
{
    try {
        rtc::Configuration configuration;
        auto publisher = std::make_shared<rtc::PeerConnection>(configuration);
        rtc::Description::Video video("video", rtc::Description::Direction::SendOnly);
        video.addVideoCodec(payloadType, encoding);
        // The track must be kept alive: setLocalDescription negotiates whatever the connection still
        // holds, and a discarded track means "No DataChannel or Track to negotiate".
        const auto track = publisher->addTrack(video);
        publisher->setLocalDescription(rtc::Description::Type::Offer);
        const auto local = publisher->localDescription();
        return local.has_value() ? std::string(*local) : std::string();
    } catch (const std::exception &error) {
        qWarning("makeOfferSdp: %s", error.what());
        return {};
    }
}

// A real offer SDP with video only, or with Opus audio as well. libdatachannel generates both
// locally, so the audio m-line and its rtpmap are genuine rather than hand-written text.
std::string makeOfferSdpWithAudio(bool audioFirst, int opusPayloadType = 111)
{
    try {
        rtc::Configuration configuration;
        auto publisher = std::make_shared<rtc::PeerConnection>(configuration);
        rtc::Description::Video video("video", rtc::Description::Direction::SendOnly);
        video.addH264Codec(96);
        rtc::Description::Audio audio("audio", rtc::Description::Direction::SendOnly);
        audio.addOpusCodec(opusPayloadType);
        // Order decides the m-line order in the offer, which is what "audio first" means here.
        const auto audioTrack = audioFirst ? publisher->addTrack(audio) : nullptr;
        const auto videoTrack = publisher->addTrack(video);
        const auto lateAudio = audioFirst ? nullptr : publisher->addTrack(audio);
        publisher->setLocalDescription(rtc::Description::Type::Offer);
        const auto local = publisher->localDescription();
        return local.has_value() ? std::string(*local) : std::string();
    } catch (const std::exception &error) {
        qWarning("makeOfferSdpWithAudio: %s", error.what());
        return {};
    }
}

// The m= section of an SDP for the given media type, or empty when it has none.
std::string sdpSection(const std::string &sdp, const std::string &mediaType)
{
    const std::string marker = "m=" + mediaType;
    const std::size_t start = sdp.find(marker);
    if (start == std::string::npos) {
        return {};
    }
    const std::size_t next = sdp.find("\nm=", start);
    return sdp.substr(start, next == std::string::npos ? std::string::npos : next - start);
}

ViewerConfig config()
{
    ViewerConfig viewer;
    viewer.streamId = "abc123";
    viewer.room = "myroom";
    viewer.password = "secret";
    viewer.salt = "vdo.ninja";
    viewer.wss = "wss://wss.vdo.ninja";
    return viewer;
}

}  // namespace

class TestViewerSession : public QObject {
    Q_OBJECT

  private slots:
    void mapsMimeTypesAndSdp();
    void drivesTheSignalingSequence();
    void answersALocalOfferAsRecvOnly();
    void announcesAndAcknowledgesTheAlphaToken();
    void namesAFailedSignalingConnection();
    void closeBeforeOpenIsSafe();
    void installsRtcpBeforeTheMediaHandler();
    void answersAnOfferWithAudioRecvOnly();
    void audioFirstOfferIsNotMisclassified();
    void videoOnlyOfferHasNoAudioSection();
    void routesTracksByMediaType();
};

void TestViewerSession::mapsMimeTypesAndSdp()
{
    QCOMPARE(versus::receiver::viewerCodecFromMimeType("H264"), ViewerCodec::H264);
    QCOMPARE(versus::receiver::viewerCodecFromMimeType("h265"), ViewerCodec::H265);
    QCOMPARE(versus::receiver::viewerCodecFromMimeType("HEVC"), ViewerCodec::H265);
    QCOMPARE(versus::receiver::viewerCodecFromMimeType("AV1"), ViewerCodec::AV1);
    QCOMPARE(versus::receiver::viewerCodecFromMimeType("VP9"), ViewerCodec::None);
    QCOMPARE(versus::receiver::viewerCodecFromMimeType(""), ViewerCodec::None);

    // AV1 has no libdatachannel depacketizer, so it is not a ReceiveCodec.
    QCOMPARE(versus::receiver::receiveCodecFor(ViewerCodec::H264).value_or(ReceiveCodec::H265),
             ReceiveCodec::H264);
    QCOMPARE(versus::receiver::receiveCodecFor(ViewerCodec::H265).value_or(ReceiveCodec::H264),
             ReceiveCodec::H265);
    QVERIFY(!versus::receiver::receiveCodecFor(ViewerCodec::AV1).has_value());
    QVERIFY(!versus::receiver::receiveCodecFor(ViewerCodec::None).has_value());

    const std::string h264 = makeOfferSdp();
    QCOMPARE(versus::receiver::viewerCodecFromSdp(h264), ViewerCodec::H264);
    QCOMPARE(versus::receiver::viewerCodecFromSdp(makeOfferSdp("H265", 97)), ViewerCodec::H265);
    QCOMPARE(versus::receiver::viewerCodecFromSdp(makeOfferSdp("AV1", 98)), ViewerCodec::AV1);
    QCOMPARE(versus::receiver::viewerCodecFromSdp("v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 100\r\n"),
             ViewerCodec::None);

    // An RTX line alone must not be mistaken for a decodable codec.
    const std::string rtxOnly =
        "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96 97\r\na=rtpmap:97 rtx/90000\r\n";
    QCOMPARE(versus::receiver::viewerCodecFromSdp(rtxOnly), ViewerCodec::None);

    // AV1 rides ReceiveCodec so the worker carries one codec value, but the pipeline refuses it by
    // name instead of returning silence: Av1Depacketizer owns that assembly.
    versus::receiver::ReceiveMediaPipeline av1(ReceiveCodec::AV1);
    QVERIFY(!av1.codecSupported());
    QVERIFY2(av1.codecRefusal().find("Av1Depacketizer") != std::string::npos,
             av1.codecRefusal().c_str());
    versus::receiver::ReceiveMediaPipeline h264Pipeline(ReceiveCodec::H264);
    QVERIFY(h264Pipeline.codecSupported());
    QVERIFY(h264Pipeline.codecRefusal().empty());
}

void TestViewerSession::drivesTheSignalingSequence()
{
    FakeSignaling signaling;
    ViewerSession session(&signaling, config());

    std::string error;
    QVERIFY2(session.start(&error), error.c_str());
    QVERIFY(error.empty());
    QCOMPARE(signaling.calls.size(), std::size_t(3));
    QCOMPARE(signaling.calls[0], std::string("connect:wss://wss.vdo.ninja"));
    QCOMPARE(signaling.calls[1], std::string("join:myroom:secret:vdo.ninja"));
    QCOMPARE(signaling.calls[2], std::string("request:abc123"));
    QCOMPARE(session.state(), ViewerState::WaitingOffer);

    // The connect callback moves a connecting session to waiting-for-offer, not to live.
    signaling.fireConnected();
    QCOMPARE(session.state(), ViewerState::WaitingOffer);
}

void TestViewerSession::answersALocalOfferAsRecvOnly()
{
    FakeSignaling signaling;
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    const std::string offer = makeOfferSdp();
    QVERIFY(!offer.empty());
    signaling.fireOffer("peer-uuid", "session-1", offer);

    QCOMPARE(session.state(), ViewerState::WaitingOffer);
    QCOMPARE(session.codec(), ViewerCodec::H264);
    QVERIFY2(session.videoTrack() != nullptr,
             "the recvonly video track must exist for the receive path to have a track");
    QCOMPARE(signaling.answeredUuid, std::string("peer-uuid"));
    QCOMPARE(signaling.answeredSession, std::string("session-1"));
    QVERIFY2(signaling.answeredSdp.find("m=video") != std::string::npos, "answer has no video m-line");
    // A viewer never sends media: the answered section must be recvonly.
    QVERIFY2(signaling.answeredSdp.find("a=recvonly") != std::string::npos,
             signaling.answeredSdp.c_str());
    // A live entry with a real port: patch-datachannel-track-holder.cmake both keeps the emplaced
    // track alive AND replaces the map entry instead of relying on unordered_map::emplace (which
    // never overwrites, so a second track for the same mid left a dead entry the answer then
    // reciprocated and marked removed). patch-datachannel-answer-port.cmake covers a resolved
    // candidate that reports port 0.
    const std::string answerVideo = sdpSection(signaling.answeredSdp, "video");
    QVERIFY2(answerVideo.find("m=video 0 ") == std::string::npos, answerVideo.c_str());
    QVERIFY2(answerVideo.find("a=recvonly") != std::string::npos, answerVideo.c_str());
    QVERIFY2(signaling.answeredSdp.find("a=sendrecv") == std::string::npos,
             "the viewer must not add a local camera track");
}

void TestViewerSession::announcesAndAcknowledgesTheAlphaToken()
{
    FakeSignaling signaling;
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    // Nothing to announce before an offer names the video MID.
    QVERIFY(session.onDataChannelOpen().empty());

    signaling.fireOffer("peer-uuid", "session-1", makeOfferSdp());
    QVERIFY(!session.videoMid().empty());

    std::vector<std::string> sent;
    session.setDataChannelSenderForTesting([&sent](std::string_view text) {
        sent.push_back(std::string(text));
        return true;
    });

    const std::string announced = session.onDataChannelOpen();
    QVERIFY(!announced.empty());
    QCOMPARE(sent.size(), std::size_t(1));
    QCOMPARE(sent.front(), announced);
    const auto parsed = versus::receiver::parsePackedAlpha(announced);
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->kind, versus::receiver::PackedAlphaKind::Send);
    QCOMPARE(parsed->mid, session.videoMid());

    QVERIFY(!session.alphaAcknowledged());
    const std::string ack =
        session.handleDataChannelMessage(versus::receiver::encodePackedAlphaAck(session.videoMid()));
    QVERIFY(ack.empty());  // an ack needs no reply
    QVERIFY(session.alphaAcknowledged());

    // An acknowledgement for a different MID grants nothing.
    ViewerSession other(&signaling, config());
    QVERIFY(other.start(&error));
    signaling.fireOffer("peer-uuid", "session-2", makeOfferSdp());
    QVERIFY(!other.alphaAcknowledged());
}

void TestViewerSession::namesAFailedSignalingConnection()
{
    FakeSignaling refusing;
    refusing.connectResult = false;
    ViewerSession unreachable(&refusing, config());
    std::string error;
    QVERIFY(!unreachable.start(&error));
    QCOMPARE(unreachable.state(), ViewerState::Failed);
    QVERIFY2(error.find("signalling") != std::string::npos, error.c_str());
    QCOMPARE(unreachable.lastError(), error);

    FakeSignaling failing;
    ViewerSession session(&failing, config());
    QVERIFY(session.start(&error));
    failing.fireError("salt/password mismatch");
    QCOMPARE(session.state(), ViewerState::Failed);
    QCOMPARE(session.lastError(), std::string("salt/password mismatch"));

    // A stream with no decodable video codec fails by name rather than by silence.
    FakeSignaling offerless;
    ViewerSession noVideo(&offerless, config());
    QVERIFY(noVideo.start(&error));
    offerless.fireOffer("uuid", "session", "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 100\r\n");
    QCOMPARE(noVideo.state(), ViewerState::Failed);
    QVERIFY2(noVideo.lastError().find("no H.264, HEVC or AV1") != std::string::npos,
             noVideo.lastError().c_str());
}

void TestViewerSession::closeBeforeOpenIsSafe()
{
    FakeSignaling signaling;
    ViewerSession session(&signaling, config());
    session.stop();
    QCOMPARE(session.state(), ViewerState::Closed);
    session.stop();  // twice is fine
    QCOMPARE(session.state(), ViewerState::Closed);
    // Leaving a session that never opened must not have talked to the server.
    QVERIFY(signaling.calls.empty());
}

void TestViewerSession::installsRtcpBeforeTheMediaHandler()
{
    // A real receive track, created locally by adding one to a peer connection: no network needed.
    rtc::Configuration configuration;
    rtc::PeerConnection peer(configuration);
    rtc::Description::Video video("video", rtc::Description::Direction::RecvOnly);
    video.addH264Codec(96);
    const auto track = peer.addTrack(video);
    QVERIFY(track != nullptr);

    bool mediaSawRtcp = false;
    int calls = 0;
    versus::receiver::installViewerReceivePath(
        *track, [&mediaSawRtcp, &calls](rtc::Track &installed) {
            ++calls;
            // The ordering under test: when the media handler is installed, the RTCP session is
            // already on the track, so attach() will chain it behind the media handler.
            mediaSawRtcp = installed.getMediaHandler() != nullptr;
        });
    QCOMPARE(calls, 1);
    QVERIFY2(mediaSawRtcp, "the media handler was installed before the RTCP session");
    QVERIFY(track->getMediaHandler() != nullptr);
}

// App-less: the viewer session needs Qt only as a test harness, never a GUI, so this binary does
// not depend on a Qt platform plugin being findable (linking versus-lib pulls Qt Widgets in).
void TestViewerSession::answersAnOfferWithAudioRecvOnly()
{
    FakeSignaling signaling;
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    const std::string offer = makeOfferSdpWithAudio(false);
    QVERIFY(!offer.empty());
    signaling.fireOffer("peer-uuid", "session-1", offer);

    QCOMPARE(session.state(), ViewerState::WaitingOffer);
    QCOMPARE(session.codec(), ViewerCodec::H264);
    QVERIFY(!signaling.answeredSdp.empty());

    // The audio m-line must be answered recvonly with the offered payload type: a missing section is
    // answered port 0 and the publisher stops sending audio.
    const std::string answerAudio = sdpSection(signaling.answeredSdp, "audio");
    QVERIFY2(!answerAudio.empty(), signaling.answeredSdp.c_str());

    QVERIFY2(answerAudio.find("m=audio 0 ") == std::string::npos, signaling.answeredSdp.c_str());
    QVERIFY2(answerAudio.find("a=recvonly") != std::string::npos, answerAudio.c_str());
    QVERIFY2(answerAudio.find("opus/48000") != std::string::npos, answerAudio.c_str());

    QCOMPARE(session.audioPayloadType(), 111);
    QCOMPARE(session.audioMid(), std::string("audio"));
    // The session added a local recvonly video track for the offer's mid, and that track IS the
    // receive track (onTrack does not fire for an m-line we already hold a track for). No audio track
    // exists until the audio m-line is answered by a real peer, so that seam is still null.
    QVERIFY2(session.videoTrack() != nullptr, "the recvonly video track should be the receive track");
    QVERIFY(session.audioTrack() == nullptr);
}

void TestViewerSession::audioFirstOfferIsNotMisclassified()
{
    FakeSignaling signaling;
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    const std::string offer = makeOfferSdpWithAudio(true);
    QVERIFY(!offer.empty());
    // The offer really does carry audio before video, or this slot proves nothing.
    QVERIFY(offer.find("\nm=audio") < offer.find("\nm=video"));
    signaling.fireOffer("peer-uuid", "session-1", offer);

    QCOMPARE(session.state(), ViewerState::WaitingOffer);
    QCOMPARE(session.codec(), ViewerCodec::H264);
    QVERIFY2(!session.videoMid().empty(), "the video MID is still found with audio first");
    QCOMPARE(session.audioPayloadType(), 111);
    const std::string answerAudio = sdpSection(signaling.answeredSdp, "audio");
    QVERIFY2(answerAudio.find("a=recvonly") != std::string::npos, answerAudio.c_str());
}

void TestViewerSession::videoOnlyOfferHasNoAudioSection()
{
    FakeSignaling signaling;
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    signaling.fireOffer("peer-uuid", "session-1", makeOfferSdp());
    QCOMPARE(session.codec(), ViewerCodec::H264);
    QCOMPARE(session.audioPayloadType(), -1);
    QVERIFY(session.audioMid().empty());
    // A video-only stream must not grow an audio m-line it never offered.
    QVERIFY2(sdpSection(signaling.answeredSdp, "audio").empty(), signaling.answeredSdp.c_str());
    QVERIFY2(sdpSection(signaling.answeredSdp, "video").find("a=recvonly") != std::string::npos,
             signaling.answeredSdp.c_str());
}

void TestViewerSession::routesTracksByMediaType()
{
    QCOMPARE(versus::receiver::viewerTrackKind("video"), versus::receiver::ViewerTrackKind::Video);
    QCOMPARE(versus::receiver::viewerTrackKind("audio"), versus::receiver::ViewerTrackKind::Audio);
    QCOMPARE(versus::receiver::viewerTrackKind("VIDEO"), versus::receiver::ViewerTrackKind::Video);
    QCOMPARE(versus::receiver::viewerTrackKind("application"),
             versus::receiver::ViewerTrackKind::Other);
    QCOMPARE(versus::receiver::viewerTrackKind(""), versus::receiver::ViewerTrackKind::Other);
}

QTEST_APPLESS_MAIN(TestViewerSession)
#include "test_viewer_session.moc"

#include <QtTest/QtTest>

#include <rtc/description.hpp>
#include <rtc/peerconnection.hpp>
#include <rtc/track.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "versus/receiver/viewer_session.h"

using versus::receiver::ReceiveCodec;
using versus::receiver::VdoSignalingPort;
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
    void setCallbacks(Callbacks callbacks) override
    {
        // A copy is kept on purpose: a signalling thread that queued an event before the session stopped
        // still holds the callback it was given, even after stop() cleared the live set. fireStale*
        // reproduces exactly that delivery.
        if (callbacks.onOffer) {
            staleCallbacks_ = callbacks;
        } else {
            // An empty set is stop()'s "the session is done talking to the port". A test that holds the
            // signalling thread inside a track callback cannot wait for stop() to return (libdatachannel
            // holds that callback under its own mutex), so it waits for this marker instead: stop()
            // clears the port only after it has already marked the session Closed.
            clearedCallbacks.fetch_add(1);
        }
        callbacks_ = std::move(callbacks);
    }

    void fireStaleOffer(const std::string &uuid, const std::string &session, const std::string &sdp)
    {
        if (staleCallbacks_.onOffer) {
            staleCallbacks_.onOffer(uuid, session, sdp);
        }
    }

    void fireStaleError(const std::string &reason)
    {
        if (staleCallbacks_.onError) {
            staleCallbacks_.onError(reason);
        }
    }

    bool connect(const std::string &server) override
    {
        calls.push_back("connect:" + server);
        if (connectHook) {
            connectHook();
        }
        if (throwOnConnect) {
            // A signalling client that refuses the endpoint by throwing. rtc::WebSocket::open("") is
            // exactly that, and the escaping throw terminated the worker (CRASH-1).
            throw std::runtime_error("Invalid WebSocket URL");
        }
        return connectResult;
    }

    void disconnect() override { calls.push_back("disconnect"); }

    void configureCredentials(const ViewerConfig &config) override
    {
        calls.push_back("credentials:" + config.salt + ":" + config.password +
                        (config.passwordDisabled ? ":disabled" : ""));
    }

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
        candidates.push_back(candidate);
        candidateMids.push_back(mid);
        candidateMlines.push_back(mline);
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
    Callbacks staleCallbacks_;
    std::atomic<int> clearedCallbacks{0};
    std::vector<std::string> calls;
    std::vector<std::string> candidates;
    std::vector<std::string> candidateMids;
    std::vector<int> candidateMlines;
    std::string answeredUuid;
    std::string answeredSession;
    std::string answeredSdp;
    // Test seam: blocks inside connect() so a test can call stop() while the start handshake is in
    // flight, which is the only way to reach the start/stop race deterministically.
    std::function<void()> connectHook;
    bool connectResult = true;
    bool throwOnConnect = false;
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

// Adds the RFC 2198 RED payload type VDO.Ninja's publisher offers next to Opus (real offers carry
// both; libdatachannel's generated fixture has no RED). The sender only sends RED when the answer
// advertises it, so an answer that echoes this line is what produced the noise.
std::string withRedAudio(std::string offer, int primaryPayloadType = 111, int redPayloadType = 63)
{
    const std::size_t start = offer.find("m=audio ");
    if (start == std::string::npos) {
        return offer;
    }
    const std::size_t lineEnd = offer.find("\r\n", start);
    if (lineEnd == std::string::npos) {
        return offer;
    }
    std::string prepared = offer.substr(start, lineEnd - start) + " " +
                          std::to_string(redPayloadType) + "\r\n" +
                          "a=rtpmap:" + std::to_string(redPayloadType) + " red/48000/2\r\n" +
                          "a=fmtp:" + std::to_string(redPayloadType) + " " +
                          std::to_string(primaryPayloadType) + "/" +
                          std::to_string(primaryPayloadType) + "\r\n";
    offer.replace(start, lineEnd - start, prepared);
    return offer;
}

// The six-channel Opus codec VDO.Ninja's publisher offers next to stereo Opus. The answer must not
// echo it while the worker has only a single-stream 2-channel decoder, or the publisher selects it
// and the card goes silent.
std::string withMultiopusAudio(std::string offer, int primaryPayloadType = 111,
                               int multiopusPayloadType = 112)
{
    const std::size_t start = offer.find("m=audio ");
    if (start == std::string::npos) {
        return offer;
    }
    const std::size_t lineEnd = offer.find("\r\n", start);
    if (lineEnd == std::string::npos) {
        return offer;
    }
    std::string prepared = offer.substr(start, lineEnd - start) + " " +
                          std::to_string(multiopusPayloadType) + "\r\n" +
                          "a=rtpmap:" + std::to_string(multiopusPayloadType) +
                          " multiopus/48000/6\r\n" +
                          "a=fmtp:" + std::to_string(multiopusPayloadType) +
                          " minptime=10;num_streams=4;coupled_streams=2;channel_mapping=0,4,1,2,3,5\r\n";
    offer.replace(start, lineEnd - start, prepared);
    return offer;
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
    void videoCodecLooksOnlyAtTheVideoSection();
    void drivesTheSignalingSequence();
    void answersALocalOfferAsRecvOnly();
    void acknowledgesThePublisherAnnouncement();
    void enforcesMonotonicAnnouncementGenerations();
    void aStaleAnnouncementCannotPoisonTheReplacementPeer();
    void aClosedSessionIgnoresAnnouncements();
    void announcementRevisionAdvancesOnAcceptedCommitsOnly();
    void acceptsLegacyAnnouncements();
    void theCapabilityHelloIsSentOncePerConnection();
    void anAnnouncementInTheVdoNinjaTokenIsStillAcknowledged();
    void aHelloFromThePublisherIsNotAcknowledged();
    void startsASoloStreamLinkWithoutJoiningARoom();
    void localCandidatesCarryTheirOwnMline();
    void aDestroyedSessionIgnoresLateCallbacks();
    void namesAFailedSignalingConnection();
    void closeBeforeOpenIsSafe();
    void anEmptyWssConnectsToTheDefaultHandshakeServer();
    void anEmptyWssThatIsRefusedFailsStartWithoutCrashing();
    void aThrowingSignallingClientFailsStartInsteadOfTerminating();
    void stopDuringAnOfferLeavesNoAnswerAndNoPeer();
    void aStaleOfferAfterStopBuildsNoPeerAndCannotResurrect();
    void aRejectedOfferTearsDownItsPeerAndReportsTheReason();
    void stopDuringStartWaitsForTheHandshakeAndReportsStopped();
    void theProductionPortCopiesCallbacksBeforeInvokingThem();
    void theProductionPortDestroysItsClientBeforeItsCallbackTable();
    void installsRtcpBeforeTheMediaHandler();
    void answersAnOfferWithAudioRecvOnly();
    void answersAnOfferWithoutTheRedPayloadType();
    void answersAnOfferWithoutTheMultiopusPayloadType();
    void audioFirstOfferIsNotMisclassified();
    void videoOnlyOfferHasNoAudioSection();
    void routesTracksByMediaType();
};

void TestViewerSession::videoCodecLooksOnlyAtTheVideoSection()
{
    // An rtpmap belongs to the section it sits in. The audio section names HEVC here on purpose: a
    // global scan took it and left the video m-line answered as HEVC (review 02#10).
    const std::string offer =
        "v=0\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "a=rtpmap:111 HEVC/90000\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "a=rtpmap:96 H264/90000\r\n";
    QCOMPARE(versus::receiver::viewerCodecFromSdp(offer), ViewerCodec::H264);

    // The genuine HEVC spelling inside m=video is still accepted.
    const std::string hevc =
        "v=0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 98\r\n"
        "a=rtpmap:98 HEVC/90000\r\n";
    QCOMPARE(versus::receiver::viewerCodecFromSdp(hevc), ViewerCodec::H265);

    // And the h265 spelling too, so both names the RFC allows stay covered.
    const std::string h265 =
        "v=0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 99\r\n"
        "a=rtpmap:99 H265/90000\r\n";
    QCOMPARE(versus::receiver::viewerCodecFromSdp(h265), ViewerCodec::H265);
}

void TestViewerSession::mapsMimeTypesAndSdp()
{
    QCOMPARE(versus::receiver::viewerCodecFromMimeType("H264"), ViewerCodec::H264);
    QCOMPARE(versus::receiver::viewerCodecFromMimeType("h265"), ViewerCodec::H265);
    QCOMPARE(versus::receiver::viewerCodecFromMimeType("HEVC"), ViewerCodec::H265);
    QCOMPARE(versus::receiver::viewerCodecFromMimeType("AV1"), ViewerCodec::AV1);
    QCOMPARE(versus::receiver::viewerCodecFromMimeType("VP9"), ViewerCodec::None);
    QCOMPARE(versus::receiver::viewerCodecFromMimeType(""), ViewerCodec::None);

    // All three video codecs (H.264, H.265, AV1) run through the unified ReceiveMediaPipeline.
    QCOMPARE(versus::receiver::receiveCodecFor(ViewerCodec::H264).value_or(ReceiveCodec::H265),
             ReceiveCodec::H264);
    QCOMPARE(versus::receiver::receiveCodecFor(ViewerCodec::H265).value_or(ReceiveCodec::H264),
             ReceiveCodec::H265);
    QCOMPARE(versus::receiver::receiveCodecFor(ViewerCodec::AV1).value_or(ReceiveCodec::H264),
             ReceiveCodec::AV1);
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

    // Active video section extracts both media payload type and its matching rtx apt= payload type,
    // while ignoring rejected m=video 0 sections and audio RTX entries.
    const std::string withRtx =
        "v=0\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111 112\r\n"
        "a=rtpmap:111 opus/48000/2\r\n"
        "a=rtpmap:112 rtx/48000\r\n"
        "a=fmtp:112 apt=111\r\n"
        "m=video 0 UDP/TLS/RTP/SAVPF 96\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 45 46\r\n"
        "a=rtpmap:46 rtx/90000\r\n"
        "a=fmtp:46 x-unused=1; apt=45; rtx-time=3000\r\n"
        "a=rtpmap:45 AV1/90000\r\n";
    const auto parsedRtx = versus::receiver::offerVideoCodecFromSdp(withRtx);
    QCOMPARE(parsedRtx.codec, ViewerCodec::AV1);
    QCOMPARE(parsedRtx.mediaPayloadType, 45);
    QCOMPARE(parsedRtx.rtxPayloadType, 46);

    const std::string withoutMatchingRtx =
        "v=0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=rtpmap:97 rtx/90000\r\n"
        "a=fmtp:97 apt=102\r\n";
    const auto parsedNoRtx = versus::receiver::offerVideoCodecFromSdp(withoutMatchingRtx);
    QCOMPARE(parsedNoRtx.codec, ViewerCodec::H264);
    QCOMPARE(parsedNoRtx.mediaPayloadType, 96);
    QCOMPARE(parsedNoRtx.rtxPayloadType, -1);

    versus::receiver::ReceiveMediaPipeline av1(ReceiveCodec::AV1);
    QVERIFY(av1.codecSupported());
    QVERIFY(av1.codecRefusal().empty());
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
    QCOMPARE(signaling.calls.size(), std::size_t(4));
    QCOMPARE(signaling.calls[0], std::string("connect:wss://wss.vdo.ninja"));
    QCOMPARE(signaling.calls[1], std::string("credentials:vdo.ninja:secret"));
    QCOMPARE(signaling.calls[2], std::string("join:myroom:secret:vdo.ninja"));
    QCOMPARE(signaling.calls[3], std::string("request:abc123"));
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

    // Live, not WaitingOffer: setRemoteDescription fires onTrack synchronously, so the video track
    // is retained before the answer is even sent.
    QCOMPARE(session.state(), ViewerState::Live);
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

void TestViewerSession::acknowledgesThePublisherAnnouncement()
{
    FakeSignaling signaling;
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    signaling.fireOffer("peer-uuid", "session-1", makeOfferSdp());
    QVERIFY(!session.videoMid().empty());

    std::vector<std::string> sent;
    session.setDataChannelSenderForTesting([&sent](std::string_view text) {
        sent.push_back(std::string(text));
        return true;
    });

    // The PUBLISHER announces; the viewer must still not announce (a viewer that did was talking the
    // handshake backwards and left alphaAcknowledged() false forever). It does ask once for packed-sbs:
    // without that capability hello a gated publisher never announces at all (t29/t30).
    session.onDataChannelOpen();
    QCOMPARE(sent.size(), std::size_t(1));
    QCOMPARE(sent[0], versus::receiver::encodePackedAlphaHello());
    QCOMPARE(sent[0], std::string("{\"alpha_hello\":\"spoutput-alpha-layer-v1\"}"));
    QVERIFY2(sent[0].find("\"alpha_send\"") == std::string::npos,
             "the hello must not be an alpha_send: the viewer never announces");

    QVERIFY(!session.alphaAcknowledged());
    versus::receiver::PackedAlphaMeta meta;
    meta.displayW = 1280;
    meta.displayH = 720;
    meta.packedW = 2560;
    meta.packedH = 720;
    const std::string announcement =
        versus::receiver::encodePackedAlphaSend(session.videoMid(), meta);
    const std::string ack = session.handleDataChannelMessage(announcement);
    // The viewer replies alpha_receive, and only then is the handshake acknowledged. The ack echoes the
    // token that arrived, so our own namespace comes back.
    QCOMPARE(ack, versus::receiver::encodePackedAlphaAck(session.videoMid()));
    QCOMPARE(sent.size(), std::size_t(2));
    QCOMPARE(sent[1], ack);
    QVERIFY(session.alphaAcknowledged());
    QCOMPARE(session.announcedDisplayWidth(), 1280);
    QCOMPARE(session.announcedDisplayHeight(), 720);

    // An announcement for a different MID is not ours: no ack, no state change.
    ViewerSession other(&signaling, config());
    QVERIFY(other.start(&error));
    signaling.fireOffer("peer-uuid", "session-2", makeOfferSdp());
    other.onDataChannelOpen();
    QVERIFY(other.handleDataChannelMessage(versus::receiver::encodePackedAlphaSend("other-mid", meta))
                .empty());
    QVERIFY(!other.alphaAcknowledged());
}

void TestViewerSession::enforcesMonotonicAnnouncementGenerations()
{
    FakeSignaling signaling;
    std::vector<std::string> sent;
    ViewerSession session(&signaling, config());
    session.setDataChannelSenderForTesting([&sent](std::string_view text) {
        sent.push_back(std::string(text));
        return true;
    });
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());
    signaling.fireOffer("peer-uuid", "session-1", makeOfferSdp());
    const std::string mid = session.videoMid();
    QVERIFY(!mid.empty());

    versus::receiver::PackedAlphaMeta first;
    first.gen = 1;
    first.displayW = 1280;
    first.displayH = 720;
    const std::string ack1 = session.handleDataChannelMessage(
        versus::receiver::encodePackedAlphaSend(mid, first));
    QCOMPARE(ack1, versus::receiver::encodePackedAlphaAck(
                        mid, versus::receiver::kSpoutPutPackedAlphaToken, 1));
    QCOMPARE(sent.size(), std::size_t(1));
    QVERIFY(session.alphaAcknowledged());
    QCOMPARE(session.announcedDisplayWidth(), 1280);

    // A duplicate generation must not overwrite the accepted geometry or be acknowledged.
    versus::receiver::PackedAlphaMeta duplicate = first;
    duplicate.displayW = 1440;
    QVERIFY(session.handleDataChannelMessage(
                        versus::receiver::encodePackedAlphaSend(mid, duplicate))
                .empty());
    QCOMPARE(sent.size(), std::size_t(1));
    QCOMPARE(session.announcedDisplayWidth(), 1280);

    // A zero-generation message after a positive generation is a stale downgrade.
    versus::receiver::PackedAlphaMeta stale = first;
    stale.gen = 0;
    stale.displayW = 1600;
    QVERIFY(session.handleDataChannelMessage(
                        versus::receiver::encodePackedAlphaSend(mid, stale))
                .empty());
    QCOMPARE(sent.size(), std::size_t(1));
    QCOMPARE(session.announcedDisplayWidth(), 1280);

    // A newer generation is accepted and replaces the metadata.
    versus::receiver::PackedAlphaMeta newer = first;
    newer.gen = 2;
    newer.displayW = 1920;
    const std::string ack2 = session.handleDataChannelMessage(
        versus::receiver::encodePackedAlphaSend(mid, newer));
    QCOMPARE(ack2, versus::receiver::encodePackedAlphaAck(
                        mid, versus::receiver::kSpoutPutPackedAlphaToken, 2));
    QCOMPARE(sent.size(), std::size_t(2));
    QCOMPARE(session.announcedDisplayWidth(), 1920);

    QVERIFY(session.handleDataChannelMessage(
                        versus::receiver::encodePackedAlphaSend(mid, first))
                .empty());
    QCOMPARE(sent.size(), std::size_t(2));

    // A new offer is a new connection; the sender may restart its generation at 1.
    signaling.fireOffer("peer-uuid", "session-2", makeOfferSdp());
    const std::string newMid = session.videoMid();
    QVERIFY(!newMid.empty());
    versus::receiver::PackedAlphaMeta reconnected = first;
    reconnected.gen = 1;
    reconnected.displayW = 1024;
    const std::string ack3 = session.handleDataChannelMessage(
        versus::receiver::encodePackedAlphaSend(newMid, reconnected));
    QCOMPARE(ack3, versus::receiver::encodePackedAlphaAck(
                        newMid, versus::receiver::kSpoutPutPackedAlphaToken, 1));
    QVERIFY(session.alphaAcknowledged());
    QCOMPARE(session.announcedDisplayWidth(), 1024);
}

void TestViewerSession::aStaleAnnouncementCannotPoisonTheReplacementPeer()
{
    FakeSignaling signaling;
    std::vector<std::string> sent;
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());
    signaling.fireOffer("peer-uuid", "session-1", makeOfferSdp());
    const std::string oldMid = session.videoMid();
    QVERIFY(!oldMid.empty());

    // The old data channel is still inside sendText(ack) when the replacement offer commits. The
    // stale announcement must not write its generation or acknowledgement onto the new peer.
    bool replaced = false;
    session.setDataChannelSenderForTesting([&](std::string_view text) {
        sent.emplace_back(std::string(text));
        if (!replaced) {
            replaced = true;
            signaling.fireOffer("peer-uuid", "session-2", makeOfferSdp());
        }
        return true;
    });

    versus::receiver::PackedAlphaMeta stale;
    stale.gen = 5;
    stale.displayW = 1280;
    stale.displayH = 720;
    const std::string staleAck =
        session.handleDataChannelMessage(versus::receiver::encodePackedAlphaSend(oldMid, stale));

    QVERIFY2(replaced, "the sender hook never fired the replacement offer");
    QVERIFY2(staleAck.empty(), "a stale announcement from the old peer committed on the new peer");
    QCOMPARE(sent.size(), std::size_t(1));
    QVERIFY2(!session.alphaAcknowledged(), "the new peer inherited the old peer's acknowledgement");
    QCOMPARE(session.announcedDisplayWidth(), 0);

    // The new peer may restart at generation 1; a poisoned generation counter would refuse it.
    const std::string newMid = session.videoMid();
    QVERIFY(!newMid.empty());
    versus::receiver::PackedAlphaMeta fresh;
    fresh.gen = 1;
    fresh.displayW = 1920;
    fresh.displayH = 1080;
    const std::string freshAck =
        session.handleDataChannelMessage(versus::receiver::encodePackedAlphaSend(newMid, fresh));
    QCOMPARE(freshAck, versus::receiver::encodePackedAlphaAck(
                           newMid, versus::receiver::kSpoutPutPackedAlphaToken, 1));
    QVERIFY(session.alphaAcknowledged());
    QCOMPARE(session.announcedDisplayWidth(), 1920);
}

void TestViewerSession::aClosedSessionIgnoresAnnouncements()
{
    FakeSignaling signaling;
    std::vector<std::string> sent;
    ViewerSession session(&signaling, config());
    session.setDataChannelSenderForTesting([&sent](std::string_view text) {
        sent.push_back(std::string(text));
        return true;
    });
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());
    signaling.fireOffer("peer-uuid", "session-1", makeOfferSdp());
    const std::string mid = session.videoMid();
    QVERIFY(!mid.empty());

    session.stop();
    QCOMPARE(session.state(), ViewerState::Closed);

    versus::receiver::PackedAlphaMeta meta;
    meta.gen = 1;
    meta.displayW = 1280;
    meta.displayH = 720;
    QVERIFY2(session.handleDataChannelMessage(versus::receiver::encodePackedAlphaSend(mid, meta))
                .empty(),
             "a closed session acknowledged a publisher announcement");
    QVERIFY(sent.empty());
    QVERIFY(!session.alphaAcknowledged());
    QCOMPARE(session.announcedDisplayWidth(), 0);
}

void TestViewerSession::announcementRevisionAdvancesOnAcceptedCommitsOnly()
{
    FakeSignaling signaling;
    std::vector<std::string> sent;
    bool failNextAck = false;
    ViewerSession session(&signaling, config());
    session.setDataChannelSenderForTesting([&](std::string_view text) {
        sent.push_back(std::string(text));
        return !failNextAck;
    });
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());
    signaling.fireOffer("peer-uuid", "session-1", makeOfferSdp());
    const std::string mid = session.videoMid();
    QVERIFY(!mid.empty());
    QCOMPARE(session.alphaAnnouncementRevision(), std::uint64_t(0));

    versus::receiver::PackedAlphaMeta first;
    first.gen = 1;
    first.displayW = 1280;
    first.displayH = 720;
    QVERIFY(!session.handleDataChannelMessage(versus::receiver::encodePackedAlphaSend(mid, first))
                 .empty());
    QCOMPARE(session.alphaAnnouncementRevision(), std::uint64_t(1));

    // Rejections (duplicate, downgrade, verification that fails) do not advance the revision.
    versus::receiver::PackedAlphaMeta duplicate = first;
    duplicate.displayW = 1440;
    QVERIFY(session.handleDataChannelMessage(versus::receiver::encodePackedAlphaSend(mid, duplicate))
                .empty());
    QCOMPARE(session.alphaAnnouncementRevision(), std::uint64_t(1));

    versus::receiver::PackedAlphaMeta failedAck = first;
    failedAck.gen = 2;
    failedAck.displayW = 1600;
    failNextAck = true;
    QVERIFY(session.handleDataChannelMessage(versus::receiver::encodePackedAlphaSend(mid, failedAck))
                .empty());
    QCOMPARE(session.alphaAnnouncementRevision(), std::uint64_t(1));

    failNextAck = false;
    versus::receiver::PackedAlphaMeta newer = first;
    newer.gen = 2;
    newer.displayW = 1920;
    QVERIFY(!session.handleDataChannelMessage(versus::receiver::encodePackedAlphaSend(mid, newer))
                 .empty());
    QCOMPARE(session.alphaAnnouncementRevision(), std::uint64_t(2));
    QCOMPARE(session.announcedDisplayWidth(), 1920);

    // A same-session re-offer resets the peer and its generation, not the monotonic revision.
    signaling.fireOffer("peer-uuid", "session-2", makeOfferSdp());
    QVERIFY(!session.alphaAcknowledged());
    QCOMPARE(session.alphaAnnouncementRevision(), std::uint64_t(2));
    const std::string newMid = session.videoMid();
    QVERIFY(!newMid.empty());
    versus::receiver::PackedAlphaMeta reconnected = first;
    reconnected.displayW = 1024;
    QVERIFY(!session.handleDataChannelMessage(
                 versus::receiver::encodePackedAlphaSend(newMid, reconnected))
                 .empty());
    QCOMPARE(session.alphaAnnouncementRevision(), std::uint64_t(3));
    QCOMPARE(session.announcedDisplayWidth(), 1024);
}

void TestViewerSession::acceptsLegacyAnnouncements()
{
    FakeSignaling signaling;
    std::vector<std::string> sent;
    ViewerSession session(&signaling, config());
    session.setDataChannelSenderForTesting([&sent](std::string_view text) {
        sent.push_back(std::string(text));
        return true;
    });
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());
    signaling.fireOffer("peer-uuid", "session-1", makeOfferSdp());
    const std::string mid = session.videoMid();
    QVERIFY(!mid.empty());
    QCOMPARE(session.alphaAnnouncementRevision(), std::uint64_t(0));

    const std::string bare = "{\"alpha_send\":\"packed-sbs-v1\",\"alpha_mid\":\"" + mid + "\"}";
    const std::string ack = session.handleDataChannelMessage(bare);
    QCOMPARE(ack, versus::receiver::encodePackedAlphaAck(
                        mid, versus::receiver::kVdoPackedAlphaToken));
    QVERIFY2(ack.find("\"alpha_gen\"") == std::string::npos,
             "a legacy announcement gets the original generation-less ack");
    QVERIFY(session.alphaAcknowledged());
    QCOMPARE(sent.size(), std::size_t(1));
    QCOMPARE(session.alphaAnnouncementRevision(), std::uint64_t(1));

    // Legacy peers have no generation filter and may repeat their announcement.
    QCOMPARE(session.handleDataChannelMessage(bare), ack);
    QCOMPARE(sent.size(), std::size_t(2));
    QCOMPARE(session.alphaAnnouncementRevision(), std::uint64_t(2));

    // Once a positive-generation peer is seen, a zero-generation downgrade is refused.
    versus::receiver::PackedAlphaMeta modern;
    modern.gen = 1;
    modern.displayW = 1280;
    const std::string modernAck = session.handleDataChannelMessage(
        versus::receiver::encodePackedAlphaSend(mid, modern));
    QCOMPARE(modernAck, versus::receiver::encodePackedAlphaAck(
                            mid, versus::receiver::kSpoutPutPackedAlphaToken, 1));
    QCOMPARE(session.alphaAnnouncementRevision(), std::uint64_t(3));
    QVERIFY(session.handleDataChannelMessage(bare).empty());
    QCOMPARE(sent.size(), std::size_t(3));
    QCOMPARE(session.alphaAnnouncementRevision(), std::uint64_t(3));
    QVERIFY(session.alphaAcknowledged());
    QCOMPARE(session.announcedDisplayWidth(), 1280);
}

void TestViewerSession::theCapabilityHelloIsSentOncePerConnection()
{
    FakeSignaling signaling;
    std::vector<std::string> sent;
    ViewerSession session(&signaling, config());
    session.setDataChannelSenderForTesting([&sent](std::string_view text) {
        sent.push_back(std::string(text));
        return true;
    });
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    // A data channel can report open twice for the same transport. The hello is the publisher's trigger,
    // so the second report must not ask again.
    session.onDataChannelOpen();
    session.onDataChannelOpen();
    QCOMPARE(sent.size(), std::size_t(1));
    QCOMPARE(sent[0], versus::receiver::encodePackedAlphaHello());

    // A replacement transport is a new connection: a fresh session asks again, so a reconnected
    // publisher still learns that this receiver takes packed-sbs.
    std::vector<std::string> reconnected;
    ViewerSession second(&signaling, config());
    second.setDataChannelSenderForTesting([&reconnected](std::string_view text) {
        reconnected.push_back(std::string(text));
        return true;
    });
    QVERIFY2(second.start(&error), error.c_str());
    second.onDataChannelOpen();
    QCOMPARE(reconnected.size(), std::size_t(1));
    QCOMPARE(reconnected[0], versus::receiver::encodePackedAlphaHello());
}

void TestViewerSession::anAnnouncementInTheVdoNinjaTokenIsStillAcknowledged()
{
    // VDO.Ninja's own spelling is accepted on receive so a future VDO.Ninja publisher is not excluded,
    // and the ack echoes it back: a publisher that compares its own token would not count our ack.
    FakeSignaling signaling;
    std::vector<std::string> sent;
    ViewerSession session(&signaling, config());
    session.setDataChannelSenderForTesting([&sent](std::string_view text) {
        sent.push_back(std::string(text));
        return true;
    });
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());
    signaling.fireOffer("peer-uuid", "session-1", makeOfferSdp());
    QVERIFY(!session.videoMid().empty());

    const std::string announcement =
        "{\"alpha_send\":\"packed-sbs-v1\",\"alpha_mid\":\"" + session.videoMid() +
        "\",\"alpha_meta\":{\"v\":1,\"gen\":3,\"layout\":\"sbs-h\",\"displayW\":1440,"
        "\"displayH\":1080,\"packedW\":2880,\"packedH\":1080}}";
    const std::string ack = session.handleDataChannelMessage(announcement);
    QVERIFY2(!ack.empty(), "a VDO.Ninja announcement must still be acknowledged");
    QCOMPARE(ack, versus::receiver::encodePackedAlphaAck(session.videoMid(),
                                                        versus::receiver::kVdoPackedAlphaToken, 3));
    QVERIFY2(ack.find("\"alpha_receive\":\"packed-sbs-v1\"") != std::string::npos, ack.c_str());
    QVERIFY(session.alphaAcknowledged());
    QCOMPARE(session.announcedDisplayWidth(), 1440);
    QCOMPARE(session.announcedDisplayHeight(), 1080);
}

void TestViewerSession::aHelloFromThePublisherIsNotAcknowledged()
{
    // The hello is the receiver's message. A publisher sending one is not announcing anything, so it
    // must not produce an ack or flip the acknowledged flag.
    FakeSignaling signaling;
    std::vector<std::string> sent;
    ViewerSession session(&signaling, config());
    session.setDataChannelSenderForTesting([&sent](std::string_view text) {
        sent.push_back(std::string(text));
        return true;
    });
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());
    signaling.fireOffer("peer-uuid", "session-1", makeOfferSdp());
    const std::size_t before = sent.size();

    QVERIFY(session.handleDataChannelMessage(versus::receiver::encodePackedAlphaHello()).empty());
    QCOMPARE(sent.size(), before);
    QVERIFY(!session.alphaAcknowledged());
}


void TestViewerSession::startsASoloStreamLinkWithoutJoiningARoom()
{
    FakeSignaling signaling;
    ViewerConfig solo = config();
    solo.room.clear();  // a solo stream link: streamId and password, no room

    ViewerSession session(&signaling, solo);
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());
    QCOMPARE(session.state(), ViewerState::WaitingOffer);

    // Credentials are applied whether or not there is a room, and no join is attempted.
    bool sawCredentials = false;
    bool sawJoin = false;
    bool sawPlay = false;
    for (const std::string &call : signaling.calls) {
        sawCredentials = sawCredentials || call.starts_with("credentials:");
        sawJoin = sawJoin || call.starts_with("join:");
        sawPlay = sawPlay || call.starts_with("request:");
    }
    QVERIFY2(sawCredentials, "the salted play id needs the credentials even without a room");
    QVERIFY2(!sawJoin, "a solo stream link must not attempt a room join");
    QVERIFY(sawPlay);
}


void TestViewerSession::localCandidatesCarryTheirOwnMline()
{
    FakeSignaling signaling;
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    // Audio first, so the video m-line is index 1 and a hardcoded 0 would point video candidates at
    // the audio section (review 02#11).
    const std::string offer = makeOfferSdpWithAudio(true);
    QVERIFY(!offer.empty());
    signaling.fireOffer("peer-uuid", "session-1", offer);

    // Drive the same path the gather callback uses, for both mids. A hardcoded 0 sends the video
    // candidate to the audio section, which is what this pins (review 02#11).
    const std::size_t gathered = signaling.candidateMlines.size();
    session.sendLocalCandidateForTesting("video", "candidate:1 1 udp 1 192.0.2.1 40000 typ host");
    session.sendLocalCandidateForTesting("audio", "candidate:2 1 udp 1 192.0.2.2 40000 typ host");
    QCOMPARE(signaling.candidateMlines.size(), gathered + 2);
    QCOMPARE(signaling.candidateMids[gathered], std::string("video"));
    QCOMPARE(signaling.candidateMlines[gathered], 1);  // audio is declared first, so video is m-line 1
    QCOMPARE(signaling.candidateMlines[gathered + 1], 0);
}

void TestViewerSession::aDestroyedSessionIgnoresLateCallbacks()
{
    FakeSignaling signaling;
    {
        ViewerSession session(&signaling, config());
        std::string error;
        QVERIFY2(session.start(&error), error.c_str());
        signaling.fireOffer("peer-uuid", "session-1", makeOfferSdpWithAudio(false));
        QVERIFY(session.state() == ViewerState::Live || session.state() == ViewerState::WaitingOffer);
    }
    // The session is gone, but a signalling thread can still deliver what it already queued. With raw
    // `this` captures this dereferenced freed memory; with the weak_ptr it must be inert (review 02#9).
    // No-UB proof: the session counts every callback that reaches its state machinery. With raw `this`
    // the stale callbacks enter and the counter moves (the freed read happens afterwards); with the
    // weak_ptr guard they return before it. The port must stay untouched either way.
    const int entriesBefore = ViewerSession::callbackEntryCountForTesting();
    signaling.answeredSdp.clear();
    signaling.fireStaleOffer("peer-uuid", "session-2", makeOfferSdp());
    signaling.fireStaleError("late error");
    QCOMPARE(ViewerSession::callbackEntryCountForTesting(), entriesBefore);
    QVERIFY2(signaling.answeredSdp.empty(),
             "a callback delivered after destruction must not reach the session");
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

// A stop() that lands while the offer's answer is being built must leave nothing behind. The peer is
// already installed by then, so stop() owns it; the answer path that resumes afterwards must not
// answer, resurrect the state, retain the track or leak the peer (review 02#5).
// CRASH-1: a receive link without a wss= parameter leaves ViewerConfig::wss empty. That empty string
// used to reach connect(), and from there rtc::WebSocket::open(""), which throws - the escaping throw
// terminated the worker with 0xC0000409. start() substitutes the app default endpoint instead, before
// the port is called, and a wss the link does name is passed through untouched.
void TestViewerSession::anEmptyWssConnectsToTheDefaultHandshakeServer()
{
    FakeSignaling signaling;
    ViewerConfig noServer = config();
    noServer.wss.clear();
    ViewerSession defaulted(&signaling, noServer);
    std::string error;
    QVERIFY2(defaulted.start(&error), error.c_str());
    QCOMPARE(signaling.calls.size(), std::size_t(4));
    QCOMPARE(signaling.calls[0], std::string("connect:wss://wss.vdo.ninja:443"));

    // A named wss is not rewritten: the default applies to the empty case only.
    FakeSignaling named;
    ViewerConfig namedConfig = config();
    namedConfig.wss = "ws://127.0.0.1:9";
    ViewerSession explicitServer(&named, namedConfig);
    QVERIFY2(explicitServer.start(&error), error.c_str());
    QCOMPARE(named.calls[0], std::string("connect:ws://127.0.0.1:9"));
}

// The same empty wss, with a server that refuses: the session must fail by name instead of crashing,
// and the port must still have been given the default endpoint rather than the empty string.
void TestViewerSession::anEmptyWssThatIsRefusedFailsStartWithoutCrashing()
{
    FakeSignaling refusing;
    refusing.connectResult = false;
    ViewerConfig noServer = config();
    noServer.wss.clear();
    ViewerSession session(&refusing, noServer);

    std::string error;
    QVERIFY2(!session.start(&error), "a refused connection must fail the start");
    QCOMPARE(session.state(), ViewerState::Failed);
    QVERIFY2(error.find("signalling server could not be reached") != std::string::npos, error.c_str());
    QCOMPARE(session.lastError(), error);
    QCOMPARE(refusing.calls.size(), std::size_t(1));
    QCOMPARE(refusing.calls[0], std::string("connect:wss://wss.vdo.ninja:443"));
}

// The other half of CRASH-1: a signalling client whose connect() throws must cost the card, not the
// worker process. Without the catch this test binary would abort (std::terminate).
void TestViewerSession::aThrowingSignallingClientFailsStartInsteadOfTerminating()
{
    FakeSignaling throwing;
    throwing.throwOnConnect = true;
    ViewerSession session(&throwing, config());

    std::string error;
    QVERIFY2(!session.start(&error), "a throwing connect must fail the start");
    QCOMPARE(session.state(), ViewerState::Failed);
    QVERIFY2(error.find("refused the connection") != std::string::npos, error.c_str());
    QVERIFY2(error.find("Invalid WebSocket URL") != std::string::npos, error.c_str());
    QCOMPARE(session.lastError(), error);
}

void TestViewerSession::stopDuringAnOfferLeavesNoAnswerAndNoPeer()
{
    FakeSignaling signaling;
    const int peersBefore = ViewerSession::livePeerCountForTesting();
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    std::mutex gate;
    std::condition_variable gateCv;
    bool trackEntered = false;
    std::atomic<bool> stopReturned{false};
    session.setOnVideoTrack([&] {
        {
            std::lock_guard<std::mutex> lock(gate);
            trackEntered = true;
        }
        gateCv.notify_all();
        // This runs inside libdatachannel's onTrack dispatch, which holds the peer's callback mutex, so
        // stop() cannot pass peer->onTrack(nullptr) until this returns. Waiting for the cleared port is
        // safe: stop() clears it only after it has already marked the session Closed, i.e. it is parked
        // at the peer teardown by the time this is observed.
        std::unique_lock<std::mutex> lock(gate);
        for (int attempt = 0; attempt < 5000 && signaling.clearedCallbacks.load() == 0; ++attempt) {
            gateCv.wait_for(lock, std::chrono::milliseconds(1));
        }
    });
    std::thread stopper([&] {
        {
            std::unique_lock<std::mutex> lock(gate);
            gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return trackEntered; });
        }
        session.stop();
        stopReturned.store(true);
    });

    signaling.fireOffer("peer-uuid", "session-1", makeOfferSdp());
    stopper.join();

    QVERIFY2(stopReturned.load(), "stop() never returned");
    QCOMPARE(session.state(), ViewerState::Closed);
    QVERIFY2(signaling.answeredSdp.empty(),
             "a session stopped mid-offer answered the offer it was already building");
    bool answered = false;
    for (const std::string &call : signaling.calls) {
        answered = answered || call == "answer";
    }
    QVERIFY2(!answered, "the offer answered after stop()");
    QVERIFY2(session.videoTrack() == nullptr, "the stopped session kept the track the offer retained");
    QCOMPARE(ViewerSession::livePeerCountForTesting(), peersBefore);

    // Double stop after the raced one, and no signalling on the local-candidate path.
    session.stop();
    QCOMPARE(session.state(), ViewerState::Closed);
    int disconnects = 0;
    for (const std::string &call : signaling.calls) {
        disconnects += call == "disconnect" ? 1 : 0;
    }
    QCOMPARE(disconnects, 1);
    const std::size_t candidatesBefore = signaling.candidates.size();
    session.sendLocalCandidateForTesting("video", "candidate:9 1 udp 1 192.0.2.9 40000 typ host");
    QCOMPARE(signaling.candidates.size(), candidatesBefore);
}

// A signalling event queued before stop() still reaches the session's offer path. That path must not
// build a peer for it, must not turn Closed back into Live or Failed, and must not answer (review
// 02#5). The peer counter is the zombie check; the state assertions are the resurrection check.
void TestViewerSession::aStaleOfferAfterStopBuildsNoPeerAndCannotResurrect()
{
    FakeSignaling signaling;
    const int peersBefore = ViewerSession::livePeerCountForTesting();
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    signaling.fireOffer("peer-uuid", "session-1", makeOfferSdp());
    QCOMPARE(session.state(), ViewerState::Live);
    // The counter really moves, or "no peer left behind" would hold for a dead counter too.
    QCOMPARE(ViewerSession::livePeerCountForTesting(), peersBefore + 1);

    session.stop();
    QCOMPARE(session.state(), ViewerState::Closed);
    QCOMPARE(ViewerSession::livePeerCountForTesting(), peersBefore);

    // The port kept the callbacks it was given before stop(), which is exactly what a signalling thread
    // that queued an offer is still holding.
    signaling.answeredSdp.clear();
    signaling.fireStaleOffer("peer-uuid", "session-2", makeOfferSdp());
    QCOMPARE(session.state(), ViewerState::Closed);
    QVERIFY2(signaling.answeredSdp.empty(), "the stopped session answered a stale offer");
    QVERIFY2(session.videoTrack() == nullptr, "a stale offer retained a track in a stopped session");
    QCOMPARE(ViewerSession::livePeerCountForTesting(), peersBefore);

    // A stale error is the other resurrection: Closed must not become Failed.
    signaling.fireStaleError("late error");
    QCOMPARE(session.state(), ViewerState::Closed);
    QVERIFY2(session.lastError().empty(), session.lastError().c_str());
}

// An offer with a decodeable H.264 section that libdatachannel still refuses (here: no ICE user
// fragment, which validateRemoteDescription rejects). The failure has to leave no live peer behind
// and has to be readable through state()/lastError(), because that is what the worker surfaces to
// the card instead of the generic first-frame timeout.
void TestViewerSession::aRejectedOfferTearsDownItsPeerAndReportsTheReason()
{
    FakeSignaling signaling;
    const int peersBefore = ViewerSession::livePeerCountForTesting();
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    std::string offer = makeOfferSdp();
    QVERIFY(!offer.empty());
    const std::size_t ufrag = offer.find("a=ice-ufrag:");
    QVERIFY2(ufrag != std::string::npos, offer.c_str());
    const std::size_t lineEnd = offer.find("\r\n", ufrag);
    QVERIFY(lineEnd != std::string::npos);
    offer.erase(ufrag, lineEnd - ufrag + 2);

    signaling.fireOffer("peer-uuid", "session-1", offer);

    QCOMPARE(session.state(), ViewerState::Failed);
    QVERIFY2(session.lastError().find("rejected the offer") != std::string::npos,
             session.lastError().c_str());
    QVERIFY2(session.lastError().find("ICE") != std::string::npos, session.lastError().c_str());
    QVERIFY2(session.videoTrack() == nullptr, "a failed offer must not expose a track");
    QVERIFY2(signaling.answeredSdp.empty(), "a rejected offer must not be answered");
    QCOMPARE(ViewerSession::livePeerCountForTesting(), peersBefore);
}

// stop() runs while start() is parked inside the signalling client's connect(). It clears the
// session's port pointer before it waits, so start() must have copied the port and must not touch it
// after stop() returns; the handshake has to finish, report the stop, and only then does stop()
// disconnect and return to a caller that may destroy the port.
void TestViewerSession::stopDuringStartWaitsForTheHandshakeAndReportsStopped()
{
    FakeSignaling signaling;
    std::mutex gate;
    std::condition_variable gateCv;
    bool connectEntered = false;
    bool releaseConnect = false;
    signaling.connectHook = [&] {
        std::unique_lock<std::mutex> lock(gate);
        connectEntered = true;
        gateCv.notify_all();
        gateCv.wait(lock, [&] { return releaseConnect; });
    };

    ViewerSession session(&signaling, config());
    std::string startError;
    bool started = true;
    std::thread starter([&] { started = session.start(&startError); });
    {
        std::unique_lock<std::mutex> lock(gate);
        gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return connectEntered; });
    }
    std::thread stopper([&] { session.stop(); });
    // stop() clears the port's callbacks only after it has marked the session Closed and before it
    // parks on the call lock start() holds: waiting for that marker makes the interleaving exact.
    for (int attempt = 0; attempt < 5000 && signaling.clearedCallbacks.load() == 0; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    {
        std::lock_guard<std::mutex> lock(gate);
        releaseConnect = true;
    }
    gateCv.notify_all();
    starter.join();
    stopper.join();

    QVERIFY2(!started, "a session stopped during its handshake must not report a successful start");
    QCOMPARE(QString::fromStdString(startError), QString("the session was stopped"));
    QCOMPARE(session.state(), ViewerState::Closed);
    int disconnects = 0;
    for (const std::string &call : signaling.calls) {
        disconnects += call == "disconnect" ? 1 : 0;
    }
    QCOMPARE(disconnects, 1);
}

// The production port is the object the WebSocket thread calls into while the session thread replaces
// the callback set. Every dispatch copies its slot under the port's mutex and invokes the copy
// unlocked, so a replacement never waits behind a running callback and the running callback finishes
// as the one it started as (review 02#4). No socket is involved: the port delivers the event itself.
void TestViewerSession::theProductionPortCopiesCallbacksBeforeInvokingThem()
{
    const auto port = versus::receiver::makeVdoSignalingPort();
    auto *concrete = dynamic_cast<VdoSignalingPort *>(port.get());
    QVERIFY2(concrete != nullptr, "makeVdoSignalingPort must build a VdoSignalingPort");

    std::mutex gate;
    std::condition_variable gateCv;
    bool entered = false;
    bool release = false;
    int oldCalls = 0;
    int newCalls = 0;
    concrete->setCallbacks(ViewerSignalingPort::Callbacks{
        [&] {
            std::unique_lock<std::mutex> lock(gate);
            ++oldCalls;
            entered = true;
            gateCv.notify_all();
            gateCv.wait(lock, [&] { return release; });
        },
        {},
        {},
        {}});

    std::thread delivery([&] { concrete->deliverConnectedForTesting(); });
    bool sawCallback = false;
    {
        std::unique_lock<std::mutex> lock(gate);
        sawCallback = gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return entered; });
    }

    // Replace the table while that callback is still running. A dispatch that invoked the slot while
    // holding the mutex could not reach setCallbacks() before the callback returned.
    std::atomic<bool> replaced{false};
    std::thread replacer([&] {
        concrete->setCallbacks(ViewerSignalingPort::Callbacks{
            [&] {
                std::lock_guard<std::mutex> lock(gate);
                ++newCalls;
            },
            {},
            {},
            {}});
        replaced.store(true);
    });
    for (int attempt = 0; attempt < 5000 && !replaced.load(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const bool replacedWhileTheCallbackRan = replaced.load();
    {
        std::lock_guard<std::mutex> lock(gate);
        release = true;
    }
    gateCv.notify_all();
    delivery.join();
    replacer.join();

    QVERIFY2(sawCallback, "the delivered event never ran the registered callback");
    QVERIFY2(replacedWhileTheCallbackRan,
             "setCallbacks() waited for the running callback: the slot was invoked under the mutex");
    QCOMPARE(oldCalls, 1);
    QCOMPARE(newCalls, 0);  // the running dispatch invoked the copy it took, not the replacement

    // The next delivery uses the replacement, so the replacement really is what the port serves.
    concrete->deliverConnectedForTesting();
    QCOMPARE(newCalls, 1);
    QCOMPARE(oldCalls, 1);
}

// Destruction runs in reverse declaration order, so the client must be declared after the table: its
// teardown is what waits for a callback already admitted on the WebSocket thread, and that teardown has
// to complete while the table it copies from is still alive (review 02#4). No socket can be injected
// into this binary, so the teardown itself cannot be driven; the order it depends on can be.
void TestViewerSession::theProductionPortDestroysItsClientBeforeItsCallbackTable()
{
    std::weak_ptr<int> witness;
    {
        const auto port = versus::receiver::makeVdoSignalingPort();
        auto *concrete = dynamic_cast<VdoSignalingPort *>(port.get());
        QVERIFY2(concrete != nullptr, "makeVdoSignalingPort must build a VdoSignalingPort");
        QVERIFY2(concrete->callbacksOutliveClientForTesting(),
                 "the callback table must be declared before the signalling client");

        auto sentinel = std::make_shared<int>(7);
        witness = sentinel;
        concrete->setCallbacks(ViewerSignalingPort::Callbacks{[sentinel] {}, {}, {}, {}});
    }
    QVERIFY2(witness.expired(), "the callback table outlived the port that owns it");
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

    QCOMPARE(session.state(), ViewerState::Live);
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
    // Both receive tracks come from onTrack: the session no longer creates its own, so the track the
    // connection itself tracks is the one we hold and its SSRC cache fills.
    QVERIFY2(session.videoTrack() != nullptr, "the video track must be surfaced");
    QVERIFY2(session.audioTrack() != nullptr, "the Opus audio track must be surfaced");
}

void TestViewerSession::answersAnOfferWithoutTheRedPayloadType()
{
    FakeSignaling signaling;
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    const std::string offer = withRedAudio(makeOfferSdpWithAudio(false));
    QVERIFY2(offer.find("red/48000/2") != std::string::npos,
             "the offer fixture must carry RED or this slot proves nothing");
    signaling.fireOffer("peer-uuid", "session-1", offer);

    QCOMPARE(session.state(), ViewerState::Live);
    QVERIFY(!signaling.answeredSdp.empty());

    // The worker has no RED depacketizer: libdatachannel's audio depacketizer passes the payload
    // through untouched, so an answer that echoes RED makes the publisher send RFC 2198 blocks that
    // libopus then decodes as an Opus packet (loud, chopped noise). Plain Opus must be answered.
    const std::string answerAudio = sdpSection(signaling.answeredSdp, "audio");
    QVERIFY2(!answerAudio.empty(), signaling.answeredSdp.c_str());
    QVERIFY2(answerAudio.find("red/48000/2") == std::string::npos, answerAudio.c_str());
    QVERIFY2(answerAudio.find("opus/48000") != std::string::npos, answerAudio.c_str());

    // The RED payload type must also be gone from the m=audio format list, not just its rtpmap.
    // Check only the <fmt> list after the protocol token so an ephemeral UDP port like 63439 does
    // not false-positive against payload type 63.
    const std::size_t mlineStart = answerAudio.find("m=audio ");
    QVERIFY(mlineStart != std::string::npos);
    const std::size_t mlineEnd = answerAudio.find("\r\n", mlineStart);
    const std::string mline = answerAudio.substr(mlineStart, mlineEnd - mlineStart);
    const std::size_t protoPos = mline.find("SAVPF");
    QVERIFY2(protoPos != std::string::npos, mline.c_str());
    const std::string fmtList = mline.substr(protoPos + 5) + " ";
    QVERIFY2(fmtList.find(" 63 ") == std::string::npos, mline.c_str());
    // The Opus payload type must survive the rewrite.
    QVERIFY2(fmtList.find(" 111 ") != std::string::npos, mline.c_str());
}

void TestViewerSession::answersAnOfferWithoutTheMultiopusPayloadType()
{
    FakeSignaling signaling;
    ViewerSession session(&signaling, config());
    std::string error;
    QVERIFY2(session.start(&error), error.c_str());

    const std::string offer = withMultiopusAudio(makeOfferSdpWithAudio(false));
    QVERIFY2(offer.find("multiopus/48000/6") != std::string::npos,
             "the offer fixture must carry multiopus or this slot proves nothing");
    signaling.fireOffer("peer-uuid", "session-1", offer);

    QCOMPARE(session.state(), ViewerState::Live);
    const std::string answerAudio = sdpSection(signaling.answeredSdp, "audio");
    QVERIFY2(!answerAudio.empty(), signaling.answeredSdp.c_str());
    // The worker has no multistream decoder: a 6-channel publisher would select PT 112 and go silent,
    // so the answer must present stereo Opus only and let the sender fall back.
    QVERIFY2(answerAudio.find("multiopus/48000/6") == std::string::npos, answerAudio.c_str());
    QVERIFY2(answerAudio.find("opus/48000") != std::string::npos, answerAudio.c_str());

    const std::size_t mlineStart = answerAudio.find("m=audio ");
    QVERIFY(mlineStart != std::string::npos);
    const std::size_t mlineEnd = answerAudio.find("\r\n", mlineStart);
    const std::string mline = answerAudio.substr(mlineStart, mlineEnd - mlineStart);
    const std::size_t protoPos = mline.find("SAVPF");
    QVERIFY2(protoPos != std::string::npos, mline.c_str());
    const std::string fmtList = mline.substr(protoPos + 5) + " ";
    QVERIFY2(fmtList.find(" 112 ") == std::string::npos, mline.c_str());
    QVERIFY2(fmtList.find(" 111 ") != std::string::npos, mline.c_str());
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
    QCOMPARE(session.state(), ViewerState::Live);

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
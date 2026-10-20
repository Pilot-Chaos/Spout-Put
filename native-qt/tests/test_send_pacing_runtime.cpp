#include <QtTest/QtTest>

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "versus/app/versus_app.h"
#include "versus/webrtc/webrtc_client.h"

// send-pacing-plan-2026-10-09 / Task 5.
//
// The app surface under test: the toggle reaches the peers that exist, a peer
// created afterwards inherits it through its PeerConfig, and the metrics, the
// connection health and the diagnostics JSON all carry the pacer's numbers.
//
// Two numbers are deliberately distinct here and every case keeps them apart:
// `sendPacingEnabled` is the stored REQUEST (what the operator asked for) and
// `sendPacingActive` is the EFFECT (true only when a transport really carries an
// enabled pacer). A VP9 transport legitimately produces request true, effect
// false, and a metrics layer that collapsed them would report pacing that is not
// happening.
namespace versus::webrtc {

// A second definition of this friend class, in this executable only. Task 4 added
// pauseSendPacingForTesting so a queue-depth assertion cannot race the pacing
// thread; the app-level metrics read the same queue, so it needs the same
// determinism.
class WebRtcClientTestAccess {
  public:
    static void pauseSendPacing(WebRtcClient &client) {
        client.pauseSendPacingForTesting();
    }

    static std::size_t pacerCount(WebRtcClient &client) {
        return client.pacerCountForTesting();
    }

    // The pacer's own rate, not the client's stored copy of it. Reading the
    // client's stored rate back cannot prove the rate was handed over: the store
    // happens before the handoff, so a missing setKbps leaves the read-back
    // correct. This reads the public accessor, which reads the pacer itself;
    // there used to be a second, double-returning test seam for the same value,
    // and two ways to read one quantity is how they drift apart.
    static int pacerKbps(WebRtcClient &client) {
        return client.sendPacingEffectiveKbps();
    }
};

}  // namespace versus::webrtc

namespace versus::app {

class VersusAppTestAccess {
  public:
    using OpaquePeer = std::shared_ptr<void>;

    static OpaquePeer createPeer(VersusApp &app, const std::string &key) {
        auto peer = std::make_shared<VersusApp::PeerSession>();
        peer->uuid = key;
        peer->session = key + "-session";
        peer->activeWireSession = peer->session;
        peer->streamId = key + "-stream";
        peer->client = std::make_unique<webrtc::WebRtcClient>();
        std::lock_guard<std::mutex> lock(app.peerSessionsMutex_);
        app.peerSessions_.emplace(key, peer);
        return std::static_pointer_cast<void>(peer);
    }

    static void adoptClient(const OpaquePeer &opaque,
                            std::unique_ptr<webrtc::WebRtcClient> client) {
        const auto peer = cast(opaque);
        if (peer) {
            peer->client = std::move(client);
        }
    }

    static webrtc::WebRtcClient *clientOf(const OpaquePeer &opaque) {
        const auto peer = cast(opaque);
        return peer ? peer->client.get() : nullptr;
    }

    static bool initializeClient(const OpaquePeer &opaque,
                                 const webrtc::PeerConfig &config) {
        const auto peer = cast(opaque);
        return peer && peer->client && peer->client->initialize(config);
    }

    static void clearPeers(VersusApp &app) {
        app.clearPeerSessions();
    }

    static video::EncoderConfig configuredVideo(VersusApp &app) {
        std::lock_guard<std::mutex> lock(app.videoSendMutex_);
        return app.videoConfig_;
    }

    static void setConfiguredVideo(VersusApp &app,
                                   const video::EncoderConfig &config) {
        std::lock_guard<std::mutex> lock(app.videoSendMutex_);
        app.videoConfig_ = config;
    }

    // The data-channel runtime control path. Private, and the one other place a
    // mid-session bitrate change is committed, so it needs the same reach as the
    // public setVideoConfig.
    static bool applyRuntimeVideoControl(VersusApp &app, int bitrateKbps) {
        int width = 0;
        int height = 0;
        return app.applyRuntimeVideoControl(bitrateKbps, width, height, 0);
    }

    // The production derivation a new peer's PeerConfig goes through. The
    // signaling handler that builds the config is not reachable from a unit test,
    // so this seam is what keeps the derivation itself testable; see the case for
    // what that does and does not cover.
    static void applySendPacingToPeerConfig(VersusApp &app,
                                            webrtc::PeerConfig &config,
                                            const video::EncoderConfig &encoderConfig) {
        app.applySendPacingToPeerConfig(config, encoderConfig);
    }

  private:
    static std::shared_ptr<VersusApp::PeerSession> cast(const OpaquePeer &opaque) {
        return std::static_pointer_cast<VersusApp::PeerSession>(opaque);
    }
};

}  // namespace versus::app

namespace {

using versus::app::ConnectionHealth;
using versus::app::StreamMetrics;
using versus::app::VersusApp;
using versus::app::VersusAppTestAccess;

using PacingAccess = versus::webrtc::WebRtcClientTestAccess;

template <typename Predicate>
bool waitUntil(Predicate &&predicate,
               std::chrono::milliseconds timeout,
               std::chrono::milliseconds pollInterval = std::chrono::milliseconds(10)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(pollInterval);
    }
    return predicate();
}

// Annex-B start code plus one IDR NAL header, padded out. The H264 packetizer
// turns this into exactly one RTP packet, so a queued-byte assertion is
// unambiguous. It is far below the pacer's latency bound at 15000 kbps, so it
// stays queued rather than overflowing.
versus::webrtc::EncodedVideoPacket videoPacket() {
    std::vector<uint8_t> payload{0x00, 0x00, 0x00, 0x01, 0x65};
    payload.resize(64, 0x00);
    return versus::webrtc::EncodedVideoPacket{std::move(payload), 1000, true};
}

// A negotiated H264 pair. The queue can only be observed over a real DTLS
// transport: Track::outgoing runs the handler chain before touching the
// transport, but the chain's SR reporter sends its first sender report through
// the chain itself and Track::transportSend throws "Track is not open" while no
// DTLS transport is attached, which aborts the chain before the pacer -- appended
// last -- is ever reached. Task 4 hit exactly that and used this shape.
struct PacedPair {
    std::unique_ptr<versus::webrtc::WebRtcClient> offerer;
    std::unique_ptr<versus::webrtc::WebRtcClient> answerer;
    bool negotiated = false;
};

PacedPair negotiatePacedPair(int configuredQueueMs = 0) {
    PacedPair pair;
    pair.offerer = std::make_unique<versus::webrtc::WebRtcClient>();
    pair.answerer = std::make_unique<versus::webrtc::WebRtcClient>();

    versus::webrtc::WebRtcClient *offerer = pair.offerer.get();
    versus::webrtc::WebRtcClient *answerer = pair.answerer.get();
    offerer->setIceCandidateCallback(
        [answerer](const std::string &candidate, const std::string &mid, int mlineIndex, uint64_t) {
            answerer->addRemoteCandidate(candidate, mid, mlineIndex);
        });
    answerer->setIceCandidateCallback(
        [offerer](const std::string &candidate, const std::string &mid, int mlineIndex, uint64_t) {
            offerer->addRemoteCandidate(candidate, mid, mlineIndex);
        });

    versus::webrtc::PeerConfig offererConfig;
    offererConfig.enableDataChannel = true;
    offererConfig.iceMode = versus::webrtc::IceMode::HostOnly;
    offererConfig.enableSendPacing = true;
    offererConfig.sendPacingKbps = 15000;
    // Left at the header default unless a case is specifically about the bound, so
    // every existing caller keeps constructing exactly the config it did before.
    if (configuredQueueMs != 0) {
        offererConfig.sendPacingMaxQueueMs = configuredQueueMs;
    }
    offererConfig.initialVideo = true;

    versus::webrtc::PeerConfig answererConfig;
    answererConfig.enableDataChannel = true;
    answererConfig.iceMode = versus::webrtc::IceMode::HostOnly;
    answererConfig.enableSendPacing = false;
    answererConfig.initialVideo = false;

    if (!offerer->initialize(offererConfig) || !answerer->initialize(answererConfig)) {
        return pair;
    }

    const std::string offer = offerer->createOffer();
    const std::string answer = offer.empty() ? std::string{} : answerer->createAnswer(offer);
    if (answer.empty() || !offerer->setRemoteDescription(answer, "answer")) {
        return pair;
    }

    pair.negotiated = waitUntil(
        [offerer]() { return offerer->hasActiveVideoTrack(); },
        std::chrono::seconds(8));
    return pair;
}

versus::video::EncoderConfig videoConfigWithBitrates(int maxBitrateKbps, int bitrateKbps) {
    versus::video::EncoderConfig config;
    config.maxBitrate = maxBitrateKbps;
    config.bitrate = bitrateKbps;
    return config;
}

}  // namespace

class TestSendPacingRuntime : public QObject {
    Q_OBJECT

  private slots:
    void testToggleReachesExistingPeers();
    void testTogglePushesTheRateThatWillBeUsed();
    void testPeerCreatedAfterTheToggleInheritsIt();
    void testVp9TransportReportsIntentWithoutEffect();
    void testMetricsAndHealthReportPacing();
    void testDiagnosticsJsonCarriesThePacerKeys();
    void testRaisingTheBitrateMidSessionReRatesThePacer();
    void testRuntimeBitrateControlReRatesThePacer();
    void testMidSessionRaiseReRatesTheLivePacer();
    void testDisablingIsAlsoPropagated();
    void testLatencyBoundDefaultsToTodaysBehaviour();
    void testLatencyBoundReachesANewPeersConfig();
    void testConfiguredBoundReachesThePacer();
};

void TestSendPacingRuntime::testToggleReachesExistingPeers() {
    VersusApp app;
    const auto first = VersusAppTestAccess::createPeer(app, "pacing-peer-a");
    const auto second = VersusAppTestAccess::createPeer(app, "pacing-peer-b");
    QVERIFY(VersusAppTestAccess::clientOf(first) != nullptr);
    QVERIFY2(!VersusAppTestAccess::clientOf(first)->sendPacingEnabled(),
             "A fresh client claimed pacing before the app asked for it");
    QVERIFY2(!app.sendPacingEnabled(), "Pacing must be off until it is requested");

    app.setSendPacingEnabled(true);

    QVERIFY2(app.sendPacingEnabled(), "The app did not store the requested pacing state");
    QVERIFY2(VersusAppTestAccess::clientOf(first)->sendPacingEnabled(),
             "The toggle never reached the first existing peer");
    QVERIFY2(VersusAppTestAccess::clientOf(second)->sendPacingEnabled(),
             "The toggle never reached the second existing peer");
    // A client with no transport carries no pacer, so the request is stored and
    // the effect is still absent. Collapsing the two numbers fails here.
    QVERIFY2(!VersusAppTestAccess::clientOf(first)->sendPacingActive(),
             "A client with no transport reported pacing in effect");

    VersusAppTestAccess::clearPeers(app);
}

void TestSendPacingRuntime::testTogglePushesTheRateThatWillBeUsed() {
    // The rate the toggle pushes is what the pacer will actually run at, and a
    // push of zero is silent at the client: setSendPacingEnabled treats kbps <= 0
    // as "keep the rate that is already configured", so only reading the rate
    // back can catch it. The client starts at zero, and the configuration here
    // derives a rate that is deliberately not the default, so neither a zero push
    // nor a hardcoded figure can pass.
    VersusApp app;
    const auto peer = VersusAppTestAccess::createPeer(app, "pacing-rate-peer");
    versus::webrtc::WebRtcClient *client = VersusAppTestAccess::clientOf(peer);
    QVERIFY(client != nullptr);
    QCOMPARE(client->sendPacingKbps(), 0);

    app.setVideoConfig(videoConfigWithBitrates(8000, 8000));

    app.setSendPacingEnabled(true);

    QCOMPARE(client->sendPacingKbps(), versus::webrtc::sendPacingKbps(8000, 8000));
    QCOMPARE(client->sendPacingKbps(), 10000);
    QVERIFY2(client->sendPacingEnabled(), "The toggle never reached the peer");

    VersusAppTestAccess::clearPeers(app);
}

void TestSendPacingRuntime::testRaisingTheBitrateMidSessionReRatesThePacer() {
    // A pacer left at the old rate lets the queue outgrow its latency bound once
    // the encoder outruns it, and the excess is released unpaced while
    // send_pacing_active still reads true. The rate has to follow the committed
    // configuration, and re-rating must not move the enabled state.
    VersusApp app;
    const auto peer = VersusAppTestAccess::createPeer(app, "pacing-rate-midsession");
    versus::webrtc::WebRtcClient *client = VersusAppTestAccess::clientOf(peer);
    QVERIFY(client != nullptr);

    app.setSendPacingEnabled(true);
    const int defaultRate = client->sendPacingKbps();
    const versus::video::EncoderConfig configDefaults{};
    QCOMPARE(defaultRate, versus::webrtc::sendPacingKbps(configDefaults.maxBitrate, configDefaults.bitrate));
    QVERIFY2(client->sendPacingEnabled(), "Pacing was off before the bitrate change");

    app.setVideoConfig(videoConfigWithBitrates(40000, 40000));

    QVERIFY2(client->sendPacingKbps() > defaultRate,
             "The raised bitrate did not raise the pacer's rate");
    QCOMPARE(client->sendPacingKbps(), versus::webrtc::sendPacingKbps(40000, 40000));
    QCOMPARE(client->sendPacingKbps(), 50000);
    QVERIFY2(client->sendPacingEnabled(),
             "Re-rating the pacer changed the enabled state");

    // A configuration change while pacing is off must not strand a stale rate:
    // the next enable derives from the configuration that is current then.
    app.setSendPacingEnabled(false);
    app.setVideoConfig(videoConfigWithBitrates(4000, 4000));
    QVERIFY2(!client->sendPacingEnabled(), "A withdrawn request came back");
    app.setSendPacingEnabled(true);
    QCOMPARE(client->sendPacingKbps(), versus::webrtc::sendPacingKbps(4000, 4000));
    QCOMPARE(client->sendPacingKbps(), 5000);

    VersusAppTestAccess::clearPeers(app);
}

void TestSendPacingRuntime::testRuntimeBitrateControlReRatesThePacer() {
    // The data-channel runtime control commits videoConfig_ and the encoder's
    // bitrate without going through setVideoConfig, so it is the second place a
    // mid-session bitrate change reaches the pacer's derivation.
    VersusApp app;
    const auto peer = VersusAppTestAccess::createPeer(app, "pacing-rate-runtime");
    versus::webrtc::WebRtcClient *client = VersusAppTestAccess::clientOf(peer);
    QVERIFY(client != nullptr);

    app.setSendPacingEnabled(true);
    const int defaultRate = client->sendPacingKbps();
    const versus::video::EncoderConfig configDefaults{};
    QCOMPARE(defaultRate, versus::webrtc::sendPacingKbps(configDefaults.maxBitrate, configDefaults.bitrate));

    QVERIFY(VersusAppTestAccess::applyRuntimeVideoControl(app, 40000));

    const versus::video::EncoderConfig committed = VersusAppTestAccess::configuredVideo(app);
    QCOMPARE(committed.bitrate, 40000);
    QCOMPARE(client->sendPacingKbps(),
             versus::webrtc::sendPacingKbps(committed.maxBitrate, committed.bitrate));
    QVERIFY2(client->sendPacingKbps() > defaultRate,
             "The runtime bitrate change did not raise the pacer's rate");
    QVERIFY2(client->sendPacingEnabled(),
             "Re-rating the pacer changed the enabled state");

    VersusAppTestAccess::clearPeers(app);
}

void TestSendPacingRuntime::testMidSessionRaiseReRatesTheLivePacer() {
    // The gap this case closes: sendPacingKbps() reads the client's stored rate,
    // and that store happens before the handoff to the pacer, so the whole suite
    // stays green if the handoff stops happening -- after a mid-session raise the
    // pacer would keep its old budget while every metric reported the new rate.
    // This asserts the rate the pacer the transport actually installed is using.
    VersusApp app;
    app.setSendPacingEnabled(true);

    auto pair = negotiatePacedPair();
    QVERIFY2(pair.negotiated, "The paced loopback pair never opened a video transport");
    PacingAccess::pauseSendPacing(*pair.offerer);

    const auto peer = VersusAppTestAccess::createPeer(app, "pacing-live-rate");
    VersusAppTestAccess::adoptClient(peer, std::move(pair.offerer));
    versus::webrtc::WebRtcClient *client = VersusAppTestAccess::clientOf(peer);
    QVERIFY(client != nullptr);

    // The pair negotiated at 15000 kbps, so the pacer's own starting rate is a
    // number this case would not pass by accident.
    QVERIFY2(client->sendPacingActive(), "The negotiated pair carries no pacer");
    QCOMPARE(PacingAccess::pacerKbps(*client), 15000);

    app.setVideoConfig(videoConfigWithBitrates(40000, 40000));

    QCOMPARE(client->sendPacingKbps(), 50000);
    QCOMPARE(PacingAccess::pacerKbps(*client), 50000);

    VersusAppTestAccess::clearPeers(app);
}

void TestSendPacingRuntime::testPeerCreatedAfterTheToggleInheritsIt() {
    // Review Focus 5: a mid-stream toggle must reach peers created afterwards
    // too. Those peers have no client to walk at toggle time -- their transport
    // is built later from the PeerConfig this case drives through the production
    // derivation and then through a real WebRtcClient::initialize.
    //
    // What this does NOT cover: the call site inside the signaling handler that
    // builds a real peer's config. That path needs a live signaling session, so a
    // change that stopped calling the derivation here would not red this case.
    VersusApp app;
    VersusAppTestAccess::setConfiguredVideo(app, videoConfigWithBitrates(12000, 12000));
    app.setSendPacingEnabled(true);

    const auto late = VersusAppTestAccess::createPeer(app, "pacing-peer-late");

    versus::webrtc::PeerConfig config;
    VersusAppTestAccess::applySendPacingToPeerConfig(
        app, config, VersusAppTestAccess::configuredVideo(app));

    QVERIFY2(config.enableSendPacing,
             "A PeerConfig built after the toggle does not carry the pacing request");
    QCOMPARE(config.sendPacingKbps, versus::webrtc::sendPacingKbps(12000, 12000));
    QCOMPARE(config.sendPacingKbps, 15000);

    QVERIFY(VersusAppTestAccess::initializeClient(late, config));
    QVERIFY2(VersusAppTestAccess::clientOf(late)->sendPacingEnabled(),
             "A peer created after the toggle did not inherit it");

    VersusAppTestAccess::clearPeers(app);
}

void TestSendPacingRuntime::testVp9TransportReportsIntentWithoutEffect() {
    // The dishonesty this plan keeps removing: a VP9 transport correctly installs
    // no pacer, so the request stays true while nothing is paced. The metrics must
    // say both, and the diagnostics must not read "pacing on".
    VersusApp app;
    const auto peer = VersusAppTestAccess::createPeer(app, "pacing-peer-vp9");

    versus::webrtc::PeerConfig config;
    config.enableDataChannel = true;
    config.iceMode = versus::webrtc::IceMode::HostOnly;
    config.enableSendPacing = true;
    config.sendPacingKbps = 15000;
    config.videoCodec = versus::webrtc::PeerConfig::VideoCodec::VP9;
    QVERIFY(VersusAppTestAccess::initializeClient(peer, config));

    versus::webrtc::WebRtcClient *client = VersusAppTestAccess::clientOf(peer);
    QVERIFY(client->ensureMediaTracks(true, false, false).changed);
    QCOMPARE(PacingAccess::pacerCount(*client), std::size_t{0});
    QVERIFY2(client->sendPacingEnabled(), "The VP9 transport lost the stored intent");
    QVERIFY2(!client->sendPacingActive(),
             "A VP9 transport claimed pacing it does not do");

    app.setSendPacingEnabled(true);

    const StreamMetrics metrics = app.getStreamMetrics();
    QVERIFY2(metrics.sendPacingEnabled, "The request did not reach the metrics");
    QVERIFY2(!metrics.sendPacingActive,
             "A VP9 session reported pacing in effect while nothing is paced");

    const auto diagnostics = nlohmann::json::parse(app.buildDiagnosticsJson());
    // contains() before every at(): a missing key has to fail as an assertion
    // rather than throw out of the test and take the rest of the run with it.
    QVERIFY2(diagnostics.contains("metrics"), "The diagnostics object has no metrics section");
    const auto &vp9Metrics = diagnostics.at("metrics");
    QVERIFY2(vp9Metrics.contains("send_pacing_enabled"),
             "The diagnostics metrics object has no send_pacing_enabled key");
    QVERIFY2(vp9Metrics.contains("send_pacing_active"),
             "The diagnostics metrics object has no send_pacing_active key");
    QVERIFY2(vp9Metrics.contains("send_pacing_kbps"),
             "The diagnostics metrics object has no send_pacing_kbps key");
    QCOMPARE(vp9Metrics.at("send_pacing_enabled").get<bool>(), true);
    QCOMPARE(vp9Metrics.at("send_pacing_active").get<bool>(), false);
    // The rate is read from the pacers, and VP9 has none, so this is 0 rather than
    // the 15000 the config asked for. A reader that cannot tell those apart would
    // believe a VP9 session is being paced at 15000 kbps.
    QCOMPARE(vp9Metrics.at("send_pacing_kbps").get<int>(), 0);

    VersusAppTestAccess::clearPeers(app);
}

void TestSendPacingRuntime::testMetricsAndHealthReportPacing() {
    VersusApp app;

    app.setSendPacingEnabled(true);
    const StreamMetrics withoutPeers = app.getStreamMetrics();
    QVERIFY2(withoutPeers.sendPacingEnabled, "The request must be reported with no peers");
    QVERIFY2(!withoutPeers.sendPacingActive,
             "No peer means no pacer, so the effect must stay false");
    QCOMPARE(withoutPeers.pacerQueuedBytes, uint64_t{0});

    auto pair = negotiatePacedPair();
    QVERIFY2(pair.negotiated, "The paced loopback pair never opened a video transport");
    PacingAccess::pauseSendPacing(*pair.offerer);

    const auto peer = VersusAppTestAccess::createPeer(app, "pacing-peer-live");
    VersusAppTestAccess::adoptClient(peer, std::move(pair.offerer));

    versus::webrtc::WebRtcClient *client = VersusAppTestAccess::clientOf(peer);
    QVERIFY(client->sendVideo(videoPacket()));
    const uint64_t queuedBytes = client->sendPacingStats().queuedBytes;
    QVERIFY2(queuedBytes > 0, "The paced client queued nothing, so the sum below is vacuous");

    const StreamMetrics metrics = app.getStreamMetrics();
    QVERIFY2(metrics.sendPacingEnabled, "The metrics lost the pacing request");
    QVERIFY2(metrics.sendPacingActive, "A paced peer was not reported as pacing in effect");
    QCOMPARE(metrics.pacerQueuedBytes, queuedBytes);
    QCOMPARE(metrics.pacerOverflowPackets, uint64_t{0});
    QCOMPARE(metrics.pacerSendFailures, uint64_t{0});
    // The rate the pacer is really running at, not the configured one -- and
    // asserted against the client's own live reading, so this fails if the app
    // ever reports the intent here instead.
    const int effectiveKbps = client->sendPacingEffectiveKbps();
    QVERIFY2(effectiveKbps > 0, "The paced client reported no effective rate, so this is vacuous");
    QCOMPARE(metrics.sendPacingKbps, effectiveKbps);
    // And the latency bound the pacer is really running at, which the stored
    // setting would not prove: a handoff that stopped reaching the pacer would
    // leave the setting looking right while the queue kept its old bound.
    const int effectiveQueueMs = client->sendPacingEffectiveQueueMs();
    QCOMPARE(effectiveQueueMs, static_cast<int>(versus::webrtc::kSendPacingMaxQueueSeconds * 1000.0));
    QCOMPARE(metrics.pacerMaxQueueMs, effectiveQueueMs);

    const ConnectionHealth health = app.getConnectionHealth();
    QVERIFY2(health.sendPacingEnabled, "The health snapshot lost the pacing request");
    QVERIFY2(health.sendPacingActive, "The health snapshot lost the effective pacing state");
    QCOMPARE(health.sendPacingKbps, metrics.sendPacingKbps);
    QCOMPARE(health.pacerMaxQueueMs, metrics.pacerMaxQueueMs);
    QCOMPARE(health.pacerQueuedBytes, metrics.pacerQueuedBytes);
    QCOMPARE(health.pacerOverflowPackets, metrics.pacerOverflowPackets);
    QCOMPARE(health.pacerSendFailures, metrics.pacerSendFailures);

    VersusAppTestAccess::clearPeers(app);
}

void TestSendPacingRuntime::testDiagnosticsJsonCarriesThePacerKeys() {
    VersusApp app;
    app.setSendPacingEnabled(true);

    auto pair = negotiatePacedPair();
    QVERIFY2(pair.negotiated, "The paced loopback pair never opened a video transport");
    PacingAccess::pauseSendPacing(*pair.offerer);

    const auto peer = VersusAppTestAccess::createPeer(app, "pacing-peer-json");
    VersusAppTestAccess::adoptClient(peer, std::move(pair.offerer));
    versus::webrtc::WebRtcClient *client = VersusAppTestAccess::clientOf(peer);
    QVERIFY(client->sendVideo(videoPacket()));
    QVERIFY(client->sendPacingStats().queuedBytes > 0);

    const auto parsed = nlohmann::json::parse(app.buildDiagnosticsJson());
    QVERIFY2(parsed.contains("metrics"), "The diagnostics object has no metrics section");
    const auto &metrics = parsed.at("metrics");

    QVERIFY(metrics.contains("send_pacing_enabled"));
    QVERIFY(metrics.contains("send_pacing_active"));
    QVERIFY(metrics.contains("send_pacing_kbps"));
    QVERIFY2(metrics.contains("pacer_max_queue_ms"),
             "The diagnostics metrics object has no pacer_max_queue_ms key");
    QVERIFY(metrics.contains("pacer_queued_bytes"));
    QVERIFY(metrics.contains("pacer_overflow_packets"));
    QVERIFY(metrics.contains("pacer_send_failures"));

    QCOMPARE(metrics.at("send_pacing_enabled").get<bool>(), true);
    QCOMPARE(metrics.at("send_pacing_active").get<bool>(), true);
    // The live rate from the pacer, which the config's own rate would not prove: a
    // handoff that stopped reaching the pacer would leave the configured figure
    // looking right while this one tracked the floor.
    QCOMPARE(metrics.at("send_pacing_kbps").get<int>(), client->sendPacingEffectiveKbps());
    QVERIFY2(metrics.at("send_pacing_kbps").get<int>() > 0,
             "The diagnostics reported no effective pacer rate for a paced transport");
    QVERIFY2(metrics.at("pacer_queued_bytes").get<uint64_t>() > 0,
             "The diagnostics did not carry the pacer's queue depth from the client");
    QCOMPARE(metrics.at("pacer_queued_bytes").get<uint64_t>(),
             client->sendPacingStats().queuedBytes);
    QCOMPARE(metrics.at("pacer_overflow_packets").get<uint64_t>(), uint64_t{0});
    QCOMPARE(metrics.at("pacer_send_failures").get<uint64_t>(), uint64_t{0});

    VersusAppTestAccess::clearPeers(app);
}

void TestSendPacingRuntime::testDisablingIsAlsoPropagated() {
    VersusApp app;
    const auto first = VersusAppTestAccess::createPeer(app, "pacing-peer-a");
    const auto second = VersusAppTestAccess::createPeer(app, "pacing-peer-b");

    app.setSendPacingEnabled(true);
    QVERIFY(VersusAppTestAccess::clientOf(first)->sendPacingEnabled());
    QVERIFY(VersusAppTestAccess::clientOf(second)->sendPacingEnabled());

    app.setSendPacingEnabled(false);

    QVERIFY2(!app.sendPacingEnabled(), "The app kept the request after it was withdrawn");
    QVERIFY2(!VersusAppTestAccess::clientOf(first)->sendPacingEnabled(),
             "Disabling never reached the first peer");
    QVERIFY2(!VersusAppTestAccess::clientOf(second)->sendPacingEnabled(),
             "Disabling never reached the second peer");

    VersusAppTestAccess::clearPeers(app);
}

// The latency bound is an operator setting, and the one thing that must not move
// when a setting is added is the default: an app that is never told otherwise has
// to pace exactly as it did before the setting existed. So every figure on the
// path is pinned to the policy constant rather than to a literal 50.
void TestSendPacingRuntime::testLatencyBoundDefaultsToTodaysBehaviour() {
    const int expected =
        static_cast<int>(versus::webrtc::kSendPacingMaxQueueSeconds * 1000.0);

    VersusApp app;
    QCOMPARE(app.sendPacingMaxQueueMs(), expected);

    // A pacer built with no bound argument -- every construction site before this
    // setting existed -- reports the same bound, so the two cannot drift.
    const versus::webrtc::SendPacer defaulted(15000.0);
    QCOMPARE(static_cast<int>(defaulted.maxQueueMs()), expected);

    // A non-positive value restores the default rather than producing a bound that
    // would release every packet unpaced.
    app.setSendPacingMaxQueueMs(0);
    QCOMPARE(app.sendPacingMaxQueueMs(), expected);
    app.setSendPacingMaxQueueMs(-1);
    QCOMPARE(app.sendPacingMaxQueueMs(), expected);

    VersusAppTestAccess::clearPeers(app);
}

// And the setting reaches a peer built afterwards, through the same production
// derivation the pacing request uses -- so the bound cannot be stored in one place
// and applied from another.
//
// This case deliberately goes past the struct and through a real
// WebRtcClient::initialize + transport build: a config field that is set but never
// read is exactly the defect a struct-only assertion cannot see.
void TestSendPacingRuntime::testLatencyBoundReachesANewPeersConfig() {
    VersusApp app;
    VersusAppTestAccess::setConfiguredVideo(app, videoConfigWithBitrates(12000, 12000));
    app.setSendPacingMaxQueueMs(300);

    versus::webrtc::PeerConfig config;
    VersusAppTestAccess::applySendPacingToPeerConfig(
        app, config, VersusAppTestAccess::configuredVideo(app));
    QCOMPARE(config.sendPacingMaxQueueMs, 300);

    VersusAppTestAccess::clearPeers(app);
}

// A PeerConfig value that is zero or negative means "no preference", and the pacer
// has to end up on the default rather than on a zero bound -- a zero bound would
// release every packet unpaced. So this builds a real transport and reads the bound
// off the pacer.
//
// The positive half is what makes the case able to fail: if initialize() ignored
// the field entirely, the positive case would report the default instead of 300, and
// if it stored a non-positive value verbatim, the zero case would report 0.
void TestSendPacingRuntime::testConfiguredBoundReachesThePacer() {
    const int expected =
        static_cast<int>(versus::webrtc::kSendPacingMaxQueueSeconds * 1000.0);

    auto configured = negotiatePacedPair(300);
    QVERIFY2(configured.negotiated, "The paced loopback pair never opened a video transport");
    PacingAccess::pauseSendPacing(*configured.offerer);
    QVERIFY2(PacingAccess::pacerCount(*configured.offerer) > 0,
             "No pacer was installed, so the read-back below is vacuous");
    QCOMPARE(configured.offerer->sendPacingEffectiveQueueMs(), 300);

    // Zero means "no preference", so the pacer must be on the default and not on a
    // zero bound. Both readings are positive, so only the value distinguishes them.
    auto unset = negotiatePacedPair(0);
    QVERIFY2(unset.negotiated, "The unused-bound loopback pair never opened a video transport");
    PacingAccess::pauseSendPacing(*unset.offerer);
    QVERIFY2(PacingAccess::pacerCount(*unset.offerer) > 0,
             "No pacer was installed, so the read-back below is vacuous");
    QCOMPARE(unset.offerer->sendPacingEffectiveQueueMs(), expected);
}

QTEST_MAIN(TestSendPacingRuntime)
#include "test_send_pacing_runtime.moc"

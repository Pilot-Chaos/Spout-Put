#include <QtTest>

#include "versus/app/versus_app.h"
#include "versus/receiver/viewer_session.h"

#include <optional>
#include <string>
#include <vector>

using namespace versus::app;
using namespace versus::video;
using namespace versus::receiver;

namespace {

class FakeViewerSignalingPort final : public ViewerSignalingPort {
  public:
    void setCallbacks(Callbacks callbacks) override { cb_ = std::move(callbacks); }
    bool connect(const std::string &) override { return true; }
    void disconnect() override {}
    void configureCredentials(const ViewerConfig &) override {}
    bool joinRoom(const ViewerConfig &) override { return true; }
    bool requestStream(const std::string &) override { return true; }
    bool sendAnswer(const std::string &uuid,
                    const std::string &session,
                    const std::string &sdp) override
    {
        sentAnswers.push_back({uuid, session, sdp});
        return true;
    }
    bool sendCandidate(const std::string &, const std::string &, const std::string &,
                       const std::string &, int) override
    {
        return true;
    }
    [[nodiscard]] std::string plannedPlayId(const std::string &streamId) const override
    {
        return streamId;
    }

    void deliverOffer(const std::string &uuid, const std::string &session, const std::string &sdp)
    {
        if (cb_.onOffer) {
            cb_.onOffer(uuid, session, sdp);
        }
    }

    struct AnswerRecord {
        std::string uuid;
        std::string session;
        std::string sdp;
    };

    Callbacks cb_;
    std::vector<AnswerRecord> sentAnswers;
};

std::string buildOfferWithCodec(const char *codecName)
{
    return std::string("v=0\r\n"
                       "o=- 1 2 IN IP4 127.0.0.1\r\n"
                       "s=-\r\n"
                       "t=0 0\r\n"
                       "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
                       "c=IN IP4 0.0.0.0\r\n"
                       "a=mid:0\r\n"
                       "a=sendonly\r\n"
                       "a=rtcp-mux\r\n"
                       "a=setup:actpass\r\n"
                       "a=ice-ufrag:testufrag\r\n"
                       "a=ice-pwd:testicepassword1234567890\r\n"
                       "a=fingerprint:sha-256 "
                       "00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:"
                       "00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00\r\n"
                       "a=rtpmap:96 ") +
           codecName + "/90000\r\n";
}

}  // namespace

class TestCodecFallbackLadder : public QObject {
    Q_OBJECT

  private slots:
    void hardwareLadderExcludesVp9AndVp8AndRespects4096Limit()
    {
        // AV1 -> H265 -> H264 -> nullopt
        QCOMPARE(nextFallbackCodec(versus::video::VideoCodec::AV1, 1920, 1080, true),
                 std::optional<versus::video::VideoCodec>(versus::video::VideoCodec::H265));
        QCOMPARE(nextFallbackCodec(versus::video::VideoCodec::H265, 1920, 1080, true),
                 std::optional<versus::video::VideoCodec>(versus::video::VideoCodec::H264));
        QCOMPARE(nextFallbackCodec(versus::video::VideoCodec::H264, 1920, 1080, true),
                 std::nullopt);

        // Skip HEVC directly to H.264 when hevcAvailable is false (<= 4096)
        QCOMPARE(nextFallbackCodec(versus::video::VideoCodec::AV1, 1920, 1080, false),
                 std::optional<versus::video::VideoCodec>(versus::video::VideoCodec::H264));

        // Refuse H.264 above 4096px packed axis
        QCOMPARE(nextFallbackCodec(versus::video::VideoCodec::H265, 5120, 1440, true),
                 std::nullopt);
        QCOMPARE(nextFallbackCodec(versus::video::VideoCodec::AV1, 5120, 1440, false),
                 std::nullopt);

        // VP9 and VP8 are legacy/CPU-only for encode and NEVER in the fallback path
        QCOMPARE(nextFallbackCodec(versus::video::VideoCodec::VP9, 1920, 1080, true),
                 std::nullopt);
        QCOMPARE(nextFallbackCodec(versus::video::VideoCodec::VP8, 1920, 1080, true),
                 std::nullopt);
    }

    void allowlistAndSdpRejectionHelpersWorkCleanly()
    {
        QVERIFY(isViewerCodecAllowed(ViewerCodec::AV1, {}));
        QVERIFY(isViewerCodecAllowed(ViewerCodec::H265, {}));
        QVERIFY(isViewerCodecAllowed(ViewerCodec::H264, {}));
        QVERIFY(!isViewerCodecAllowed(ViewerCodec::None, {}));

        const std::vector<std::string> h264AndHevc = {"h.264", "hevc"};
        QVERIFY(isViewerCodecAllowed(ViewerCodec::H264, h264AndHevc));
        QVERIFY(isViewerCodecAllowed(ViewerCodec::H265, h264AndHevc));
        QVERIFY(!isViewerCodecAllowed(ViewerCodec::AV1, h264AndHevc));

        const std::string sdp =
            "v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\nm=video 49170 UDP/TLS/RTP/SAVPF 96\r\n";
        const std::string rejected = rejectVideoMLineInSdp(sdp);
        QVERIFY(rejected.find("m=video 0 UDP/TLS/RTP/SAVPF 96") != std::string::npos);
        QVERIFY(rejected.find("m=audio 9 UDP/TLS/RTP/SAVPF 111") != std::string::npos);
    }

    void viewerSessionRejectsUnsupportedAv1AndAcceptsFollowUpHevc()
    {
        FakeViewerSignalingPort port;
        ViewerConfig cfg;
        cfg.streamId = "stream1";
        cfg.allowedVideoCodecs = {"H264", "H265"};

        ViewerSession session(&port, cfg);
        QVERIFY(session.start());
        QCOMPARE(session.state(), ViewerState::WaitingOffer);

        // 1. AV1 offer is rejected with m=video 0 and session stays in WaitingOffer.
        port.deliverOffer("peer-uuid-1", "sess-1", buildOfferWithCodec("AV1"));
        QCOMPARE(port.sentAnswers.size(), std::size_t{1});
        QVERIFY(port.sentAnswers[0].sdp.find("m=video 0 ") != std::string::npos);
        QCOMPARE(session.state(), ViewerState::WaitingOffer);

        // 2. Publisher steps down to H265 on the same session and offer succeeds.
        port.deliverOffer("peer-uuid-1", "sess-1", buildOfferWithCodec("H265"));
        QCOMPARE(port.sentAnswers.size(), std::size_t{2});
        QVERIFY(port.sentAnswers[1].sdp.find("m=video 0 ") == std::string::npos);
        QCOMPARE(session.codec(), ViewerCodec::H265);
    }
};

QTEST_MAIN(TestCodecFallbackLadder)
#include "test_codec_fallback_ladder.moc"

#include <QtTest>

#include "versus/sender/sender_worker_protocol.h"

using namespace versus::sender;
using namespace versus::app;
using namespace versus::video;
using namespace versus::webrtc;

class TestSenderWorkerProtocol : public QObject {
    Q_OBJECT

  private slots:
    void startCommandRoundTripPreservesAllFields()
    {
        SenderCommand cmd;
        cmd.kind = SenderCommandKind::Start;
        cmd.start.slot = 3;
        cmd.start.logPath = "C:/logs/sender_3.log";
        cmd.start.videoSourceMode = VideoSourceMode::Spout;
        cmd.start.selectedSourceId = "SpoutCamA";
        cmd.start.encoderConfig.codec = VideoCodec::AV1;
        cmd.start.encoderConfig.preferredHardware = HardwareEncoder::NVENC;
        cmd.start.encoderConfig.explicitEncoderSelection = true;
        cmd.start.encoderConfig.width = 1920;
        cmd.start.encoderConfig.height = 1080;
        cmd.start.encoderConfig.frameRate = 60;
        cmd.start.encoderConfig.bitrate = 12000;
        cmd.start.encoderConfig.alphaPacking = AlphaPacking::SideBySideHorizontal;
        cmd.start.startOptions.streamId = "stream_alpha";
        cmd.start.startOptions.room = "room_x";
        cmd.start.startOptions.password = "pw123";
        cmd.start.startOptions.label = "Main Camera";
        cmd.start.startOptions.autoCodecFallback = false;
        cmd.start.startOptions.iceMode = IceMode::Relay;
        cmd.start.audioSourceMode = AudioSourceMode::SelectedWindow;
        cmd.start.includeMicrophone = true;
        cmd.start.microphoneDeviceId = "mic-dev-1";
        cmd.start.primaryAudioGain = 1.25f;
        cmd.start.microphoneAudioGain = 0.75f;
        cmd.start.audioLimiterEnabled = false;
        cmd.start.primaryMuted = true;
        cmd.start.microphoneMuted = false;
        cmd.start.audioBitrateKbps = 192;
        cmd.start.audioChannels = 2;
        cmd.start.pcmAudio = false;
        cmd.start.audioRed = true;
        cmd.start.sendPacingEnabled = true;
        cmd.start.sendPacingMaxQueueMs = 75;
        cmd.start.packedAlphaShoulderClamp = true;

        const std::string line = encodeSenderCommand(cmd);
        QVERIFY(line.find('\n') == std::string::npos);

        const auto decoded = decodeSenderCommand(line);
        QVERIFY(decoded.has_value());
        QCOMPARE(decoded->kind, SenderCommandKind::Start);
        QCOMPARE(decoded->start.slot, 3);
        QCOMPARE(decoded->start.logPath, std::string("C:/logs/sender_3.log"));
        QCOMPARE(decoded->start.videoSourceMode, VideoSourceMode::Spout);
        QCOMPARE(decoded->start.selectedSourceId, std::string("SpoutCamA"));
        QCOMPARE(decoded->start.encoderConfig.codec, VideoCodec::AV1);
        QCOMPARE(decoded->start.encoderConfig.width, 1920);
        QCOMPARE(decoded->start.encoderConfig.alphaPacking, AlphaPacking::SideBySideHorizontal);
        QCOMPARE(decoded->start.startOptions.streamId, std::string("stream_alpha"));
        QCOMPARE(decoded->start.startOptions.autoCodecFallback, false);
        QCOMPARE(decoded->start.startOptions.iceMode, IceMode::Relay);
        QCOMPARE(decoded->start.includeMicrophone, true);
        QCOMPARE(decoded->start.microphoneDeviceId, std::string("mic-dev-1"));
        QCOMPARE(decoded->start.primaryMuted, true);
        QCOMPARE(decoded->start.sendPacingEnabled, true);
        QCOMPARE(decoded->start.sendPacingMaxQueueMs, 75);
        QCOMPARE(decoded->start.packedAlphaShoulderClamp, true);
    }

    void controlCommandsAndEventsRoundTripCleanly()
    {
        {
            SenderCommand c;
            c.kind = SenderCommandKind::SetLiveBitrate;
            c.liveBitrateKbps = 8500;
            const auto d = decodeSenderCommand(encodeSenderCommand(c));
            QVERIFY(d.has_value());
            QCOMPARE(d->kind, SenderCommandKind::SetLiveBitrate);
            QCOMPARE(d->liveBitrateKbps, 8500);
        }
        {
            SenderCommand c;
            c.kind = SenderCommandKind::SetMutes;
            c.primaryMuted = true;
            c.microphoneMuted = true;
            const auto d = decodeSenderCommand(encodeSenderCommand(c));
            QVERIFY(d.has_value());
            QCOMPARE(d->kind, SenderCommandKind::SetMutes);
            QCOMPARE(d->primaryMuted, true);
            QCOMPARE(d->microphoneMuted, true);
        }
        {
            SenderCommand c;
            c.kind = SenderCommandKind::SetSendPacing;
            c.sendPacingEnabled = true;
            c.sendPacingMaxQueueMs = 60;
            const auto d = decodeSenderCommand(encodeSenderCommand(c));
            QVERIFY(d.has_value());
            QCOMPARE(d->kind, SenderCommandKind::SetSendPacing);
            QCOMPARE(d->sendPacingMaxQueueMs, 60);
        }
        {
            SenderCommand c;
            c.kind = SenderCommandKind::SetShoulderClamp;
            c.packedAlphaShoulderClamp = true;
            const auto d = decodeSenderCommand(encodeSenderCommand(c));
            QVERIFY(d.has_value());
            QCOMPARE(d->kind, SenderCommandKind::SetShoulderClamp);
            QCOMPARE(d->packedAlphaShoulderClamp, true);
        }
        for (auto kind : {SenderCommandKind::Stop, SenderCommandKind::RefreshPeerTransports,
                          SenderCommandKind::GetDiagnostics}) {
            SenderCommand c;
            c.kind = kind;
            const auto d = decodeSenderCommand(encodeSenderCommand(c));
            QVERIFY(d.has_value());
            QCOMPARE(d->kind, kind);
        }

        {
            SenderEvent ev;
            ev.kind = SenderEventKind::State;
            ev.state = "live";
            ev.detail = "Connected";
            ev.liveInfo.encoderName = "av1_nvenc";
            ev.liveInfo.codecName = "AV1";
            ev.liveInfo.hardwareEncoder = true;
            ev.liveInfo.shareLink = "https://vdo.ninja/?view=abc";
            const auto d = decodeSenderEvent(encodeSenderEvent(ev));
            QVERIFY(d.has_value());
            QCOMPARE(d->kind, SenderEventKind::State);
            QCOMPARE(d->state, std::string("live"));
            QCOMPARE(d->liveInfo.encoderName, std::string("av1_nvenc"));
            QCOMPARE(d->liveInfo.hardwareEncoder, true);
            QCOMPARE(d->liveInfo.shareLink, std::string("https://vdo.ninja/?view=abc"));
        }
        {
            SenderEvent ev;
            ev.kind = SenderEventKind::Stats;
            ev.stats.metrics.frameRate = 59.9;
            ev.stats.metrics.videoBitrateKbps = 9500.0;
            ev.stats.codecName = "H265";
            ev.stats.hardwareEncoder = true;
            const auto d = decodeSenderEvent(encodeSenderEvent(ev));
            QVERIFY(d.has_value());
            QCOMPARE(d->kind, SenderEventKind::Stats);
            QVERIFY(qFuzzyCompare(d->stats.metrics.frameRate, 59.9));
            QVERIFY(qFuzzyCompare(d->stats.metrics.videoBitrateKbps, 9500.0));
        }
        {
            SenderEvent ev;
            ev.kind = SenderEventKind::RuntimeEvent;
            ev.message = "fallback applied";
            ev.fatal = false;
            const auto d = decodeSenderEvent(encodeSenderEvent(ev));
            QVERIFY(d.has_value());
            QCOMPARE(d->kind, SenderEventKind::RuntimeEvent);
            QCOMPARE(d->message, std::string("fallback applied"));
            QCOMPARE(d->fatal, false);
        }
        {
            SenderEvent ev;
            ev.kind = SenderEventKind::Diagnostics;
            ev.diagnosticsJson = "{\"schema\":\"spout-put-diagnostics-v1\"}";
            const auto d = decodeSenderEvent(encodeSenderEvent(ev));
            QVERIFY(d.has_value());
            QCOMPARE(d->kind, SenderEventKind::Diagnostics);
            QVERIFY(!d->diagnosticsJson.empty());
        }
    }

    void malformedOrUnknownLinesReturnNullopt()
    {
        QVERIFY(!decodeSenderCommand("").has_value());
        QVERIFY(!decodeSenderCommand("not json").has_value());
        QVERIFY(!decodeSenderCommand("{\"cmd\":\"unknown\"}").has_value());
        QVERIFY(!decodeSenderEvent("").has_value());
        QVERIFY(!decodeSenderEvent("[]").has_value());
        QVERIFY(!decodeSenderEvent("{\"event\":\"mystery\"}").has_value());
    }
};

QTEST_MAIN(TestSenderWorkerProtocol)
#include "test_sender_worker_protocol.moc"

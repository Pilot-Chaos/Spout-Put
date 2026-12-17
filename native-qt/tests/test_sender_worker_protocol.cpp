#include <QtTest>

#include "versus/sender/sender_worker.h"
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
        cmd.start.videoSourceMode = VideoSourceMode::Camera;
        cmd.start.selectedSourceId = "SpoutCamA";
        cmd.start.cameraCaptureWidth = 1920;
        cmd.start.cameraCaptureHeight = 1080;
        cmd.start.cameraCaptureFps = 30;
        EncoderConfig &enc = cmd.start.encoderConfig;
        enc.codec = VideoCodec::AV1;
        enc.preferredHardware = HardwareEncoder::NVENC;
        enc.explicitEncoderSelection = true;
        enc.forceFfmpegNvenc = true;
        enc.preferInProcessMf = true;
        enc.ffmpegPath = "C:/tools/ffmpeg.exe";
        enc.ffmpegOptions = "-tune zerolatency";
        enc.requireEveryFrameKeyframe = true;
        enc.enableAlpha = true;
        enc.alphaBackgroundMode = AlphaBackgroundMode::Chroma;
        enc.alphaBackgroundRed = 12;
        enc.alphaBackgroundGreen = 34;
        enc.alphaBackgroundBlue = 56;
        enc.alphaPacking = AlphaPacking::SideBySideHorizontal;
        enc.prefersNv12Frames = true;
        enc.width = 2560;
        enc.height = 1440;
        enc.frameRate = 120;
        enc.bitrate = 18000;
        enc.minBitrate = 9000;
        enc.maxBitrate = 21000;
        enc.gopSize = 120;
        enc.bFrames = 2;
        enc.lowLatency = false;
        StartOptions &opts = cmd.start.startOptions;
        opts.output.protocol = versus::output::Protocol::Srt;
        opts.output.url = "srt://ingest.example:9000";
        opts.output.bearerToken = "bearer-xyz";
        opts.output.streamKey = "key-123";
        opts.output.streamId = "out-stream";
        opts.output.passphrase = "pass-456";
        opts.output.latencyMs = 350;
        opts.output.aacBitrateKbps = 160;
        opts.streamId = "stream_alpha";
        opts.room = "room_x";
        opts.password = "pw123";
        opts.label = "Main Camera";
        opts.server = "wss://wss.example:443";
        opts.salt = "salt_x";
        opts.maxViewers = 25;
        opts.roomModeLqEnabled = false;
        opts.remoteControlEnabled = true;
        opts.remoteControlToken = "token_abc";
        opts.iceMode = IceMode::HostOnly;
        opts.autoCodecFallback = false;
        cmd.start.audioSourceMode = AudioSourceMode::DefaultMicrophone;
        cmd.start.includeMicrophone = true;
        cmd.start.microphoneDeviceId = "mic-dev-1";
        cmd.start.primaryAudioGain = 1.25f;
        cmd.start.microphoneAudioGain = 0.75f;
        cmd.start.audioLimiterEnabled = false;
        cmd.start.primaryMuted = true;
        cmd.start.microphoneMuted = true;
        cmd.start.audioBitrateKbps = 192;
        cmd.start.audioChannels = 6;
        cmd.start.pcmAudio = false;
        cmd.start.audioRed = false;
        cmd.start.sendPacingEnabled = true;
        cmd.start.sendPacingMaxQueueMs = 75;
        cmd.start.packedAlphaShoulderClamp = true;

        const std::string line = encodeSenderCommand(cmd);
        QVERIFY(line.find('\n') == std::string::npos);

        const auto decoded = decodeSenderCommand(line);
        QVERIFY(decoded.has_value());
        QCOMPARE(decoded->kind, SenderCommandKind::Start);
        const SenderStartConfig &d = decoded->start;
        QCOMPARE(d.slot, 3);
        QCOMPARE(d.logPath, std::string("C:/logs/sender_3.log"));
        QCOMPARE(d.videoSourceMode, VideoSourceMode::Camera);
        QCOMPARE(d.selectedSourceId, std::string("SpoutCamA"));
        QCOMPARE(d.cameraCaptureWidth, 1920);
        QCOMPARE(d.cameraCaptureHeight, 1080);
        QCOMPARE(d.cameraCaptureFps, 30);

        QCOMPARE(d.encoderConfig.codec, VideoCodec::AV1);
        QCOMPARE(d.encoderConfig.preferredHardware, HardwareEncoder::NVENC);
        QCOMPARE(d.encoderConfig.explicitEncoderSelection, true);
        QCOMPARE(d.encoderConfig.forceFfmpegNvenc, true);
        QCOMPARE(d.encoderConfig.preferInProcessMf, true);
        QCOMPARE(d.encoderConfig.ffmpegPath, std::string("C:/tools/ffmpeg.exe"));
        QCOMPARE(d.encoderConfig.ffmpegOptions, std::string("-tune zerolatency"));
        QCOMPARE(d.encoderConfig.requireEveryFrameKeyframe, true);
        QCOMPARE(d.encoderConfig.enableAlpha, true);
        QCOMPARE(d.encoderConfig.alphaBackgroundMode, AlphaBackgroundMode::Chroma);
        QCOMPARE(static_cast<int>(d.encoderConfig.alphaBackgroundRed), 12);
        QCOMPARE(static_cast<int>(d.encoderConfig.alphaBackgroundGreen), 34);
        QCOMPARE(static_cast<int>(d.encoderConfig.alphaBackgroundBlue), 56);
        QCOMPARE(d.encoderConfig.alphaPacking, AlphaPacking::SideBySideHorizontal);
        QCOMPARE(d.encoderConfig.prefersNv12Frames, true);
        QCOMPARE(d.encoderConfig.width, 2560);
        QCOMPARE(d.encoderConfig.height, 1440);
        QCOMPARE(d.encoderConfig.frameRate, 120);
        QCOMPARE(d.encoderConfig.bitrate, 18000);
        QCOMPARE(d.encoderConfig.minBitrate, 9000);
        QCOMPARE(d.encoderConfig.maxBitrate, 21000);
        QCOMPARE(d.encoderConfig.gopSize, 120);
        QCOMPARE(d.encoderConfig.bFrames, 2);
        QCOMPARE(d.encoderConfig.lowLatency, false);

        QCOMPARE(d.startOptions.output.protocol, versus::output::Protocol::Srt);
        QCOMPARE(d.startOptions.output.url, std::string("srt://ingest.example:9000"));
        QCOMPARE(d.startOptions.output.bearerToken, std::string("bearer-xyz"));
        QCOMPARE(d.startOptions.output.streamKey, std::string("key-123"));
        QCOMPARE(d.startOptions.output.streamId, std::string("out-stream"));
        QCOMPARE(d.startOptions.output.passphrase, std::string("pass-456"));
        QCOMPARE(d.startOptions.output.latencyMs, 350);
        QCOMPARE(d.startOptions.output.aacBitrateKbps, 160);
        QCOMPARE(d.startOptions.streamId, std::string("stream_alpha"));
        QCOMPARE(d.startOptions.room, std::string("room_x"));
        QCOMPARE(d.startOptions.password, std::string("pw123"));
        QCOMPARE(d.startOptions.label, std::string("Main Camera"));
        QCOMPARE(d.startOptions.server, std::string("wss://wss.example:443"));
        QCOMPARE(d.startOptions.salt, std::string("salt_x"));
        QCOMPARE(d.startOptions.maxViewers, 25);
        QCOMPARE(d.startOptions.roomModeLqEnabled, false);
        QCOMPARE(d.startOptions.remoteControlEnabled, true);
        QCOMPARE(d.startOptions.remoteControlToken, std::string("token_abc"));
        QCOMPARE(d.startOptions.iceMode, IceMode::HostOnly);
        QCOMPARE(d.startOptions.autoCodecFallback, false);

        QCOMPARE(d.audioSourceMode, AudioSourceMode::DefaultMicrophone);
        QCOMPARE(d.includeMicrophone, true);
        QCOMPARE(d.microphoneDeviceId, std::string("mic-dev-1"));
        QCOMPARE(d.primaryAudioGain, 1.25f);
        QCOMPARE(d.microphoneAudioGain, 0.75f);
        QCOMPARE(d.audioLimiterEnabled, false);
        QCOMPARE(d.primaryMuted, true);
        QCOMPARE(d.microphoneMuted, true);
        QCOMPARE(d.audioBitrateKbps, 192);
        QCOMPARE(d.audioChannels, 6);
        QCOMPARE(d.pcmAudio, false);
        QCOMPARE(d.audioRed, false);
        QCOMPARE(d.sendPacingEnabled, true);
        QCOMPARE(d.sendPacingMaxQueueMs, 75);
        QCOMPARE(d.packedAlphaShoulderClamp, true);

        const auto minimal = decodeSenderCommand("{\"cmd\":\"start\"}");
        QVERIFY(minimal.has_value());
        QCOMPARE(minimal->start.cameraCaptureWidth, 0);
        QCOMPARE(minimal->start.cameraCaptureHeight, 0);
        QCOMPARE(minimal->start.cameraCaptureFps, 0);
    }

    void senderPreflightFollowsTheDerivedEncoderRoute()
    {
        // The UI-built base config leaves preferInProcessMf false; the app derives it later.
        // The preflight must judge the route the encoder will actually take.
        SenderStartConfig av1;
        av1.encoderConfig.codec = VideoCodec::AV1;
        QVERIFY(!senderStartRequiresFfmpeg(av1));

        SenderStartConfig hevc = av1;
        hevc.encoderConfig.codec = VideoCodec::H265;
        QVERIFY(!senderStartRequiresFfmpeg(hevc));

        SenderStartConfig h264 = av1;
        h264.encoderConfig.codec = VideoCodec::H264;
        QVERIFY(!senderStartRequiresFfmpeg(h264));

        // Alpha packing rides the normal primary encoder; it does not require FFmpeg.
        SenderStartConfig packed = h264;
        packed.encoderConfig.alphaPacking = AlphaPacking::SideBySideHorizontal;
        QVERIFY(!senderStartRequiresFfmpeg(packed));

        // The dual-track alpha workflow always needs the FFmpeg VP9 alpha encoder.
        SenderStartConfig alpha = h264;
        alpha.encoderConfig.enableAlpha = true;
        QVERIFY(senderStartRequiresFfmpeg(alpha));

        SenderStartConfig vp9 = av1;
        vp9.encoderConfig.codec = VideoCodec::VP9;
        QVERIFY(senderStartRequiresFfmpeg(vp9));

        // Explicit AMD takes the FFmpeg AMF child, so the preflight needs FFmpeg.
        SenderStartConfig amf = av1;
        amf.encoderConfig.explicitEncoderSelection = true;
        amf.encoderConfig.preferredHardware = HardwareEncoder::AMF;
        QVERIFY(senderStartRequiresFfmpeg(amf));

        SenderStartConfig qsvH264 = h264;
        qsvH264.encoderConfig.explicitEncoderSelection = true;
        qsvH264.encoderConfig.preferredHardware = HardwareEncoder::QuickSync;
        QVERIFY(senderStartRequiresFfmpeg(qsvH264));

        // Explicit NVENC for AV1/HEVC probes the native MFT first; the child is only a fallback.
        SenderStartConfig nvencAv1 = av1;
        nvencAv1.encoderConfig.explicitEncoderSelection = true;
        nvencAv1.encoderConfig.preferredHardware = HardwareEncoder::NVENC;
        QVERIFY(!senderStartRequiresFfmpeg(nvencAv1));

        SenderStartConfig forced = h264;
        forced.encoderConfig.forceFfmpegNvenc = true;
        QVERIFY(senderStartRequiresFfmpeg(forced));

        SenderStartConfig muxed = av1;
        muxed.startOptions.output.protocol = versus::output::Protocol::Srt;
        QVERIFY(senderStartRequiresFfmpeg(muxed));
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
            ev.stats.sourceHealth.mode = VideoSourceMode::Window;
            ev.stats.sourceHealth.windowMinimized = true;
            const auto d = decodeSenderEvent(encodeSenderEvent(ev));
            QVERIFY(d.has_value());
            QCOMPARE(d->kind, SenderEventKind::Stats);
            QVERIFY(qFuzzyCompare(d->stats.metrics.frameRate, 59.9));
            QVERIFY(qFuzzyCompare(d->stats.metrics.videoBitrateKbps, 9500.0));
            QCOMPARE(d->stats.sourceHealth.mode, VideoSourceMode::Window);
            QCOMPARE(d->stats.sourceHealth.windowMinimized, true);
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

#include <QtTest/QtTest>

#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>

#include "versus/receiver/worker_protocol.h"

using versus::receiver::WorkerCommand;
using versus::receiver::WorkerCommandKind;
using versus::receiver::WorkerEvent;
using versus::receiver::WorkerEventKind;
using versus::receiver::decodeWorkerCommand;
using versus::receiver::decodeWorkerEvent;
using versus::receiver::encodeWorkerCommand;
using versus::receiver::encodeWorkerEvent;

namespace {

QJsonObject commandObject(const WorkerCommand &command)
{
    const QByteArray bytes = QByteArray::fromStdString(encodeWorkerCommand(command));
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    if (document.isNull() || !document.isObject()) {
        return {};
    }
    return document.object();
}

}  // namespace

class TestWorkerProtocol : public QObject {
    Q_OBJECT

  private slots:
    void encodesStartCommand();
    void encodesStartCommandCarriesDisabledPasswordWssAndLogPath();
    void encodesStopCommand();
    void encodesAudioCommand();
    void encodesBufferCommand();

    void decodesStartCommand();
    void decodesStopCommand();

    void decodesStateEvent();
    void decodesStatsEvent();
    void refusesNegativeGeometryInStats();
    void decodesErrorEvent();

    void encodesStateEvent();
    void encodesStatsEvent();
    void encodesErrorEvent();

    void ignoresMalformedLines();
    void ignoresUnknownEventKinds();
    void invalidUtf8LabelIsReplacedNotThrown();
    void outOfRangeIntegersAreRefusedNotTruncated();
    void startWithoutStreamOrRoomIsRefused();
    void outOfRangeCommandsAndEventsAreRefused();
    void unpackControlsRoundTripWithDefaults();
    void unpackControlsAbsentKeepTodayBehavior();
    void unpackControlsOutOfRangeAreRefused();
    void setUnpackCommandRoundTripsAndRefusesOutOfRange();
    void startCarriesTheSenderPacksSbsDeclaration();
};

void TestWorkerProtocol::encodesStartCommand()
{
    WorkerCommand command;
    command.kind = WorkerCommandKind::Start;
    command.streamId = "abc123";
    command.room = "studio";
    command.password = "secret";
    command.salt = "vdo.ninja";
    command.senderName = "SpoutPut: Guest 1";

    const QByteArray bytes = QByteArray::fromStdString(encodeWorkerCommand(command));
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    QCOMPARE(error.error, QJsonParseError::NoError);
    QVERIFY(document.isObject());

    const QJsonObject object = document.object();
    QCOMPARE(object.value("cmd").toString(), QStringLiteral("start"));
    QCOMPARE(object.value("stream").toString(), QStringLiteral("abc123"));
    QCOMPARE(object.value("room").toString(), QStringLiteral("studio"));
    QCOMPARE(object.value("password").toString(), QStringLiteral("secret"));
    QCOMPARE(object.value("salt").toString(), QStringLiteral("vdo.ninja"));
    QCOMPARE(object.value("sender").toString(), QStringLiteral("SpoutPut: Guest 1"));
}

void TestWorkerProtocol::encodesStartCommandCarriesDisabledPasswordWssAndLogPath()
{
    // Three facts the worker cannot derive on its own: a link whose password is disabled must not
    // be salted, a loopback handshake host needs ws:// instead of wss://, and the card log file is
    // owned and rotated by the worker, so the parent has to tell it where that file is.
    WorkerCommand command;
    command.kind = WorkerCommandKind::Start;
    command.streamId = "abc123";
    command.passwordDisabled = true;
    command.wss = "ws://127.0.0.1:8443";
    command.logPath = "C:/logs/receiver/card-7-run.log";

    const QJsonObject object =
        QJsonDocument::fromJson(QByteArray::fromStdString(encodeWorkerCommand(command))).object();
    QCOMPARE(object.value("cmd").toString(), QStringLiteral("start"));
    QVERIFY2(object.value("password_disabled").toBool(), qPrintable(QString::fromUtf8(
                 QJsonDocument(object).toJson(QJsonDocument::Compact))));
    QCOMPARE(object.value("wss").toString(), QStringLiteral("ws://127.0.0.1:8443"));
    QCOMPARE(object.value("log_path").toString(), QStringLiteral("C:/logs/receiver/card-7-run.log"));

    const WorkerCommand decoded = *decodeWorkerCommand(QByteArray::fromStdString(
        encodeWorkerCommand(command)));
    QCOMPARE(decoded.kind, WorkerCommandKind::Start);
    QVERIFY(decoded.passwordDisabled);
    QCOMPARE(QString::fromStdString(decoded.wss), QStringLiteral("ws://127.0.0.1:8443"));
    QCOMPARE(QString::fromStdString(decoded.logPath),
             QStringLiteral("C:/logs/receiver/card-7-run.log"));
}

void TestWorkerProtocol::encodesStopCommand(){
    WorkerCommand command;
    command.kind = WorkerCommandKind::Stop;

    const QJsonObject object = commandObject(command);
    QCOMPARE(object.value("cmd").toString(), QStringLiteral("stop"));
    QVERIFY2(!object.contains(QStringLiteral("stream")),
             "a stop command must not carry a stream id");
}

void TestWorkerProtocol::encodesAudioCommand()
{
    WorkerCommand command;
    command.kind = WorkerCommandKind::SetAudio;
    command.audioDeviceId = "{0.0.0.00000000}.{device}";
    command.volume = 40;
    command.mute = true;

    const QJsonObject object = commandObject(command);
    QCOMPARE(object.value("cmd").toString(), QStringLiteral("set_audio"));
    QCOMPARE(object.value("device").toString(),
             QStringLiteral("{0.0.0.00000000}.{device}"));
    QCOMPARE(object.value("volume").toInt(), 40);
    QCOMPARE(object.value("mute").toBool(), true);
}

void TestWorkerProtocol::encodesBufferCommand()
{
    WorkerCommand command;
    command.kind = WorkerCommandKind::SetBuffer;
    command.bufferMs = 80;

    const QJsonObject object = commandObject(command);
    QCOMPARE(object.value("cmd").toString(), QStringLiteral("set_buffer"));
    QCOMPARE(object.value("ms").toInt(), 80);
}

void TestWorkerProtocol::decodesStartCommand()
{
    WorkerCommand command;
    command.kind = WorkerCommandKind::Start;
    command.streamId = "abc123";
    command.room = "studio";
    command.password = "secret";
    command.salt = "vdo.ninja";
    command.senderName = "SpoutPut: Guest 1";

    const std::optional<WorkerCommand> decoded =
        decodeWorkerCommand(encodeWorkerCommand(command));
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->kind, WorkerCommandKind::Start);
    QCOMPARE(QString::fromStdString(decoded->streamId), QStringLiteral("abc123"));
    QCOMPARE(QString::fromStdString(decoded->room), QStringLiteral("studio"));
    QCOMPARE(QString::fromStdString(decoded->password), QStringLiteral("secret"));
    QCOMPARE(QString::fromStdString(decoded->salt), QStringLiteral("vdo.ninja"));
    QCOMPARE(QString::fromStdString(decoded->senderName),
             QStringLiteral("SpoutPut: Guest 1"));
}

void TestWorkerProtocol::decodesStopCommand()
{
    WorkerCommand command;
    command.kind = WorkerCommandKind::Stop;

    const std::optional<WorkerCommand> decoded =
        decodeWorkerCommand(encodeWorkerCommand(command));
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->kind, WorkerCommandKind::Stop);
    QVERIFY(!decodeWorkerCommand("not json").has_value());
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"bogus"})").has_value());
}

void TestWorkerProtocol::decodesStateEvent()
{
    const std::optional<WorkerEvent> event =
        decodeWorkerEvent(R"({"event":"state","state":"live","detail":""})");
    QVERIFY(event.has_value());
    QCOMPARE(event->kind, WorkerEventKind::State);
    QCOMPARE(QString::fromStdString(event->state), QStringLiteral("live"));

    const std::optional<WorkerEvent> reconnecting =
        decodeWorkerEvent(R"({"event":"state","state":"reconnecting","detail":"attempt 1/15"})");
    QVERIFY(reconnecting.has_value());
    QCOMPARE(reconnecting->kind, WorkerEventKind::State);
    QCOMPARE(QString::fromStdString(reconnecting->state), QStringLiteral("reconnecting"));
    QCOMPARE(QString::fromStdString(reconnecting->detail), QStringLiteral("attempt 1/15"));
}

void TestWorkerProtocol::decodesStatsEvent()
{
    const std::optional<WorkerEvent> event = decodeWorkerEvent(
        R"({"event":"stats","fps":59.94,"bitrate_kbps":5800,"frames_decoded":1200,)"
        R"("frames_dropped":3,"audio_level_rms":0.125,"buffer_ms":80,)"
        R"("codec":"H.264","decoder_backend":"Media Foundation",)"
        R"("coded_width":1920,"coded_height":1088,"display_width":1920,"display_height":1080,)"
        R"("decode_ms":3.5,"av_offset_ms":-12.25,"rtt_ms":219,"viewer_reconnects":4})");
    QVERIFY(event.has_value());
    QCOMPARE(event->kind, WorkerEventKind::Stats);
    QVERIFY(qAbs(event->stats.fps - 59.94) < 0.001);
    QCOMPARE(event->stats.bitrateKbps, 5800);
    QCOMPARE(event->stats.framesDecoded, uint64_t{1200});
    QCOMPARE(event->stats.framesDropped, uint64_t{3});
    QVERIFY(qAbs(event->stats.audioLevelRms - 0.125) < 0.0001);
    QCOMPARE(event->stats.bufferMs, 80);
    QCOMPARE(QString::fromStdString(event->stats.codec), QStringLiteral("H.264"));
    QCOMPARE(QString::fromStdString(event->stats.decoderBackend),
             QStringLiteral("Media Foundation"));
    QCOMPARE(event->stats.codedWidth, 1920);
    QCOMPARE(event->stats.codedHeight, 1088);
    QCOMPARE(event->stats.displayWidth, 1920);
    QCOMPARE(event->stats.displayHeight, 1080);
    QVERIFY(event->stats.decodeMs.has_value());
    QVERIFY(qAbs(*event->stats.decodeMs - 3.5) < 0.0001);
    QVERIFY(event->stats.avOffsetMs.has_value());
    QVERIFY(qAbs(*event->stats.avOffsetMs - (-12.25)) < 0.0001);
    QVERIFY(event->stats.rttMs.has_value());
    QCOMPARE(*event->stats.rttMs, 219);
    QCOMPARE(event->stats.viewerReconnectAttempts, uint64_t{4});
}

void TestWorkerProtocol::refusesNegativeGeometryInStats()
{
    // A report that says -1 width is impossible; the supervisor must not publish it as a fact.
    QVERIFY(!decodeWorkerEvent(
                 R"({"event":"stats","fps":30,"bitrate_kbps":0,"frames_decoded":0,)"
                 R"("frames_dropped":0,"audio_level_rms":0,"buffer_ms":0,"coded_width":-1})")
                 .has_value());
    QVERIFY(!decodeWorkerEvent(
                 R"({"event":"stats","fps":30,"bitrate_kbps":0,"frames_decoded":0,)"
                 R"("frames_dropped":0,"audio_level_rms":0,"buffer_ms":0,"rtt_ms":-5})")
                 .has_value());
}

void TestWorkerProtocol::decodesErrorEvent()
{
    const std::optional<WorkerEvent> event =
        decodeWorkerEvent(R"({"event":"error","detail":"salt/password mismatch"})");
    QVERIFY(event.has_value());
    QCOMPARE(event->kind, WorkerEventKind::Error);
    QCOMPARE(QString::fromStdString(event->detail),
             QStringLiteral("salt/password mismatch"));
}

void TestWorkerProtocol::encodesStateEvent()
{
    WorkerEvent event;
    event.kind = WorkerEventKind::State;
    event.state = "live";
    event.detail = "decoder ready";

    const std::optional<WorkerEvent> decoded =
        decodeWorkerEvent(encodeWorkerEvent(event));
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->kind, WorkerEventKind::State);
    QCOMPARE(QString::fromStdString(decoded->state), QStringLiteral("live"));
    QCOMPARE(QString::fromStdString(decoded->detail), QStringLiteral("decoder ready"));
}

void TestWorkerProtocol::encodesStatsEvent()
{
    WorkerEvent event;
    event.kind = WorkerEventKind::Stats;
    event.stats.fps = 30.0;
    event.stats.bitrateKbps = 4200;
    event.stats.framesDecoded = 900;
    event.stats.framesDropped = 1;
    event.stats.audioLevelRms = 0.5;
    event.stats.bufferMs = 40;
    event.stats.decodeMs = 3.5;
    event.stats.avOffsetMs = -12.0;
    event.stats.rttMs = 219;
    event.stats.viewerReconnectAttempts = 2;

    const std::optional<WorkerEvent> decoded =
        decodeWorkerEvent(encodeWorkerEvent(event));
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->kind, WorkerEventKind::Stats);
    QVERIFY(qAbs(decoded->stats.fps - 30.0) < 0.001);
    QCOMPARE(decoded->stats.bitrateKbps, 4200);
    QCOMPARE(decoded->stats.framesDecoded, uint64_t{900});
    QCOMPARE(decoded->stats.framesDropped, uint64_t{1});
    QVERIFY(qAbs(decoded->stats.audioLevelRms - 0.5) < 0.0001);
    QCOMPARE(decoded->stats.bufferMs, 40);
    QVERIFY(decoded->stats.decodeMs.has_value());
    QVERIFY(qAbs(*decoded->stats.decodeMs - 3.5) < 0.0001);
    QVERIFY(decoded->stats.avOffsetMs.has_value());
    QVERIFY(qAbs(*decoded->stats.avOffsetMs - (-12.0)) < 0.0001);
    QVERIFY(decoded->stats.rttMs.has_value());
    QCOMPARE(*decoded->stats.rttMs, 219);
    QCOMPARE(decoded->stats.viewerReconnectAttempts, uint64_t{2});
}

void TestWorkerProtocol::encodesErrorEvent()
{
    WorkerEvent event;
    event.kind = WorkerEventKind::Error;
    event.detail = "first-frame timeout";

    const std::optional<WorkerEvent> decoded =
        decodeWorkerEvent(encodeWorkerEvent(event));
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->kind, WorkerEventKind::Error);
    QCOMPARE(QString::fromStdString(decoded->detail),
             QStringLiteral("first-frame timeout"));
}

void TestWorkerProtocol::ignoresMalformedLines(){
    QVERIFY(!decodeWorkerEvent("").has_value());
    QVERIFY(!decodeWorkerEvent("not json at all").has_value());
    QVERIFY(!decodeWorkerEvent("[]").has_value());
    QVERIFY(!decodeWorkerEvent("{}").has_value());
    QVERIFY(!decodeWorkerEvent(R"({"event":"state"})").has_value());
    QVERIFY(!decodeWorkerEvent(R"({"detail":"no event key"})").has_value());
}

void TestWorkerProtocol::ignoresUnknownEventKinds()
{
    QVERIFY(!decodeWorkerEvent(R"({"event":"bogus","state":"live"})").has_value());
}

namespace {

// Runs a call and reports whether it completed without throwing, so a throwing dump is a red assertion
// instead of a terminated test binary.
template <typename Fn>
bool noThrow(Fn &&fn)
{
    try {
        fn();
        return true;
    } catch (...) {
        return false;
    }
}

}  // namespace

void TestWorkerProtocol::invalidUtf8LabelIsReplacedNotThrown()
{
    // Review 01#6: a label comes straight from Windows ANSI argv, so it can hold bytes that are not
    // UTF-8. A strict dump throws inside the supervisor's startProcess; replacing the byte keeps the
    // label legible and the process alive.
    WorkerCommand command;
    command.kind = WorkerCommandKind::Start;
    command.streamId = "probe123";
    command.senderName = std::string("Guest \xFF\xFE 1");
    std::string line;
    QVERIFY2(noThrow([&]() { line = encodeWorkerCommand(command); }),
             "an invalid UTF-8 label must not throw");
    QVERIFY(!line.empty());

    const auto decoded = decodeWorkerCommand(line);
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->streamId, std::string("probe123"));
    QVERIFY2(decoded->senderName.find("Guest") != std::string::npos, decoded->senderName.c_str());
    QVERIFY2(decoded->senderName.find("\xEF\xBF\xBD") != std::string::npos,
             "the replacement character marks where the bad bytes were");
}

void TestWorkerProtocol::outOfRangeIntegersAreRefusedNotTruncated()
{
    // A 64-bit value that does not fit in int used to be truncated by get<int>(), so 2^32+1 read back as
    // 1 - a silent, plausible-looking buffer. It is a protocol violation now.
    QVERIFY2(!decodeWorkerCommand(R"({"cmd":"set_buffer","ms":4294967297})").has_value(),
             "a value that cannot fit in int must not be truncated into range");
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"set_audio","volume":-9223372036854775807})").has_value());
}

void TestWorkerProtocol::startWithoutStreamOrRoomIsRefused()
{
    QVERIFY2(!decodeWorkerCommand(R"({"cmd":"start"})").has_value(),
             "a start that names no stream cannot publish");
    QVERIFY2(!decodeWorkerCommand(R"({"cmd":"start","room":"studio"})").has_value(),
             "room-only start is out of scope for 0.3.0");
    QVERIFY(decodeWorkerCommand(R"({"cmd":"start","stream":"abc"})").has_value());
}

void TestWorkerProtocol::outOfRangeCommandsAndEventsAreRefused()
{
    // Commands outside their documented range, and events that report an impossible measurement or a
    // state the supervisor does not model, are refused rather than published as facts.
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"set_audio","volume":101})").has_value());
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"set_audio","volume":-1})").has_value());
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"set_buffer","ms":251})").has_value());
    QVERIFY(decodeWorkerCommand(R"({"cmd":"set_buffer","ms":250})").has_value());
    // Start carries the same buffer and must obey the same ceiling: the worker stores what Start
    // says and reports it back in stats, so accepting 251 would publish a buffer the decoder
    // never runs with.
    QVERIFY2(!decodeWorkerCommand(R"({"cmd":"start","stream":"abc","ms":251})").has_value(),
             "Start ms above 250 must be refused like set_buffer");
    QVERIFY(decodeWorkerCommand(R"({"cmd":"start","stream":"abc","ms":250})").has_value());
    QVERIFY(decodeWorkerCommand(R"({"cmd":"start","stream":"abc","ms":0})").has_value());

    QVERIFY(!decodeWorkerEvent(R"({"event":"state","state":"zombie"})").has_value());
    QVERIFY(decodeWorkerEvent(R"({"event":"state","state":"reconnecting"})").has_value());
    QVERIFY(decodeWorkerEvent(R"({"event":"state","state":"live"})").has_value());
    QVERIFY(!decodeWorkerEvent(R"({"event":"stats","fps":-1.0})").has_value());
    QVERIFY(!decodeWorkerEvent(R"({"event":"stats","bitrate_kbps":-5})").has_value());
    QVERIFY(!decodeWorkerEvent(R"({"event":"stats","bitrate_kbps":4294967296})").has_value());
    QVERIFY(!decodeWorkerEvent(R"({"event":"stats","buffer_ms":-1})").has_value());
    QVERIFY(!decodeWorkerEvent(R"({"event":"stats","buffer_ms":4294967296})").has_value());
    QVERIFY(decodeWorkerEvent(R"({"event":"stats","fps":30.0,"buffer_ms":60})").has_value());

    // The measured fields are optional: absent means "not measured", never an invented zero.
    const auto bare = decodeWorkerEvent(R"({"event":"stats"})");
    QVERIFY(bare.has_value());
    QVERIFY(!bare->stats.decodeMs.has_value());
    QVERIFY(!bare->stats.avOffsetMs.has_value());
    QCOMPARE(bare->stats.viewerReconnectAttempts, uint64_t{0});
    // Present values must be well formed: a negative decode time or non-numeric metric is a
    // protocol violation, while a measured zero and a negative A/V offset are real values.
    QVERIFY(!decodeWorkerEvent(R"({"event":"stats","decode_ms":-1.0})").has_value());
    QVERIFY(!decodeWorkerEvent(R"({"event":"stats","decode_ms":"3.5"})").has_value());
    QVERIFY(!decodeWorkerEvent(R"({"event":"stats","av_offset_ms":"-12.0"})").has_value());
    QVERIFY(!decodeWorkerEvent(R"({"event":"stats","viewer_reconnects":-1})").has_value());
    QVERIFY(!decodeWorkerEvent(R"({"event":"stats","viewer_reconnects":1.5})").has_value());
    const auto measured = decodeWorkerEvent(
        R"({"event":"stats","decode_ms":0.0,"av_offset_ms":-12.5,"viewer_reconnects":2})");
    QVERIFY(measured.has_value());
    QVERIFY(measured->stats.decodeMs.has_value());
    QCOMPARE(*measured->stats.decodeMs, 0.0);
    QVERIFY(measured->stats.avOffsetMs.has_value());
    QCOMPARE(*measured->stats.avOffsetMs, -12.5);
    QCOMPARE(measured->stats.viewerReconnectAttempts, uint64_t{2});
}

void TestWorkerProtocol::unpackControlsRoundTripWithDefaults()
{
    // Review 04#20: the four unpack controls were persisted in the UI and never sent. They now travel
    // on Start, and a command built without touching them carries the conforming packed-sbs-v1 values.
    WorkerCommand command;
    command.kind = WorkerCommandKind::Start;
    command.streamId = "probe123";
    QCOMPARE(command.splitFraction, 0.5);
    QCOMPARE(command.limitedRange, true);
    QCOMPARE(command.alphaGain, 1.0);
    QCOMPARE(command.alphaLift, 0.0);

    command.splitFraction = 0.548;
    command.limitedRange = false;
    command.alphaGain = 2.25;
    command.alphaLift = -0.4;
    const auto decoded = decodeWorkerCommand(encodeWorkerCommand(command));
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->splitFraction, 0.548);
    QCOMPARE(decoded->limitedRange, false);
    QCOMPARE(decoded->alphaGain, 2.25);
    QCOMPARE(decoded->alphaLift, -0.4);
}

void TestWorkerProtocol::unpackControlsAbsentKeepTodayBehavior()
{
    // A supervisor from before this field set sends no unpack keys at all. That must decode to exactly
    // what the worker used unconditionally until now, not to zeros.
    const auto decoded = decodeWorkerCommand(R"({"cmd":"start","stream":"probe123"})");
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->splitFraction, 0.5);
    QCOMPARE(decoded->limitedRange, true);
    QCOMPARE(decoded->alphaGain, 1.0);
    QCOMPARE(decoded->alphaLift, 0.0);

    // One field present, the rest absent: the absent ones keep their defaults.
    const auto partial = decodeWorkerCommand(
        R"({"cmd":"start","stream":"probe123","split":0.52,"gain":1.5})");
    QVERIFY(partial.has_value());
    QCOMPARE(partial->splitFraction, 0.52);
    QCOMPARE(partial->alphaGain, 1.5);
    QCOMPARE(partial->limitedRange, true);
    QCOMPARE(partial->alphaLift, 0.0);
}

void TestWorkerProtocol::unpackControlsOutOfRangeAreRefused()
{
    // The UI's own ranges are the contract (ReceiveSettings: split 0.40-0.60, gain 0-4, lift -1..1);
    // anything outside is a protocol violation, not a clamp.
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"start","stream":"s","split":0.2})").has_value());
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"start","stream":"s","split":1.4})").has_value());
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"start","stream":"s","gain":-0.5})").has_value());
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"start","stream":"s","gain":9.0})").has_value());
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"start","stream":"s","lift":-2.0})").has_value());
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"start","stream":"s","lift":3.0})").has_value());

    // The boundaries themselves are accepted.
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"start","stream":"s","split":0.05})").has_value());
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"start","stream":"s","split":0.95})").has_value());
    QVERIFY(decodeWorkerCommand(R"({"cmd":"start","stream":"s","split":0.40})").has_value());
    QVERIFY(decodeWorkerCommand(R"({"cmd":"start","stream":"s","split":0.60})").has_value());
    QVERIFY(decodeWorkerCommand(R"({"cmd":"start","stream":"s","gain":0.0})").has_value());
    QVERIFY(decodeWorkerCommand(R"({"cmd":"start","stream":"s","gain":4.0})").has_value());
    QVERIFY(decodeWorkerCommand(R"({"cmd":"start","stream":"s","lift":-1.0})").has_value());
    QVERIFY(decodeWorkerCommand(R"({"cmd":"start","stream":"s","lift":1.0})").has_value());
}

void TestWorkerProtocol::setUnpackCommandRoundTripsAndRefusesOutOfRange()
{
    WorkerCommand command;
    command.kind = WorkerCommandKind::SetUnpack;
    command.splitFraction = 0.55;
    command.limitedRange = false;
    command.alphaGain = 2.5;
    command.alphaLift = -0.25;

    const auto decoded = decodeWorkerCommand(encodeWorkerCommand(command));
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->kind, WorkerCommandKind::SetUnpack);
    QCOMPARE(decoded->splitFraction, 0.55);
    QCOMPARE(decoded->limitedRange, false);
    QCOMPARE(decoded->alphaGain, 2.5);
    QCOMPARE(decoded->alphaLift, -0.25);

    QVERIFY(!decodeWorkerCommand(R"({"cmd":"set_unpack","split":0.39})").has_value());
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"set_unpack","gain":4.5})").has_value());
    QVERIFY(!decodeWorkerCommand(R"({"cmd":"set_unpack","lift":1.5})").has_value());
}

void TestWorkerProtocol::startCarriesTheSenderPacksSbsDeclaration()
{
    // The card's explicit layout declaration for a publisher that packs SBS (2W x H) without the
    // packed-sbs-v1 announcement (the shipped 0.2.82). Start only: the layout is fixed for the
    // session. Absent decodes false, so a supervisor from before the field keeps today's opaque
    // behaviour and nothing is guessed from geometry.
    WorkerCommand command;
    command.kind = WorkerCommandKind::Start;
    command.streamId = "packed123";
    QVERIFY(!command.senderPacksSbs);
    QCOMPARE(commandObject(command).value(QStringLiteral("sender_packs_sbs")).toBool(), false);

    command.senderPacksSbs = true;
    const QJsonObject encoded = commandObject(command);
    QVERIFY2(encoded.value(QStringLiteral("sender_packs_sbs")).toBool(),
             qPrintable(QString::fromUtf8(QJsonDocument(encoded).toJson(QJsonDocument::Compact))));
    const auto decoded = decodeWorkerCommand(encodeWorkerCommand(command));
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->kind, WorkerCommandKind::Start);
    QVERIFY(decoded->senderPacksSbs);

    const auto absent = decodeWorkerCommand(R"({"cmd":"start","stream":"packed123"})");
    QVERIFY(absent.has_value());
    QVERIFY(!absent->senderPacksSbs);

    // An explicit false is the same as absent, and the live commands do not carry a Start-time
    // layout declaration.
    const auto explicitFalse =
        decodeWorkerCommand(R"({"cmd":"start","stream":"packed123","sender_packs_sbs":false})");
    QVERIFY(explicitFalse.has_value());
    QVERIFY(!explicitFalse->senderPacksSbs);
    WorkerCommand unpack;
    unpack.kind = WorkerCommandKind::SetUnpack;
    QVERIFY(!commandObject(unpack).contains(QStringLiteral("sender_packs_sbs")));
}

QTEST_GUILESS_MAIN(TestWorkerProtocol)
#include "test_worker_protocol.moc"

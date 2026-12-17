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
    void decodesErrorEvent();

    void encodesStateEvent();
    void encodesStatsEvent();
    void encodesErrorEvent();

    void ignoresMalformedLines();
    void ignoresUnknownEventKinds();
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
}

void TestWorkerProtocol::decodesStatsEvent()
{
    const std::optional<WorkerEvent> event = decodeWorkerEvent(
        R"({"event":"stats","fps":59.94,"bitrate_kbps":5800,"frames_decoded":1200,)"
        R"("frames_dropped":3,"audio_level_rms":0.125,"buffer_ms":80})");
    QVERIFY(event.has_value());
    QCOMPARE(event->kind, WorkerEventKind::Stats);
    QVERIFY(qAbs(event->stats.fps - 59.94) < 0.001);
    QCOMPARE(event->stats.bitrateKbps, 5800);
    QCOMPARE(event->stats.framesDecoded, uint64_t{1200});
    QCOMPARE(event->stats.framesDropped, uint64_t{3});
    QVERIFY(qAbs(event->stats.audioLevelRms - 0.125) < 0.0001);
    QCOMPARE(event->stats.bufferMs, 80);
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

QTEST_GUILESS_MAIN(TestWorkerProtocol)
#include "test_worker_protocol.moc"

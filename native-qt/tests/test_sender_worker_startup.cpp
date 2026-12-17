// Binary-driven sender worker tests: drive the real spout-put.exe --sender-worker against a real
// VersusApp and a real Spout capture source.
//
// The two behaviours here only exist in the real worker process:
//   1. the runtime-event callback must be installed before initialize/startCapture/goLive, so a
//      fatal startup reason reaches the supervisor instead of the generic "Failed to connect";
//   2. a fatal exit while stdin is still open must detach the reader without touching destroyed
//      stack state, and the process must exit instead of hanging or running static destructors
//      underneath the detached reader.
// A fake worker cannot prove either one; this test uses spout-put.exe itself and the existing
// spout_test_sender.exe fixture as the capture source.

#include <QtTest>

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QProcess>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>

#include "versus/sender/sender_worker.h"
#include "versus/sender/sender_worker_protocol.h"

using namespace versus::sender;
using namespace versus::app;
using namespace versus::video;
using namespace versus::webrtc;

namespace {

QString besideTestBinary(const QString &name)
{
    return QDir(QCoreApplication::applicationDirPath()).filePath(name);
}

// A real Spout sender fixture: the worker needs a capture source that actually starts so startup
// reaches goLive. The fixture is the same helper the Spout capture tests drive.
class SpoutSenderFixture {
  public:
    explicit SpoutSenderFixture(QString name)
        : name_(std::move(name))
    {
        process_.setProcessChannelMode(QProcess::SeparateChannels);
    }

    ~SpoutSenderFixture() { stop(); }

    bool start(QString *error)
    {
        const QString executable = besideTestBinary(QStringLiteral("spout_test_sender.exe"));
        if (!QFileInfo::exists(executable)) {
            *error = QStringLiteral("spout_test_sender.exe was not found beside the test binary: %1")
                         .arg(executable);
            return false;
        }
        process_.start(executable, {QStringLiteral("--name=") + name_});
        if (!process_.waitForStarted(10000)) {
            *error = QStringLiteral("spout_test_sender.exe did not start: %1").arg(process_.errorString());
            return false;
        }
        QElapsedTimer timer;
        timer.start();
        QByteArray output;
        while (timer.elapsed() < 10000) {
            QTest::qWait(25);
            output += process_.readAllStandardOutput();
            if (output.contains("SPOUT_TEST_SENDER_READY")) {
                return true;
            }
            if (process_.state() == QProcess::NotRunning) {
                break;
            }
        }
        output += process_.readAllStandardOutput();
        *error = QStringLiteral("spout_test_sender.exe did not report ready (state=%1 output=%2)")
                     .arg(static_cast<int>(process_.state()))
                     .arg(QString::fromUtf8(output));
        return false;
    }

    void stop()
    {
        if (process_.state() != QProcess::NotRunning) {
            process_.kill();
            process_.waitForFinished(5000);
        }
    }

  private:
    QString name_;
    QProcess process_;
};

// Local WHIP endpoint that answers every request with HTTP 404. The output session treats 404 as a
// permanent error, which makes the live worker hit the fatal external-output path without a
// network dependency.
class WhipRefusalServer {
  public:
    WhipRefusalServer()
    {
        QObject::connect(&server_, &QTcpServer::newConnection, &server_, [this] {
            while (QTcpSocket *socket = server_.nextPendingConnection()) {
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                    QByteArray request = socket->property("requestBuffer").toByteArray();
                    request += socket->readAll();
                    socket->setProperty("requestBuffer", request);
                    if (!request.contains("\r\n\r\n")) {
                        return;
                    }
                    ++requests_;
                    socket->write("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    socket->flush();
                    socket->disconnectFromHost();
                });
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
    }

    bool listen() { return server_.listen(QHostAddress::LocalHost, 0); }

    QString url() const
    {
        return QStringLiteral("http://127.0.0.1:%1/whip").arg(server_.serverPort());
    }

    int requests() const { return requests_; }

  private:
    QTcpServer server_;
    int requests_ = 0;
};

// Runs spout-put.exe --sender-worker and collects decoded protocol events. Stdin is deliberately
// left open for the lifetime of the worker, matching the supervisor's pipe.
class SenderWorkerProcess {
  public:
    ~SenderWorkerProcess() { stop(); }

    bool start(const QString &executable, const QStringList &arguments, QString *error)
    {
        if (!QFileInfo::exists(executable)) {
            *error = QStringLiteral("worker executable was not found: %1").arg(executable);
            return false;
        }
        process_.setProcessChannelMode(QProcess::SeparateChannels);
        process_.start(executable, arguments);
        if (!process_.waitForStarted(30000)) {
            *error = QStringLiteral("%1 %2 did not start: %3")
                         .arg(executable, arguments.join(QLatin1Char(' ')), process_.errorString());
            return false;
        }
        return true;
    }

    bool startRealWorker(QString *error)
    {
        return start(besideTestBinary(QStringLiteral("spout-put.exe")),
                     {QStringLiteral("--sender-worker")}, error);
    }

    bool startSelfHarness(const QString &atexitMarker, QString *error)
    {
        // The harness creates its own QCoreApplication so this test can also register an atexit
        // marker; the real worker entry point now provides the application object itself.
        return start(QCoreApplication::applicationFilePath(),
                     {QStringLiteral("--sender-worker-harness"),
                      QStringLiteral("--atexit-marker=") + atexitMarker},
                     error);
    }

    void writeStart(const SenderStartConfig &config)
    {
        SenderCommand command;
        command.kind = SenderCommandKind::Start;
        command.start = config;
        const QByteArray line = QByteArray::fromStdString(encodeSenderCommand(command)) + '\n';
        process_.write(line);
        process_.waitForBytesWritten(5000);
    }

    void appendNewOutput()
    {
        stdoutBuffer_ += process_.readAllStandardOutput();
        stderrText_ += QString::fromUtf8(process_.readAllStandardError());
        while (true) {
            const int newline = stdoutBuffer_.indexOf('\n');
            if (newline < 0) {
                break;
            }
            QByteArray line = stdoutBuffer_.left(newline);
            stdoutBuffer_.remove(0, newline + 1);
            if (line.endsWith('\r')) {
                line.chop(1);
            }
            if (line.trimmed().isEmpty()) {
                continue;
            }
            rawLines_ += QString::fromUtf8(line);
            QJsonParseError parseError{};
            const QJsonDocument document = QJsonDocument::fromJson(line, &parseError);
            if (parseError.error == QJsonParseError::NoError && document.isObject()) {
                events_ += document.object();
            }
        }
    }

    bool waitForEvent(const std::function<bool(const QList<QJsonObject> &)> &predicate,
                      int timeoutMs)
    {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            QTest::qWait(25);
            appendNewOutput();
            if (predicate(events_)) {
                return true;
            }
            if (process_.state() == QProcess::NotRunning) {
                appendNewOutput();
                return predicate(events_);
            }
        }
        appendNewOutput();
        return predicate(events_);
    }

    bool finish(int timeoutMs)
    {
        const bool finished = process_.waitForFinished(timeoutMs);
        appendNewOutput();
        return finished;
    }

    bool stdinOpen() const { return process_.isOpen(); }
    QProcess::ExitStatus exitStatus() const { return process_.exitStatus(); }
    int exitCode() const { return process_.exitCode(); }
    QProcess::ProcessState state() const { return process_.state(); }

    const QList<QJsonObject> &events() const { return events_; }

    QString diagnostics() const
    {
        QStringList events;
        for (const QJsonObject &event : events_) {
            events += QString::fromUtf8(QJsonDocument(event).toJson(QJsonDocument::Compact));
        }
        return QStringLiteral("events=%1\nstdout=%2\nstderr=%3")
            .arg(events.join(QLatin1Char('\n')), rawLines_.join(QLatin1Char('\n')), stderrText_);
    }

    void stop()
    {
        if (process_.state() != QProcess::NotRunning) {
            process_.kill();
            process_.waitForFinished(5000);
        }
    }

  private:
    QProcess process_;
    QByteArray stdoutBuffer_;
    QStringList rawLines_;
    QList<QJsonObject> events_;
    QString stderrText_;
};

bool hasState(const QList<QJsonObject> &events, const QString &state)
{
    for (const QJsonObject &event : events) {
        if (event.value(QStringLiteral("event")).toString() == QStringLiteral("state") &&
            event.value(QStringLiteral("state")).toString() == state) {
            return true;
        }
    }
    return false;
}

int stateIndex(const QList<QJsonObject> &events, const QString &state)
{
    for (int i = 0; i < events.size(); ++i) {
        const QJsonObject &event = events.at(i);
        if (event.value(QStringLiteral("event")).toString() == QStringLiteral("state") &&
            event.value(QStringLiteral("state")).toString() == state) {
            return i;
        }
    }
    return -1;
}

QString stateDetail(const QList<QJsonObject> &events, const QString &state)
{
    for (int i = events.size() - 1; i >= 0; --i) {
        const QJsonObject &event = events.at(i);
        if (event.value(QStringLiteral("event")).toString() == QStringLiteral("state") &&
            event.value(QStringLiteral("state")).toString() == state) {
            return event.value(QStringLiteral("detail")).toString();
        }
    }
    return {};
}

SenderStartConfig workerConfig(const QString &directory, const QString &spoutName,
                               const QString &outputUrl)
{
    SenderStartConfig config;
    config.slot = 0;
    config.logPath = QDir(directory).filePath(QStringLiteral("sender-0.log")).toStdString();
    config.videoSourceMode = VideoSourceMode::Spout;
    config.selectedSourceId = spoutName.toStdString();

    EncoderConfig &encoder = config.encoderConfig;
    encoder.codec = VideoCodec::H264;
    encoder.width = 1280;
    encoder.height = 720;
    encoder.frameRate = 30;
    encoder.bitrate = 4000;
    encoder.minBitrate = 2000;
    encoder.maxBitrate = 4000;
    encoder.gopSize = 30;
    encoder.bFrames = 0;
    encoder.lowLatency = true;

    config.startOptions.output.protocol = versus::output::Protocol::Whip;
    config.startOptions.output.url = outputUrl.toStdString();
    config.startOptions.iceMode = IceMode::HostOnly;

    // No audio source and no RED; external WHIP outputs refuse RED, and audio is not under test.
    config.audioSourceMode = AudioSourceMode::None;
    config.includeMicrophone = false;
    config.audioRed = false;
    config.audioChannels = 2;
    config.audioBitrateKbps = 128;
    return config;
}

}  // namespace

class TestSenderWorkerStartup : public QObject {
    Q_OBJECT

  private slots:
    void actionableStartupFailureIsReportedInsteadOfGenericConnectFailure()
    {
        QString error;
        const QString spoutName =
            QStringLiteral("SenderWorkerStartup-%1").arg(QCoreApplication::applicationPid());
        SpoutSenderFixture sender(spoutName);
        QVERIFY2(sender.start(&error), qPrintable(error));

        QTemporaryDir dir;
        QVERIFY2(dir.isValid(), qPrintable(dir.errorString()));

        SenderWorkerProcess worker;
        QVERIFY2(worker.startRealWorker(&error), qPrintable(error));
        // Keep stdin open, as the supervisor does. goLive refuses this external output before any
        // network attempt and reports the real reason through the runtime-event callback.
        worker.writeStart(workerConfig(dir.path(), spoutName,
                                       QStringLiteral("not-a-url")));

        const bool failed = worker.waitForEvent(
            [](const QList<QJsonObject> &events) {
                return hasState(events, QStringLiteral("failed"));
            },
            20000);
        QVERIFY2(failed, qPrintable(worker.diagnostics()));
        QVERIFY2(worker.finish(10000), qPrintable(worker.diagnostics()));
        QCOMPARE(worker.exitStatus(), QProcess::NormalExit);
        QCOMPARE(worker.exitCode(), 0);

        const QString expected = QStringLiteral("Enter a complete output URL without a fragment.");
        QCOMPARE(stateDetail(worker.events(), QStringLiteral("failed")), expected);
        QVERIFY2(!hasState(worker.events(), QStringLiteral("live")),
                 qPrintable(worker.diagnostics()));

        int runtimeIndex = -1;
        for (int i = 0; i < worker.events().size(); ++i) {
            const QJsonObject &event = worker.events().at(i);
            if (event.value(QStringLiteral("event")).toString() ==
                QStringLiteral("runtime_event")) {
                runtimeIndex = i;
                QCOMPARE(event.value(QStringLiteral("fatal")).toBool(), true);
                QCOMPARE(event.value(QStringLiteral("message")).toString(), expected);
                break;
            }
        }
        QVERIFY2(runtimeIndex >= 0, qPrintable(worker.diagnostics()));
        QVERIFY2(runtimeIndex < stateIndex(worker.events(), QStringLiteral("failed")),
                 qPrintable(worker.diagnostics()));
    }

    void realWorkerSurfacesWhipRefusalFailure()
    {
        QString error;
        WhipRefusalServer server;
        QVERIFY2(server.listen(), "the local WHIP refusal server did not listen");
        const QString spoutName =
            QStringLiteral("SenderWorkerWhipReal-%1").arg(QCoreApplication::applicationPid());
        SpoutSenderFixture sender(spoutName);
        QVERIFY2(sender.start(&error), qPrintable(error));
        QTemporaryDir dir;
        QVERIFY2(dir.isValid(), qPrintable(dir.errorString()));

        SenderWorkerProcess worker;
        QVERIFY2(worker.startRealWorker(&error), qPrintable(error));
        worker.writeStart(workerConfig(dir.path(), spoutName, server.url()));

        // The real worker must have a Qt application object for the WHIP output's
        // QNetworkAccessManager; otherwise the request never leaves and this failure never arrives.
        const bool failed = worker.waitForEvent(
            [](const QList<QJsonObject> &events) {
                return hasState(events, QStringLiteral("failed"));
            },
            20000);
        QVERIFY2(failed,
                 qPrintable(QStringLiteral("serverRequests=%1\n%2")
                                .arg(server.requests())
                                .arg(worker.diagnostics())));
        QVERIFY2(worker.finish(10000), qPrintable(worker.diagnostics()));
        QCOMPARE(worker.exitStatus(), QProcess::NormalExit);
        QCOMPARE(worker.exitCode(), 0);
        QVERIFY2(server.requests() > 0, qPrintable(worker.diagnostics()));
        QVERIFY2(stateDetail(worker.events(), QStringLiteral("failed"))
                     .contains(QStringLiteral("WHIP endpoint was not found")),
                 qPrintable(worker.diagnostics()));
    }

    void fatalExitWithIdleStdinDetachesReaderAndExitsCleanly()
    {
        QString error;
        WhipRefusalServer server;
        QVERIFY2(server.listen(), "the local WHIP refusal server did not listen");

        const QString spoutName =
            QStringLiteral("SenderWorkerTeardown-%1").arg(QCoreApplication::applicationPid());
        SpoutSenderFixture sender(spoutName);
        QVERIFY2(sender.start(&error), qPrintable(error));

        QTemporaryDir dir;
        QVERIFY2(dir.isValid(), qPrintable(dir.errorString()));

        const QString atexitMarker = dir.filePath(QStringLiteral("atexit-ran.marker"));
        SenderWorkerProcess worker;
        QVERIFY2(worker.startSelfHarness(atexitMarker, &error), qPrintable(error));
        worker.writeStart(workerConfig(dir.path(), spoutName, server.url()));

        const bool live = worker.waitForEvent(
            [](const QList<QJsonObject> &events) {
                return hasState(events, QStringLiteral("live"));
            },
            20000);
        QVERIFY2(live, qPrintable(worker.diagnostics()));
        QVERIFY2(worker.stdinOpen(),
                 "stdin closed before the fatal exit; this test must keep it idle and open");

        const bool failed = worker.waitForEvent(
            [](const QList<QJsonObject> &events) {
                return hasState(events, QStringLiteral("failed"));
            },
            20000);
        QVERIFY2(failed,
                 qPrintable(QStringLiteral("serverRequests=%1\n%2")
                                .arg(server.requests())
                                .arg(worker.diagnostics())));
        // The detached reader is still blocked on stdin. The worker must exit on its own anyway,
        // and exiting through _Exit(0) must not run static destructors underneath that reader.
        QVERIFY2(worker.finish(10000), qPrintable(worker.diagnostics()));
        QCOMPARE(worker.exitStatus(), QProcess::NormalExit);
        QCOMPARE(worker.exitCode(), 0);
        // The harness registers the marker through atexit. The detached reader is still blocked in
        // std::getline, so the worker must leave through _Exit(0) and never run atexit/static
        // destructors underneath it.
        QVERIFY2(!QFileInfo::exists(atexitMarker),
                 "the fatal exit ran atexit/static destructors while the stdin reader was detached");

        const QString detail = stateDetail(worker.events(), QStringLiteral("failed"));
        QVERIFY2(detail.contains(QStringLiteral("WHIP endpoint was not found")),
                 qPrintable(worker.diagnostics()));
        QVERIFY2(detail != QStringLiteral("Stream ended unexpectedly"),
                 qPrintable(worker.diagnostics()));
    }
};

#include "test_sender_worker_startup.moc"

namespace {
std::string g_atexitMarker;

void writeAtexitMarker()
{
    if (g_atexitMarker.empty()) {
        return;
    }
    if (std::FILE *file = std::fopen(g_atexitMarker.c_str(), "wb")) {
        std::fputs("atexit\n", file);
        std::fclose(file);
    }
}
}  // namespace

int main(int argc, char **argv)
{
    bool harness = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--sender-worker-harness") {
            harness = true;
        } else if (arg.rfind("--atexit-marker=", 0) == 0) {
            g_atexitMarker = arg.substr(std::string("--atexit-marker=").size());
        }
    }
    if (harness) {
        if (!g_atexitMarker.empty()) {
            std::atexit(writeAtexitMarker);
        }
        QCoreApplication app(argc, argv);
        return versus::sender::runSenderWorker(argc, argv);
    }
    QApplication app(argc, argv);
    TestSenderWorkerStartup test;
    return QTest::qExec(&test, argc, argv);
}

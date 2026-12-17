// Binary-driven tests for the headless receive CLI (plan Task 12a).
//
// These run the real spout-put.exe with real argument vectors: the flags exist to be typed by an
// operator, and the only honest check is what the process does with them - its exit code and what it
// prints to stderr. A unit test over a parser that main() might not call would prove less.
//
// Task 12a parses and validates only: --receive must exit 0 without creating a window, and no
// argument set may leave a process behind. The supervisor start is the next slice and is not asserted
// here, deliberately.

#include <QtTest/QtTest>

#include <QCryptographicHash>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDir>
#include <QHostAddress>
#include <QElapsedTimer>
#include <QProcess>
#include <QRegularExpression>
#include <QTcpServer>
#include <QTcpSocket>
#include <QStandardPaths>
#include <QStringList>

#include <cstdint>
#include <mutex>
#include <vector>

#include "versus/receiver/reader_gate.h"
#include "versus/receiver/stop_sequence.h"

namespace {

// A link the app accepts as a VDO.Ninja link. It names a stream nobody publishes, so the worker
// starts, reports itself up and then waits: the headless test drives the stop, not the stream.
// Loopback ws URL that nothing listens on: the worker's signalling refusal is immediate, so these
// cases never wait on a network that may or may not be reachable from a test machine.
constexpr char kProbeLink[] = "https://vdo.ninja/?view=probe123&wss=ws://127.0.0.1:9";

QByteArray requestHeader(const QByteArray &request, const QByteArray &name)
{
    for (const QByteArray &rawLine : request.split('\n')) {
        const QByteArray line = rawLine.trimmed();
        const int colon = line.indexOf(':');
        if (colon <= 0) {
            continue;
        }
        if (line.left(colon).trimmed().compare(name, Qt::CaseInsensitive) == 0) {
            return line.mid(colon + 1).trimmed();
        }
    }
    return {};
}

// A loopback signalling endpoint that answers the WebSocket upgrade and then holds the connection
// open, the way a real vdo.ninja server waits for a publisher. A refused loopback port makes the
// worker fail within a few hundred milliseconds, which triggers the headless exit(4) path while a
// test is still driving the local control HTTP server.
class HoldingSignalingServer {
public:
    HoldingSignalingServer()
    {
        QObject::connect(&server_, &QTcpServer::newConnection, &server_, [this]() {
            while (QTcpSocket *socket = server_.nextPendingConnection()) {
                pending_.insert(socket, Pending{});
                QObject::connect(socket, &QTcpSocket::readyRead, socket,
                                 [this, socket]() { onReadyRead(socket); });
                QObject::connect(socket, &QTcpSocket::disconnected, socket,
                                 [this, socket]() {
                                     pending_.remove(socket);
                                     socket->deleteLater();
                                 });
            }
        });
        server_.listen(QHostAddress::LocalHost, 0);
    }

    ~HoldingSignalingServer()
    {
        for (QTcpSocket *socket : pending_.keys()) {
            QObject::disconnect(socket, nullptr, nullptr, nullptr);
            socket->abort();
        }
    }

    bool isListening() const { return server_.isListening(); }
    quint16 port() const { return server_.serverPort(); }

private:
    struct Pending {
        QByteArray buffer;
        bool upgraded = false;
    };

    void onReadyRead(QTcpSocket *socket)
    {
        auto it = pending_.find(socket);
        if (it == pending_.end()) {
            return;
        }
        Pending &state = *it;
        state.buffer += socket->readAll();
        if (state.upgraded) {
            state.buffer.clear();
            return;
        }
        const int headerEnd = state.buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0) {
            return;
        }
        const QByteArray key =
            requestHeader(state.buffer.left(headerEnd), QByteArrayLiteral("Sec-WebSocket-Key"));
        if (key.isEmpty()) {
            socket->abort();
            return;
        }
        const QByteArray accept = QCryptographicHash::hash(
            key + QByteArrayLiteral("258EAFA5-E914-47DA-95CA-C5AB0DC85B11"),
            QCryptographicHash::Sha1).toBase64();
        socket->write("HTTP/1.1 101 Switching Protocols\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: " + accept + "\r\n\r\n");
        state.buffer.clear();
        state.upgraded = true;
    }

    QTcpServer server_;
    QHash<QTcpSocket *, Pending> pending_;
};

struct RunResult {
    int exitCode = -1;
    QString standardOutput;
    QString standardError;
    bool started = false;
};

QString executablePath()
{
    // The test binary lives beside the app: <build>/bin/test_receive_cli.exe and spout-put.exe.
    const QString beside = QCoreApplication::applicationDirPath() + QStringLiteral("/spout-put.exe");
    if (QFileInfo::exists(beside)) {
        return beside;
    }
    return QStandardPaths::findExecutable(QStringLiteral("spout-put"));
}

RunResult run(const QStringList &arguments, int timeoutMs = 30000, int stopAfterMs = -1)
{
    RunResult result;
    const QString executable = executablePath();
    if (executable.isEmpty()) {
        return result;
    }
    QProcess process;
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(executable, arguments);
    if (!process.waitForStarted(timeoutMs)) {
        return result;
    }
    result.started = true;
    if (stopAfterMs >= 0) {
        // --receive runs until told to stop, so an argument-acceptance case has to stop it. The pipe
        // stays open after the write: this app treats stdin EOF as "the command seam is gone", not as
        // a stop, so closing it here would lose the command and the case would hang to the timeout.
        QTest::qWait(stopAfterMs);
        process.write("stop\n");
        process.waitForBytesWritten(5000);
    }
    if (!process.waitForFinished(timeoutMs)) {
        process.kill();
        process.waitForFinished(5000);
        result.exitCode = -2;
        return result;
    }
    result.exitCode = process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -3;
    result.standardOutput = QString::fromUtf8(process.readAllStandardOutput());
    result.standardError = QString::fromUtf8(process.readAllStandardError());
    return result;
}

}  // namespace

class TestReceiveCli : public QObject {
    Q_OBJECT

  private slots:
    void initTestCase();
    void receiveWithoutALinkIsRejected();
    void headlessStartAndStopAreClean();
    void fullReceiveArgumentSetIsAccepted();
    void bufferWithinRangeIsAccepted();
    void bufferAboveRangeIsRejectedByName();
    void nonNumericBufferIsRejected();
    void emptyLabelIsRejected();
    void emptySpoutNameIsRejected();
    void overlongSpoutNameIsRejected();
    void emptyAudioDeviceIsRejected();
    void workerStdoutCarriesProtocolJsonOnly();
    void workerStartWithAnEmptyStreamIsIgnoredAsUnparsable();
    void workerStartWithoutALogPathIsNamed();
    void headlessNeverLogsTheRawLink();
    void secondReceiveFlagIsRefusedByName();
    void roomOnlyLinkIsRefusedWithANamedError();
    void headlessLocalControlDiagnosticsConform();
    void workerSurvivesARefusedSignalingServer();
    void supervisorRestartNeverReportsTheFailFastCode();
    void receiveFlagsAcceptBothForms();
    void readerGateRefusesCommandsOnceTheApplicationIsGone();
    void stopOrderKeepsTheSpoutSenderOpenForTheClearFrame();
    void pumpTickTakesOneLockedSnapshotPerTick();
    void duplicateStartIsRefusedByNameAndKeepsTheCardLog();
};

void TestReceiveCli::initTestCase()
{
    QVERIFY2(!executablePath().isEmpty(),
             "spout-put.exe was not found beside the test binary, so nothing here can be proven");
}

void TestReceiveCli::receiveWithoutALinkIsRejected()
{
    // --receive takes the link as its value. A bare flag names no stream, and guessing one would start
    // a receiver for something nobody asked for.
    const RunResult bare = run({QStringLiteral("--receive")});
    QVERIFY(bare.started);
    QCOMPARE(bare.exitCode, 2);
    QVERIFY2(bare.standardError.contains(QStringLiteral("requires a VDO.Ninja link")),
             qPrintable(bare.standardError));

    // A link that is not a VDO.Ninja link is refused by name, before any process is started.
    const RunResult wrongHost =
        run({QStringLiteral("--receive"), QStringLiteral("https://example.com/?view=abc")});
    QVERIFY(wrongHost.started);
    QCOMPARE(wrongHost.exitCode, 2);
    QVERIFY2(wrongHost.standardError.contains(QStringLiteral("is not a VDO.Ninja link")),
             qPrintable(wrongHost.standardError));
}

void TestReceiveCli::headlessStartAndStopAreClean()
{
    // The real thing: the app starts the supervisor and a worker with no window, reports state
    // transitions on stdout, and stops when the command seam says so.
    const QString executable = executablePath();
    QVERIFY(!executable.isEmpty());

    HoldingSignalingServer signaling;
    QVERIFY2(signaling.isListening(), "could not bind a loopback signalling server");
    const QString link = QStringLiteral("https://vdo.ninja/?view=probe123&wss=ws://127.0.0.1:%1")
                             .arg(signaling.port());

    QProcess process;
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(executable, {QStringLiteral("--receive"), link,
                               QStringLiteral("--receive-label=Headless probe"),
                               QStringLiteral("--receive-buffer-ms=60")});
    QVERIFY(process.waitForStarted(30000));
    // Read until the line under test arrives, not until the first byte does: the app logs the crash
    // reporter's directory before it starts a card, so one readyRead hands back that line and the start
    // line is still in the pipe. Bounded, so a silent run still fails on the assertion below.
    QString earlyOut;
    QString earlyErr;
    QElapsedTimer readWindow;
    readWindow.start();
    while (readWindow.elapsed() < 30000) {
        process.waitForReadyRead(200);
        earlyOut += QString::fromUtf8(process.readAllStandardOutput());
        earlyErr += QString::fromUtf8(process.readAllStandardError());
        if (earlyOut.contains(QStringLiteral("receive: state=starting")) ||
            earlyErr.contains(QStringLiteral("headless start")) ||
            process.state() == QProcess::NotRunning) {
            break;
        }
    }

    // Starting, with the detail naming what is launching - not a fabricated live.
    QVERIFY2(earlyOut.contains(QStringLiteral("receive: state=starting")) ||
                 earlyErr.contains(QStringLiteral("headless start")),
             qPrintable(earlyOut + earlyErr));
    QVERIFY2(!earlyOut.contains(QStringLiteral("state=live")),
             "no stream is published here, so a live state would be fabricated");

    process.write("stop\n");
    process.waitForBytesWritten(5000);
    QVERIFY2(process.waitForFinished(30000), "the headless process did not stop on the command seam");
    const QString restOut = QString::fromUtf8(process.readAllStandardOutput());
    const QString restErr = QString::fromUtf8(process.readAllStandardError());
    QCOMPARE(process.exitCode(), 0);

    const QString allOut = earlyOut + restOut;
    const QString allErr = earlyErr + restErr;
    QVERIFY2(allOut.contains(QStringLiteral("receive: state=stopped")), qPrintable(allOut));
    QVERIFY2(allErr.contains(QStringLiteral("headless start")), qPrintable(allErr));
    // No window was built: a MainWindow would name itself in the log and would also need a desktop.
    QVERIFY2(!allErr.contains(QStringLiteral("MainWindow")), qPrintable(allErr));
    QVERIFY2(!allOut.contains(QStringLiteral("MainWindow")), qPrintable(allOut));
}

void TestReceiveCli::fullReceiveArgumentSetIsAccepted()
{
    const RunResult result = run({QStringLiteral("--receive"), QString::fromLatin1(kProbeLink),
                                  QStringLiteral("--receive-label=Studio A"),
                                  QStringLiteral("--receive-spout-name=SpoutPut: studio-a"),
                                  QStringLiteral("--receive-audio-device={0.0.0.00000000}.{device}"),
                                  QStringLiteral("--receive-buffer-ms=120")},
                                 30000, 1500);
    QVERIFY(result.started);
    // The real worker is started now, so teardown can still be in flight; acceptance is the subject.
    QVERIFY2(result.exitCode >= 0 && result.exitCode != 2, qPrintable(result.standardError));
    QVERIFY2(result.standardError.contains(QStringLiteral("Studio A")),
             qPrintable(result.standardError));
    QVERIFY2(result.standardError.contains(QStringLiteral("SpoutPut: studio-a")),
             qPrintable(result.standardError));
    QVERIFY2(result.standardError.contains(QStringLiteral("120 ms")),
             qPrintable(result.standardError));
}

void TestReceiveCli::bufferWithinRangeIsAccepted()
{
    // Both ends of the range are legal: 0 means "publish as soon as possible", 250 is the ceiling the
    // settings store and the worker both clamp to.
    for (const auto &value : {QStringLiteral("0"), QStringLiteral("250")}) {
        // A headless run has to be stopped; both range ends are accepted and stop cleanly.
        const RunResult result = run({QStringLiteral("--receive"), QString::fromLatin1(kProbeLink),
                                      QStringLiteral("--receive-buffer-ms=") + value},
                                     30000, 1200);
        QVERIFY2(result.started, qPrintable(value));
        // Accepted, not rejected; real-worker teardown is not what this slot asserts.
        QVERIFY2(result.exitCode >= 0 && result.exitCode != 2, qPrintable(result.standardError));
    }
}

void TestReceiveCli::bufferAboveRangeIsRejectedByName()
{
    const RunResult result = run({QStringLiteral("--receive"), QString::fromLatin1(kProbeLink),
                                  QStringLiteral("--receive-buffer-ms=251")});
    QVERIFY(result.started);
    QCOMPARE(result.exitCode, 2);
    QVERIFY2(result.standardError.contains(QStringLiteral("251")),
             qPrintable(result.standardError));
    QVERIFY2(result.standardError.contains(QStringLiteral("0 to 250")),
             qPrintable(result.standardError));
}

void TestReceiveCli::nonNumericBufferIsRejected()
{
    for (const auto &value : {QStringLiteral("abc"), QStringLiteral("-5"), QStringLiteral("12.5"),
                              QStringLiteral("")}) {
        const RunResult result =
            run({QStringLiteral("--receive"), QString::fromLatin1(kProbeLink),
                     QStringLiteral("--receive-buffer-ms=") + value});
        QVERIFY2(result.started, qPrintable(value));
        QCOMPARE(result.exitCode, 2);
        QVERIFY2(result.standardError.contains(QStringLiteral("--receive-buffer-ms")),
                 qPrintable(result.standardError));
    }
}

void TestReceiveCli::emptyLabelIsRejected()
{
    const RunResult result = run({QStringLiteral("--receive"), QString::fromLatin1(kProbeLink), QStringLiteral("--receive-label=")});
    QVERIFY(result.started);
    QCOMPARE(result.exitCode, 2);
    QVERIFY2(result.standardError.contains(QStringLiteral("--receive-label")),
             qPrintable(result.standardError));
}

void TestReceiveCli::emptySpoutNameIsRejected()
{
    const RunResult result =
        run({QStringLiteral("--receive"), QString::fromLatin1(kProbeLink), QStringLiteral("--receive-spout-name=")});
    QVERIFY(result.started);
    QCOMPARE(result.exitCode, 2);
    QVERIFY2(result.standardError.contains(QStringLiteral("--receive-spout-name")),
             qPrintable(result.standardError));
}

void TestReceiveCli::overlongSpoutNameIsRejected()
{
    // SpoutDX copies the name into a fixed buffer; past 255 the SDK truncates rather than refuses, so
    // two senders could silently collide on the truncated prefix.
    const QString longName = QStringLiteral("SpoutPut: ") + QString(300, QLatin1Char('x'));
    const RunResult result = run({QStringLiteral("--receive"), QString::fromLatin1(kProbeLink),
             QStringLiteral("--receive-spout-name=") + longName});
    QVERIFY(result.started);
    QCOMPARE(result.exitCode, 2);
    QVERIFY2(result.standardError.contains(QStringLiteral("1 to 255")),
             qPrintable(result.standardError));
}

void TestReceiveCli::emptyAudioDeviceIsRejected()
{
    const RunResult result =
        run({QStringLiteral("--receive"), QString::fromLatin1(kProbeLink), QStringLiteral("--receive-audio-device=")});
    QVERIFY(result.started);
    QCOMPARE(result.exitCode, 2);
    QVERIFY2(result.standardError.contains(QStringLiteral("--receive-audio-device")),
             qPrintable(result.standardError));
}

namespace {

QString workerExecutablePath()
{
    return QDir(QCoreApplication::applicationDirPath())
        .filePath(QStringLiteral("spout-put-receiver.exe"));
}

// One Start carrying every field the protocol defines, pointed at a loopback port nothing listens on so
// the signalling refusal is immediate and named.
QByteArray workerStartCommand(const QString &logPath,
                              const QString &streamId = QStringLiteral("probe123"))
{
    QJsonObject command;
    command["cmd"] = "start";
    command["stream"] = streamId;
    command["room"] = "probe-room";
    command["password"] = "probe-password";
    command["password_disabled"] = false;
    command["salt"] = "vdo.ninja";
    command["sender"] = "SpoutPut: probe";
    command["wss"] = "ws://127.0.0.1:9";
    command["log_path"] = logPath;
    return QJsonDocument(command).toJson(QJsonDocument::Compact);
}

}  // namespace

void TestReceiveCli::headlessNeverLogsTheRawLink()
{
    // Review 04#4: the headless start line and the invalid-link refusal both reach the parent log and
    // the console, so a password in the link must already be masked when it gets there.
    const QByteArray secret = "hunter2";
    const QString link = QStringLiteral("https://vdo.ninja/?view=probe123&password=%1&salt=pepper")
                             .arg(QString::fromLatin1(secret));

    // Invalid link: the refusal names the link, so it must be the redacted one.
    const RunResult refused = run({QStringLiteral("--receive"),
                                   QStringLiteral("https://example.com/?view=x&password=hunter2")});
    QVERIFY(refused.started);
    QCOMPARE(refused.exitCode, 2);
    QVERIFY2(!refused.standardError.contains(QString::fromLatin1(secret)),
             qPrintable(refused.standardError));
    QVERIFY2(refused.standardError.contains(QStringLiteral("password=***")),
             qPrintable(refused.standardError));

    // Accepted link: the start line is logged too. Stop immediately - this slot is about what the line
    // says, and a worker that is left to dial on a refused loopback port crashes and restarts, which
    // would make the read timing-dependent.
    const RunResult started = run({QStringLiteral("--receive"), link}, 30000, 0);
    QVERIFY(started.started);
    QVERIFY2(!started.standardError.contains(QString::fromLatin1(secret)),
             qPrintable(started.standardError));
    QVERIFY2(!started.standardError.contains(QStringLiteral("pepper")),
             qPrintable(started.standardError));
    QVERIFY2(started.standardError.contains(QStringLiteral("headless start")),
             qPrintable(started.standardError));
}
namespace {

// One HTTP/1.1 request over a plain socket: the app binds loopback only, and the test does not need a
// client library for a single GET.
QByteArray httpGet(quint16 port, const QString &path, const QByteArray &token, int timeoutMs = 8000)
{
    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, port);
    if (!socket.waitForConnected(timeoutMs)) {
        return {};
    }
    QByteArray request = QByteArray("GET ") + path.toUtf8() + " HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "X-Spout-Put-Token: " + token + "\r\n"
        "\r\n";
    socket.write(request);
    socket.waitForBytesWritten(timeoutMs);
    QByteArray response;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        socket.waitForReadyRead(200);
        response += socket.readAll();
        if (response.contains("\r\n\r\n")) {
            // Content-Length is always present for the JSON routes.
            const int headerEnd = response.indexOf("\r\n\r\n") + 4;
            const QRegularExpression lengthRe("Content-Length: (\\d+)");
            const auto match = lengthRe.match(QString::fromLatin1(response.left(headerEnd)));
            if (match.hasMatch() && response.size() - headerEnd >= match.captured(1).toInt()) {
                break;
            }
        }
    }
    return response;
}

QJsonObject bodyOf(const QByteArray &response)
{
    const int headerEnd = response.indexOf("\r\n\r\n");
    if (headerEnd < 0) {
        return {};
    }
    return QJsonDocument::fromJson(response.mid(headerEnd + 4)).object();
}

int statusOf(const QByteArray &response)
{
    const QList<QByteArray> parts = response.left(16).split(' ');
    return parts.size() >= 2 ? parts.at(1).toInt() : -1;
}

}  // namespace

void TestReceiveCli::headlessLocalControlDiagnosticsConform()
{
    // Review 04#10: the headless route used the control schema, had no hardware block, no log path and
    // no redacted link. This drives the real process and its real HTTP server.
    const QString executable = executablePath();
    QVERIFY2(!executable.isEmpty(), "spout-put.exe not found");
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString discoveryPath = dir.filePath(QStringLiteral("control.json"));
    HoldingSignalingServer signaling;
    QVERIFY2(signaling.isListening(), "could not bind a loopback signalling server");
    const QString link = QStringLiteral("https://vdo.ninja/?view=probe123&wss=ws://127.0.0.1:%1")
                             .arg(signaling.port());

    QProcess process;
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(executable, {QStringLiteral("--receive"),
                               link,
                               QStringLiteral("--local-control"),
                               QStringLiteral("--local-control-port=0"),
                               QStringLiteral("--local-control-token=probe-token"),
                               QStringLiteral("--local-control-discovery=") + discoveryPath});
    QVERIFY(process.waitForStarted(30000));

    // Wait for the discovery file: it names the OS-assigned port.
    QJsonObject discovery;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 20000) {
        QFile file(discoveryPath);
        if (file.exists() && file.open(QIODevice::ReadOnly)) {
            discovery = QJsonDocument::fromJson(file.readAll()).object();
            if (discovery.contains("port")) {
                break;
            }
        }
        QTest::qWait(100);
    }
    QVERIFY2(discovery.contains("port"), "the headless run never wrote a discovery file");
    const quint16 port = static_cast<quint16>(discovery.value("port").toInt());
    QVERIFY(port != 0);

    const QByteArray response = httpGet(port, QStringLiteral("/diagnostics"), "probe-token");
    QCOMPARE(statusOf(response), 200);
    const QJsonObject document = bodyOf(response);
    QCOMPARE(document.value("schema").toString(), QString("spout-put-diagnostics-v1"));
    QVERIFY2(document.contains("hardware"), "the headless document must carry the hardware block");
    const QJsonObject hardware = document.value("hardware").toObject();
    QVERIFY(hardware.contains("gpu"));
    QVERIFY(hardware.contains("os"));
    QVERIFY(hardware.contains("mf_decoders"));
    QVERIFY(hardware.contains("ffmpeg"));
    const QJsonArray receive = document.value("receive").toArray();
    QCOMPARE(receive.size(), 1);
    const QJsonObject card = receive.at(0).toObject();
    QCOMPARE(card.value("redacted_url").toString(), link);
    QVERIFY2(!card.value("log_path").toString().isEmpty(),
             "headless diagnostics must emit the supervisor's non-empty worker log_path");
    QVERIFY(card.contains("congestion"));
    QCOMPARE(card.value("congestion").toObject().value("level").toString().isEmpty(), false);

    // stop semantics: the command goes through the same requestStop the stdin seam uses, and the
    // process leaves with the code a clean stop produces.
    QByteArray stopRequest = QByteArray("POST /commands HTTP/1.1\r\n"
                                        "Host: 127.0.0.1\r\n"
                                        "X-Spout-Put-Token: probe-token\r\n"
                                        "Content-Type: application/json\r\n");
    const QByteArray stopBody = "{\"command\":\"receive_stop\"}";
    stopRequest += "Content-Length: " + QByteArray::number(stopBody.size()) + "\r\n\r\n" + stopBody;
    {
        QTcpSocket socket;
        socket.connectToHost(QHostAddress::LocalHost, port);
        QVERIFY(socket.waitForConnected(8000));
        socket.write(stopRequest);
        socket.waitForBytesWritten(5000);
        socket.waitForReadyRead(5000);
        const QByteArray stopResponse = socket.readAll();
        QCOMPARE(statusOf(stopResponse), 200);
    }
    QVERIFY2(process.waitForFinished(20000), "the headless run did not stop on receive_stop");
    QCOMPARE(process.exitCode(), 0);
}
void TestReceiveCli::workerSurvivesARefusedSignalingServer()
{
    // t139 observed the worker exiting with 0xC0000409 (-1073740791) when a loopback wss was refused.
    // Three fresh processes, each driven to the refusal and stopped: none may end with the fail-fast
    // code, and each must name its failure.
    const QString worker = workerExecutablePath();
    QVERIFY2(QFileInfo::exists(worker), qPrintable(worker));
    for (int attempt = 0; attempt < 3; ++attempt) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QProcess process;
        process.setProcessChannelMode(QProcess::SeparateChannels);
        process.start(worker, {});
        QVERIFY(process.waitForStarted(30000));
        process.write(workerStartCommand(dir.filePath(QStringLiteral("card-0.log"))) + "\n");
        process.waitForBytesWritten(5000);
        // The refusal is immediate on a closed loopback port; give the worker room to report it.
        QTest::qWait(1200);
        process.write("{\"cmd\":\"stop\"}\n");
        process.waitForBytesWritten(5000);
        QVERIFY2(process.waitForFinished(20000), "the worker did not stop");
        const QString stdoutText = QString::fromUtf8(process.readAllStandardOutput());
        QVERIFY2(!stdoutText.contains(QStringLiteral("1073740791")), qPrintable(stdoutText));
        QCOMPARE(process.exitCode(), 0);
        QVERIFY2(stdoutText.contains(QStringLiteral("\"state\":\"failed\"")), qPrintable(stdoutText));
        QVERIFY2(stdoutText.contains(QStringLiteral("signalling server could not be reached")),
                 qPrintable(stdoutText));
    }
}

void TestReceiveCli::supervisorRestartNeverReportsTheFailFastCode()
{
    // Through the supervisor, where the crash was seen: the card must reach Failed with the worker's
    // own detail and the app must exit 4, never a crash-restart loop.
    const QString executable = executablePath();
    QVERIFY(!executable.isEmpty());
    QProcess process;
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(executable, {QStringLiteral("--receive"),
                               QStringLiteral("https://vdo.ninja/?view=probe123&wss=ws://127.0.0.1:9")});
    QVERIFY(process.waitForStarted(30000));
    QString output;
    QString errorOutput;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 30000) {
        // stderr is drained on every pass, not at the end: the app's worker-exit and failure lines go
        // there, and a full pipe would block the very process this slot is waiting to see leave.
        output += QString::fromUtf8(process.readAllStandardOutput());
        errorOutput += QString::fromUtf8(process.readAllStandardError());
        if (output.contains(QStringLiteral("state=failed"))) {
            break;
        }
        QTest::qWait(100);
    }
    QVERIFY2(output.contains(QStringLiteral("state=failed")), qPrintable(output));
    QVERIFY2(!output.contains(QStringLiteral("1073740791")),
             "the worker must not exit with the fail-fast code on a refused server");
    QVERIFY2(!output.contains(QStringLiteral("restarting")),
             qPrintable(output));
    // The Failed state is reported before the process leaves; if it lingers, a stop request settles it.
    // waitForFinished() answers false both for "timed out" and for "already finished", so the timeout
    // only means anything while the process is still running - reading it as "still here" made this
    // slot fail intermittently on a process that had already exited.
    if (process.state() == QProcess::Running && !process.waitForFinished(15000)) {
        process.write("stop\n");
        process.waitForBytesWritten(2000);
        QVERIFY2(process.waitForFinished(15000), "the headless run did not settle even after stop");
    }
    errorOutput += QString::fromUtf8(process.readAllStandardError());
    QVERIFY2(errorOutput.contains(QStringLiteral("headless run finished with exit code 4")),
             qPrintable(errorOutput));
    QVERIFY2(process.exitCode() != -1073740791, "the app exited with the worker fail-fast code");
    QCOMPARE(process.exitCode(), 4);
}
void TestReceiveCli::workerStdoutCarriesProtocolJsonOnly()
{
    // Review 03#4: the worker must never log to stdout, because the supervisor parses every line as an
    // event. Everything that logs goes to the card file, and the file proves it went somewhere.
    const QString worker = workerExecutablePath();
    QVERIFY2(QFileInfo::exists(worker), qPrintable(worker));
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString logPath = dir.filePath(QStringLiteral("card-0.log"));

    QProcess process;
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(worker, {});
    QVERIFY(process.waitForStarted(30000));
    process.write(workerStartCommand(logPath) + "\n");
    process.waitForBytesWritten(5000);
    QTest::qWait(1200);
    process.write("{\"cmd\":\"stop\"}\n");
    process.waitForBytesWritten(5000);
    QVERIFY2(process.waitForFinished(30000), "the worker did not stop");

    const QString stdoutText = QString::fromUtf8(process.readAllStandardOutput());
    QVERIFY(!stdoutText.isEmpty());
    int events = 0;
    for (const QString &line : stdoutText.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        QJsonParseError parseError{};
        const QJsonDocument document = QJsonDocument::fromJson(line.toUtf8(), &parseError);
        QVERIFY2(parseError.error == QJsonParseError::NoError,
                 qPrintable(QStringLiteral("non-JSON line on stdout: %1").arg(line)));
        QVERIFY2(document.isObject(), qPrintable(line));
        QVERIFY2(document.object().contains(QStringLiteral("event")), qPrintable(line));
        ++events;
    }
    QVERIFY2(events >= 2, "expected at least starting and stopped");
    // The card file is where the logging went instead.
    QVERIFY2(QFileInfo::exists(logPath), qPrintable(logPath));
}

void TestReceiveCli::workerStartWithAnEmptyStreamIsIgnoredAsUnparsable()
{
    const QString worker = workerExecutablePath();
    QVERIFY2(QFileInfo::exists(worker), qPrintable(worker));
    QTemporaryDir dir;
    const QString logPath = dir.filePath(QStringLiteral("card-0.log"));

    QProcess process;
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(worker, {});
    QVERIFY(process.waitForStarted(30000));
    process.write(workerStartCommand(logPath, QString()) + "\n");
    process.waitForBytesWritten(5000);
    // A Start without a stream id is refused at protocol validation; the worker ignores it on
    // stderr and never enters live, then exits cleanly on stop.
    QTest::qWait(600);
    process.write("{\"cmd\":\"stop\"}\n");
    process.waitForBytesWritten(5000);
    QVERIFY(process.waitForFinished(15000));
    const QString stdoutText = QString::fromUtf8(process.readAllStandardOutput());
    const QString stderrText = QString::fromUtf8(process.readAllStandardError());
    QVERIFY2(!stdoutText.contains(QStringLiteral("\"state\":\"live\"")), qPrintable(stdoutText));
    QVERIFY2(stderrText.contains(QStringLiteral("ignoring an unparsable command line")),
             qPrintable(stderrText));
}

void TestReceiveCli::workerStartWithoutALogPathIsNamed()
{
    const QString worker = workerExecutablePath();
    QVERIFY2(QFileInfo::exists(worker), qPrintable(worker));
    QProcess process;
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(worker, {});
    QVERIFY(process.waitForStarted(30000));
    // No log_path: the worker refuses, because its log has nowhere to go and stdout is not an option.
    process.write("{\"cmd\":\"start\",\"stream\":\"probe123\"}\n");
    process.waitForBytesWritten(5000);
    QTest::qWait(600);
    process.write("{\"cmd\":\"stop\"}\n");
    process.waitForBytesWritten(5000);
    QVERIFY(process.waitForFinished(15000));
    const QString stdoutText = QString::fromUtf8(process.readAllStandardOutput());
    QVERIFY2(stdoutText.contains(QStringLiteral("\"state\":\"failed\"")), qPrintable(stdoutText));
    QVERIFY2(stdoutText.contains(QStringLiteral("card log path")), qPrintable(stdoutText));
}
void TestReceiveCli::secondReceiveFlagIsRefusedByName()
{
    // Review 04#18: a second --receive silently overwrote the first, so a command line that asked for
    // two streams got one and no warning. Headless mode runs one card; the refusal has to say so.
    const RunResult twice = run({QStringLiteral("--receive"),
                                 QStringLiteral("https://vdo.ninja/?view=first"),
                                 QStringLiteral("--receive"),
                                 QStringLiteral("https://vdo.ninja/?view=second")});
    QVERIFY(twice.started);
    QCOMPARE(twice.exitCode, 2);
    QVERIFY2(twice.standardError.contains(QStringLiteral("one card per process")),
             qPrintable(twice.standardError));
    QVERIFY2(twice.standardError.contains(QStringLiteral("second --receive is not supported")),
             qPrintable(twice.standardError));

    // A single flag still works, and the refusal does not swallow the first link.
    const RunResult once = run({QStringLiteral("--receive"),
                                QStringLiteral("https://vdo.ninja/?view=first")}, 30000, 0);
    QVERIFY(once.started);
    QVERIFY2(once.exitCode != 2, qPrintable(once.standardError));
}

void TestReceiveCli::roomOnlyLinkIsRefusedWithANamedError()
{
    // Room-only links without a view= stream id are out of scope for 0.3.0 and refused at the CLI
    // with exit code 2 rather than launching a worker that cannot play them.
    const RunResult room = run({QStringLiteral("--receive"),
                                QStringLiteral("https://vdo.ninja/?room=Studio%20A")});
    QVERIFY(room.started);
    QCOMPARE(room.exitCode, 2);
    QVERIFY2(room.standardError.contains(QStringLiteral(
                 "has no view= stream id (room-only links are not supported in 0.3.0)")),
             qPrintable(room.standardError));
}

void TestReceiveCli::receiveFlagsAcceptBothForms()
{
    // Review 04#11: the docs show `--receive-label "Studio A"` but every case here used the
    // `--flag=value` form, so the space form the docs document was never proven. It is now.
    const RunResult spaced =
        run({QStringLiteral("--receive"), QString::fromLatin1(kProbeLink),
             QStringLiteral("--receive-label"), QStringLiteral("Studio Space"),
             QStringLiteral("--receive-spout-name"), QStringLiteral("SpoutPut: space-form"),
             QStringLiteral("--receive-audio-device"), QStringLiteral("{0.0.0.00000000}.{space}"),
             QStringLiteral("--receive-buffer-ms"), QStringLiteral("120")},
            30000, 1500);
    QVERIFY(spaced.started);
    QVERIFY2(spaced.exitCode >= 0 && spaced.exitCode != 2, qPrintable(spaced.standardError));
    QVERIFY2(spaced.standardError.contains(QStringLiteral("Studio Space")),
             qPrintable(spaced.standardError));
    QVERIFY2(spaced.standardError.contains(QStringLiteral("SpoutPut: space-form")),
             qPrintable(spaced.standardError));
    QVERIFY2(spaced.standardError.contains(QStringLiteral("{0.0.0.00000000}.{space}")),
             qPrintable(spaced.standardError));
    QVERIFY2(spaced.standardError.contains(QStringLiteral("120 ms")),
             qPrintable(spaced.standardError));

    // The form is accepted; a missing or malformed value is still refused by name. Each case exits 2
    // during parsing, before any worker exists, so this loop costs no process lifetime.
    struct MissingValueCase {
        QStringList arguments;
        QString named;
    };
    const QList<MissingValueCase> refused{
        {{QStringLiteral("--receive-label"), QStringLiteral("--receive-buffer-ms=120")},
         QStringLiteral("--receive-label")},
        {{QStringLiteral("--receive-spout-name")}, QStringLiteral("--receive-spout-name")},
        {{QStringLiteral("--receive-audio-device")}, QStringLiteral("--receive-audio-device")},
        {{QStringLiteral("--receive-buffer-ms"), QStringLiteral("abc")},
         QStringLiteral("--receive-buffer-ms")},
        {{QStringLiteral("--receive-buffer-ms")}, QStringLiteral("--receive-buffer-ms")},
    };
    for (const auto &entry : refused) {
        QStringList arguments{QStringLiteral("--receive"), QString::fromLatin1(kProbeLink)};
        arguments += entry.arguments;
        const RunResult result = run(arguments);
        QVERIFY2(result.started, qPrintable(entry.named));
        QCOMPARE(result.exitCode, 2);
        QVERIFY2(result.standardError.contains(entry.named),
                 qPrintable(entry.named + QStringLiteral(": ") + result.standardError));
    }
}

void TestReceiveCli::readerGateRefusesCommandsOnceTheApplicationIsGone()
{
    // Review 04#5: the headless reader thread is detached during teardown, so the gate must be
    // closable. After detach() a command is a no-op instead of a post into a destroyed
    // QCoreApplication - that no-op is the whole invariant.
    versus::receiver::ReaderGate gate;
    QCoreApplication *application = QCoreApplication::instance();
    QVERIFY2(application != nullptr, "the test harness has no QCoreApplication to attach");
    gate.attach(application);

    int delivered = 0;
    QVERIFY(gate.deliver([&delivered, application](QCoreApplication *target) {
        QCOMPARE(target, application);
        ++delivered;
    }));
    QCOMPARE(delivered, 1);

    gate.detach();
    const bool deliveredAfterDetach =
        gate.deliver([&delivered](QCoreApplication *) { ++delivered; });
    QVERIFY2(!deliveredAfterDetach,
             "a closed gate must refuse the command, not post it to a destroyed application");
    QCOMPARE(delivered, 1);
}

namespace {

// Records the four steps the worker main's stop order makes, and whether the Spout sender was still
// open when the worker's stop - which publishes the clear frame - ran.
struct RecordingWorkerProcess {
    std::vector<std::string> calls;
    bool videoPathOpen = true;
    bool senderOpen = true;
    bool clearPublishedWhileSenderOpen = false;

    void stopPump() { calls.push_back("stop-pump"); }
    void stopWorker()
    {
        // ReceiverWorker::stop(): sink_->clear() publishes the clear frame, then the sender closes.
        calls.push_back("clear-frame");
        clearPublishedWhileSenderOpen = senderOpen;
        senderOpen = false;
    }
    void closeVideoPath()
    {
        calls.push_back("close-video");
        QVERIFY(videoPathOpen);
        videoPathOpen = false;
    }
    void closeAudioPath() { calls.push_back("close-audio"); }
};

}  // namespace

void TestReceiveCli::stopOrderKeepsTheSpoutSenderOpenForTheClearFrame()
{
    // Review 03#2: the worker main closed the Spout sender before stop() could publish the ~1 s clear
    // frame, so Streamlabs kept the last avatar. receiver_main.cpp cannot be unit tested, so the order
    // lives in stop_sequence.h and this stub records it. The clear publish inside stop() is the real
    // ReceiverWorker::stop() contract, proven by ReceiverWorkerIntegrationTest's clearedLast slots.
    RecordingWorkerProcess worker;
    versus::receiver::stopWorkerProcess(worker);
    QVERIFY2(worker.clearPublishedWhileSenderOpen,
             "the clear frame must be published while the Spout sender is still open");
    std::string joined;
    for (const auto &call : worker.calls) {
        joined += (joined.empty() ? "" : ",") + call;
    }
    QCOMPARE(QString::fromStdString(joined),
             QStringLiteral("stop-pump,clear-frame,close-video,close-audio"));
    QVERIFY(!worker.videoPathOpen);
}

namespace {

// A spy mutex: pumpTick() is told to take it, and the fake worker below records whether every
// accessor ran while it was held.
struct SpyMutex {
    bool locked = false;
    int locks = 0;
    void lock()
    {
        locked = true;
        ++locks;
    }
    void unlock() { locked = false; }
};

struct SnapshotWorker {
    SpyMutex *mutex = nullptr;
    bool accessorsSawTheLock = true;
    std::int64_t lastPumpNowMs = -1;
    std::string name = "live";
    std::string detail = "first frame";

    struct Stats {
        int fps = 30;
    } statsValue;

    void checkLock()
    {
        if (mutex != nullptr && !mutex->locked) {
            accessorsSawTheLock = false;
        }
    }
    // pump() reports whether another frame is waiting: receiver_main.cpp drains extra ticks while
    // this is true, so the stub returns the contract's bool rather than void.
    bool publishResult = true;
    bool pump(std::int64_t nowMs)
    {
        checkLock();
        lastPumpNowMs = nowMs;
        return publishResult;
    }
    std::string stateName()
    {
        checkLock();
        return name;
    }
    std::string stateDetail()
    {
        checkLock();
        return detail;
    }
    Stats stats()
    {
        checkLock();
        return statsValue;
    }
};

}  // namespace

void TestReceiveCli::pumpTickTakesOneLockedSnapshotPerTick()
{
    // Review 03#12: the pump decided the announcement and the stats gate from copies read at
    // different times. One tick is now one snapshot, taken under the lock the command loop uses, and
    // the announcement plus the gate both come from it.
    SpyMutex mutex;
    SnapshotWorker worker;
    worker.mutex = &mutex;
    std::string lastAnnounced = "starting";

    const auto first = versus::receiver::pumpTick(worker, mutex, 1234, lastAnnounced);
    QVERIFY2(worker.accessorsSawTheLock, "every snapshot read must happen under the caller's lock");
    QCOMPARE(mutex.locks, 1);
    QCOMPARE(worker.lastPumpNowMs, std::int64_t(1234));
    QVERIFY2(first.published, "pump()'s bool must reach the tick, or the extra-frame drain never runs");
    QCOMPARE(QString::fromStdString(first.name), QStringLiteral("live"));
    QCOMPARE(QString::fromStdString(first.detail), QStringLiteral("first frame"));
    QCOMPARE(first.stats.fps, 30);
    QCOMPARE(QString::fromStdString(first.announce), QStringLiteral("live"));
    QVERIFY(first.statsWorthReporting);
    QCOMPARE(QString::fromStdString(lastAnnounced), QStringLiteral("live"));

    // A repeated state is not announced again, and the same snapshot still gates the stats.
    const auto second = versus::receiver::pumpTick(worker, mutex, 1235, lastAnnounced);
    QVERIFY(second.announce.empty());
    QVERIFY(second.statsWorthReporting);

    // Failed: announced once, and the stats gate says the stream is over.
    worker.name = "failed";
    worker.detail = "signalling server could not be reached";
    const auto failed = versus::receiver::pumpTick(worker, mutex, 1236, lastAnnounced);
    QCOMPARE(QString::fromStdString(failed.announce), QStringLiteral("failed"));
    QCOMPARE(QString::fromStdString(failed.detail),
             QStringLiteral("signalling server could not be reached"));
    QVERIFY(!failed.statsWorthReporting);

    // "stopped" is the stop path's word, never the pump's.
    worker.name = "stopped";
    worker.publishResult = false;
    const auto stopped = versus::receiver::pumpTick(worker, mutex, 1237, lastAnnounced);
    QVERIFY2(!stopped.published, "a false pump() result must stop the extra-frame drain");
    QVERIFY(stopped.announce.empty());
    QVERIFY(!stopped.statsWorthReporting);
    QCOMPARE(QString::fromStdString(lastAnnounced), QStringLiteral("failed"));
}

void TestReceiveCli::duplicateStartIsRefusedByNameAndKeepsTheCardLog()
{
    // Review 01#7: a second Start used to swap the default logger under the live pump (the shared
    // rotating worker-startup.log) and re-enter worker.start() on a running session. Both halves are
    // observed here: the refusal is named, and the card log of the live instance never moves.
    const QString worker = workerExecutablePath();
    QVERIFY2(QFileInfo::exists(worker), qPrintable(worker));
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString firstLog = dir.filePath(QStringLiteral("card-0.log"));
    const QString secondLog = dir.filePath(QStringLiteral("card-1.log"));

    QProcess process;
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(worker, {});
    QVERIFY(process.waitForStarted(30000));
    process.write(workerStartCommand(firstLog) + "\n");
    process.waitForBytesWritten(5000);
    QTest::qWait(1200);

    process.write(workerStartCommand(secondLog, QStringLiteral("other456")) + "\n");
    process.waitForBytesWritten(5000);
    QTest::qWait(800);

    process.write("{\"cmd\":\"stop\"}\n");
    process.waitForBytesWritten(5000);
    QVERIFY2(process.waitForFinished(20000), "the worker did not stop");
    const QString stdoutText = QString::fromUtf8(process.readAllStandardOutput());

    QVERIFY2(stdoutText.contains(QStringLiteral("\"state\":\"failed\"")), qPrintable(stdoutText));
    QVERIFY2(stdoutText.contains(QStringLiteral("already received a Start")), qPrintable(stdoutText));
    // The duplicate was refused before installLogger(), so the live instance still logs to its own
    // card file and the second path was never opened.
    QVERIFY2(QFileInfo::exists(firstLog), qPrintable(firstLog));
    QVERIFY2(!QFileInfo::exists(secondLog), qPrintable(secondLog));
    // And no shared startup log appeared beside the binary: the pre-Start logger is sink-less.
    const QString sharedStartupLog =
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("worker-startup.log"));
    QVERIFY2(!QFileInfo::exists(sharedStartupLog),
             "the startup logger must not write a shared rotating file");
}

QTEST_GUILESS_MAIN(TestReceiveCli)
#include "test_receive_cli.moc"

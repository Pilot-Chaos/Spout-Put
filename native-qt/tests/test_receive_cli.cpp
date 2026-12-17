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

#include <QProcess>
#include <QStandardPaths>
#include <QStringList>

namespace {

// A link the app accepts as a VDO.Ninja link. It names a stream nobody publishes, so the worker
// starts, reports itself up and then waits: the headless test drives the stop, not the stream.
constexpr char kProbeLink[] = "https://vdo.ninja/?view=probe123";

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
    void stdinCloseDoesNotStopTheReceiver();
    void fullReceiveArgumentSetIsAccepted();
    void bufferWithinRangeIsAccepted();
    void bufferAboveRangeIsRejectedByName();
    void nonNumericBufferIsRejected();
    void emptyLabelIsRejected();
    void emptySpoutNameIsRejected();
    void overlongSpoutNameIsRejected();
    void emptyAudioDeviceIsRejected();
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

    QProcess process;
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(executable, {QStringLiteral("--receive"), QString::fromLatin1(kProbeLink),
                               QStringLiteral("--receive-label=Headless probe"),
                               QStringLiteral("--receive-buffer-ms=60")});
    QVERIFY(process.waitForStarted(30000));
    QVERIFY(process.waitForReadyRead(30000) || process.waitForFinished(30000));
    const QString earlyOut = QString::fromUtf8(process.readAllStandardOutput());
    const QString earlyErr = QString::fromUtf8(process.readAllStandardError());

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

void TestReceiveCli::stdinCloseDoesNotStopTheReceiver()
{
    // A headless receiver started by a service has no stdin at all. Exiting on the first EOF would make
    // it useless in exactly the mode it exists for, so EOF must be a no-op.
    const QString executable = executablePath();
    QVERIFY(!executable.isEmpty());

    QProcess process;
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(executable, {QStringLiteral("--receive"), QString::fromLatin1(kProbeLink)});
    QVERIFY(process.waitForStarted(30000));
    process.closeWriteChannel();
    QTest::qWait(3000);
    const bool stillRunning = process.state() == QProcess::Running;
    QVERIFY2(stillRunning, "closing stdin must not stop a headless receiver");
    if (stillRunning) {
        process.kill();
        process.waitForFinished(10000);
    }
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
    QCOMPARE(result.exitCode, 0);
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
        QCOMPARE(result.exitCode, 0);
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

QTEST_GUILESS_MAIN(TestReceiveCli)
#include "test_receive_cli.moc"

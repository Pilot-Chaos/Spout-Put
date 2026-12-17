#include <QtTest/QtTest>

#include <QElapsedTimer>
#include <QTemporaryDir>

#include <algorithm>
#include <windows.h>
#include <QSignalSpy>
#include <QStringList>

#include "versus/receiver/receiver_supervisor.h"

using versus::receiver::ReceiveCardConfig;
using versus::receiver::ReceiveCardState;
using versus::receiver::ReceiverSupervisor;
using versus::receiver::WorkerStats;

#ifndef FAKE_RECEIVER_WORKER_PATH
#error "FAKE_RECEIVER_WORKER_PATH must be defined by CMake for the supervisor test"
#endif

namespace {

QString fakeWorkerPath()
{
    return QStringLiteral(FAKE_RECEIVER_WORKER_PATH);
}

ReceiveCardConfig cardConfig()
{
    ReceiveCardConfig config;
    config.streamId = "stream-a";
    config.room = "studio";
    config.password = "secret";
    config.salt = "vdo.ninja";
    config.senderName = "SpoutPut: Guest 1";
    config.bufferMs = 60;
    config.audioDeviceId = "{0.0.0.00000000}.{test-device}";
    config.volume = 40;
    config.mute = false;
    return config;
}

// Past the supervisor's stop grace period, so a superseded timer would have fired by now.
constexpr int kPastGraceMs = 2600;

}  // namespace

class TestReceiverSupervisor : public QObject {
    Q_OBJECT

  private slots:
    void startsStoppedThenReachesLive();
    void restartsOnceThenFails();
    void crashAfterLiveFailsOnceWithHook();
    void errorEventFailsCardOnceAndKillsWorker();
    void failedStateEventFailsCardOnce();

    void deactivateThenActivateStaysLive();
    void stopDoesNotRunParentClearHook();
    void stopIgnoringWorkerIsKilledWithinGrace();

    void forwardsStderrAndStaysLive();
    void survivesOverlongStdoutLine();
    void dropsOverlongStderrWithoutNewline();

    void workerRunsInKillOnCloseJob();
    void sendsInitialAudioAndBufferCommands();
    void applyBufferReachesWorker();

    void reportsWorkerStats();
    void createsKillOnCloseJobObject();
    void deactivateWithoutActivateIsANoOp();

    // Repair round 3 (t22 findings).
    void destructorWithLiveCardIsClean();
    void replacingAStubbornWorkerIsNotARestart();
    void parentDoesNotOwnTheCardLogFile();
    void errorAfterStopKeepsStoppedWithoutHook();
    void failedThenLiveStaysFailed();
    void splitStderrLineIsEmittedOnce();
    void dropsHugeStderrLineFromASingleRead();
    void keepsFollowingStderrLinesAfterAnOverlongLine_data();
    void keepsFollowingStderrLinesAfterAnOverlongLine();
    void destructorKillsWorkersWithoutAJobObject();
    void crashRestartNeverHostsTheClearFrame();
    void repeatedDeactivateSendsOneStop();
    void redactedUrlAndLogPathReachTheLogLines();
    void statsAreCachedAndWorkerPidClearsOnStop();
    void diagnosticsReportTotalsStatsAndConfiguredLogPath();
    void liveDuringReapDoesNotEmitLive();
    void reapTimeoutFailsWithNamedDetailInsteadOfRestarting();
};

void TestReceiverSupervisor::startsStoppedThenReachesLive()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    QSignalSpy states(&supervisor, &ReceiverSupervisor::cardStateChanged);

    const int card = supervisor.addCard(cardConfig());
    QCOMPARE(card, 0);
    QCOMPARE(supervisor.state(card), ReceiveCardState::Stopped);

    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    QVERIFY2(states.count() >= 2, "activation must report Starting before Live");
    QCOMPARE(states.at(0).at(1).value<ReceiveCardState>(), ReceiveCardState::Starting);
    QCOMPARE(states.at(states.count() - 1).at(1).value<ReceiveCardState>(),
             ReceiveCardState::Live);
}

void TestReceiverSupervisor::restartsOnceThenFails()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=crash")});

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);

    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Failed, 20000);
    QCOMPARE(supervisor.restartCount(card), 1);
}

void TestReceiverSupervisor::crashAfterLiveFailsOnceWithHook()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(),
                                  {QStringLiteral("--mode=crash-after-live")});
    QVector<int> clearedCards;
    supervisor.setClearFrameHook(
        [&clearedCards](int cardIndex) { clearedCards.append(cardIndex); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);

    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Failed, 20000);
    QCOMPARE(supervisor.restartCount(card), 1);
    QCOMPARE(clearedCards, QVector<int>{card});
}

void TestReceiverSupervisor::errorEventFailsCardOnceAndKillsWorker()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=error-alive")});
    QVector<int> clearedCards;
    supervisor.setClearFrameHook(
        [&clearedCards](int cardIndex) { clearedCards.append(cardIndex); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);

    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Failed, 15000);
    QVERIFY2(supervisor.stateDetail(card).contains(QStringLiteral("salt")),
             "the worker's error detail must reach the card");
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(card), 5000);
    QCOMPARE(clearedCards, QVector<int>{card});
}

void TestReceiverSupervisor::failedStateEventFailsCardOnce()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=failed-exit")});
    QVector<int> clearedCards;
    supervisor.setClearFrameHook(
        [&clearedCards](int cardIndex) { clearedCards.append(cardIndex); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);

    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Failed, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(card), 5000);
    // A reported failure is terminal: it must not be restarted, and the hook runs exactly once.
    QTest::qWait(300);
    QCOMPARE(clearedCards.size(), 1);
    QCOMPARE(clearedCards.at(0), card);
}

void TestReceiverSupervisor::deactivateThenActivateStaysLive()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    // The stop grace timer belongs to the process attempt that armed it. Reactivating straight
    // away must not let the stale timer kill the new attempt.
    supervisor.deactivate(card);
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    QTest::qWait(kPastGraceMs);
    QCOMPARE(supervisor.state(card), ReceiveCardState::Live);
    QVERIFY2(supervisor.workerRunning(card), "the reactivated worker must still be running");
    QCOMPARE(supervisor.restartCount(card), 0);
}

void TestReceiverSupervisor::stopDoesNotRunParentClearHook()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    QVector<int> clearedCards;
    supervisor.setClearFrameHook(
        [&clearedCards](int cardIndex) { clearedCards.append(cardIndex); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    supervisor.deactivate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Stopped, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(card), 5000);

    // The worker owns the clear frame on a user stop; the parent must not publish a second one.
    QCOMPARE(clearedCards.size(), 0);
}

void TestReceiverSupervisor::stopIgnoringWorkerIsKilledWithinGrace()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=ignore-stop")});
    QVector<int> clearedCards;
    supervisor.setClearFrameHook(
        [&clearedCards](int cardIndex) { clearedCards.append(cardIndex); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
    QVERIFY(supervisor.workerRunning(card));

    QElapsedTimer timer;
    timer.start();
    supervisor.deactivate(card);

    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(card), 5000);
    QVERIFY2(timer.elapsed() >= 1000,
             "a stop-ignoring worker must be given the grace period before it is killed");
    QCOMPARE(supervisor.state(card), ReceiveCardState::Stopped);
    QCOMPARE(clearedCards.size(), 0);
}

void TestReceiverSupervisor::forwardsStderrAndStaysLive()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=stderr-flood")});

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);

    // Two pipe buffers of stderr would block a worker nobody drains, so reaching Live proves the
    // supervisor read it.
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 20000);
    QVERIFY2(supervisor.consumedStderrBytes(card) > 65536,
             "the supervisor must drain the worker's stderr");
    QVERIFY(supervisor.workerRunning(card));
}

void TestReceiverSupervisor::survivesOverlongStdoutLine()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=stdout-flood")});

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);

    // 1 MiB with no newline must be discarded up to the next newline, and the valid state line
    // that follows must still decode.
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 20000);
    QVERIFY2(supervisor.droppedStdoutBytes(card) > 1024 * 1024 - 1,
             "the overlong line must be counted as dropped");
    QVERIFY(supervisor.workerRunning(card));

    // Still responsive afterwards: a normal stop completes.
    supervisor.deactivate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Stopped, 15000);
}

void TestReceiverSupervisor::dropsOverlongStderrWithoutNewline()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=stderr-overlong")});
    QSignalSpy stderrSpy(&supervisor, &ReceiverSupervisor::workerStderr);

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 20000);

    // The worker writes 128 KiB with no delimiter and then one complete line. Without a cap the
    // run is glued onto that line and emitted as a 128 KiB "line"; with a cap the run is discarded
    // and the following line arrives intact.
    QTRY_VERIFY_WITH_TIMEOUT(stderrSpy.count() > 0, 10000);
    bool sawAfterFlood = false;
    for (const auto &arguments : stderrSpy) {
        const QString text = arguments.at(1).toString();
        QVERIFY2(text.size() < 4096,
                 qPrintable(QStringLiteral("an overlong stderr run was emitted as a %1-byte line")
                                .arg(text.size())));
        if (text == QStringLiteral("after-flood")) {
            sawAfterFlood = true;
        }
    }
    QVERIFY2(sawAfterFlood, "the line after the overlong run must still be delivered");
    // The discarded bytes are visible rather than silent: a support bundle has to be able to say
    // that stderr was truncated.
    QVERIFY2(supervisor.droppedStderrBytes(card) > 65536,
             "the overlong stderr run must be counted as dropped");
}

void TestReceiverSupervisor::workerRunsInKillOnCloseJob(){
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    QVERIFY2(supervisor.processInJob(card),
             "the worker must be inside the supervisor's kill-on-close job object");
}

void TestReceiverSupervisor::sendsInitialAudioAndBufferCommands()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    QSignalSpy stats(&supervisor, &ReceiverSupervisor::cardStats);

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    // The fake worker echoes the audio and buffer values it applied, so a stats event carrying
    // them proves the supervisor sent both commands right after Start.
    bool sawAudio = false;
    bool sawBuffer = false;
    QTRY_VERIFY_WITH_TIMEOUT(stats.count() > 0, 5000);
    for (const auto &arguments : stats) {
        const WorkerStats reported = arguments.at(1).value<WorkerStats>();
        if (qAbs(reported.audioLevelRms - 0.40) < 0.001) {
            sawAudio = true;
        }
        if (reported.bufferMs == 60) {
            sawBuffer = true;
        }
    }
    QVERIFY2(sawAudio, "the initial set_audio must reach the worker (volume 40 => rms 0.40)");
    QVERIFY2(sawBuffer, "the initial set_buffer must reach the worker (60 ms)");
}

void TestReceiverSupervisor::applyBufferReachesWorker()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    QSignalSpy stats(&supervisor, &ReceiverSupervisor::cardStats);

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    supervisor.applyBuffer(card, 120);

    const auto sawBuffer = [&stats](int bufferMs) {
        for (const auto &arguments : stats) {
            if (arguments.at(1).value<WorkerStats>().bufferMs == bufferMs) {
                return true;
            }
        }
        return false;
    };
    QTRY_VERIFY_WITH_TIMEOUT(sawBuffer(120), 5000);
    QVERIFY2(sawBuffer(120), "applyBuffer must reach the running worker");
}

void TestReceiverSupervisor::reportsWorkerStats()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    QSignalSpy stats(&supervisor, &ReceiverSupervisor::cardStats);

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);

    QTRY_VERIFY_WITH_TIMEOUT(stats.count() > 0, 15000);
    const WorkerStats reported = stats.at(0).at(1).value<WorkerStats>();
    QVERIFY2(reported.framesDecoded > 0, "the fake worker must report decoded frames");
}

void TestReceiverSupervisor::createsKillOnCloseJobObject()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    QVERIFY2(supervisor.jobObjectValid(),
             "the supervisor must own a kill-on-close job object");
}

void TestReceiverSupervisor::deactivateWithoutActivateIsANoOp()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    QVector<int> clearedCards;
    supervisor.setClearFrameHook(
        [&clearedCards](int cardIndex) { clearedCards.append(cardIndex); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.deactivate(card);

    QCOMPARE(supervisor.state(card), ReceiveCardState::Stopped);
    QVERIFY(clearedCards.isEmpty());
}

void TestReceiverSupervisor::destructorWithLiveCardIsClean()
{
    // A Live card owns a running QProcess. Destroying the supervisor must not restart it (the job
    // kill delivers finished() while the card is still Live), and it must not destroy a QProcess
    // that is still running: Qt logs "QProcess: Destroyed while process ... is still running".
    QTest::failOnWarning(QRegularExpression(QStringLiteral("QProcess: Destroyed while process")));
    {
        ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
        const int card = supervisor.addCard(cardConfig());
        supervisor.activate(card);
        QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
        QVERIFY(supervisor.workerRunning(card));
    }
}

void TestReceiverSupervisor::replacingAStubbornWorkerIsNotARestart()
{
    // A worker that ignores stop for a while must be killed and reaped before a new one starts. If
    // startProcess resets the stopping/reaping flags before the old process is gone, the finished()
    // that arrives later looks like an unexpected exit and triggers a restart on top of a process
    // that is already running - a QProcess::start() on a running process, and stale output from the
    // old attempt read as the new one's.
    QTest::failOnWarning(QRegularExpression(QStringLiteral("QProcess: Destroyed while process")));
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=slow-stop")});
    QVector<int> clearedCards;
    supervisor.setClearFrameHook([&clearedCards](int card) { clearedCards.append(card); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    // Stopping a worker that takes its time must end Stopped, with no restart and no failure hook.
    supervisor.deactivate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Stopped, 15000);
    QTest::qWait(600);
    QCOMPARE(supervisor.state(card), ReceiveCardState::Stopped);
    QVERIFY2(clearedCards.isEmpty(), "a user stop must not fire the failure hook");

    // And the card is usable again afterwards: one clean start, not a second one on top of a corpse.
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
    supervisor.deactivate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Stopped, 15000);
}

void TestReceiverSupervisor::parentDoesNotOwnTheCardLogFile()
{
    // The worker owns and rotates card-<i>-<uuid>.log. The parent only passes the path in the Start
    // command and records lifecycle events in its own log, so it must never open a rotating sink on
    // the card file: two writers rotating the same file lose lines.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    supervisor.setLogDirectory(dir.path());

    const int card = supervisor.addCard(cardConfig());
    const QString logPath = supervisor.cardLogPath(card);
    QVERIFY(!logPath.isEmpty());
    QVERIFY2(logPath.startsWith(dir.path()), qPrintable(logPath));
    QVERIFY2(!QFile::exists(logPath), "the parent must not create the worker's log file");

    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
    // The fake worker does not write it either, which is exactly the point: nothing on the parent
    // side may have touched it.
    QVERIFY2(!QFile::exists(logPath), qPrintable(logPath));
    supervisor.deactivate(card);
}

void TestReceiverSupervisor::errorAfterStopKeepsStoppedWithoutHook()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=error-after-stop")});
    QVector<int> clearedCards;
    supervisor.setClearFrameHook(
        [&clearedCards](int cardIndex) { clearedCards.append(cardIndex); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    supervisor.deactivate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Stopped, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(card), 5000);
    QTest::qWait(300);

    // The worker reports an error after the stop was issued. The stop path owns the outcome, so the
    // card must not flip to Failed and the parent must not fire the clear-frame hook.
    QCOMPARE(supervisor.state(card), ReceiveCardState::Stopped);
    QCOMPARE(clearedCards.size(), 0);
}

void TestReceiverSupervisor::failedThenLiveStaysFailed()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=failed-then-live")});

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);

    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Failed, 15000);
    // The same connection then claims to be live; a terminal failure must not be contradicted by a
    // later state event.
    QTest::qWait(500);
    QCOMPARE(supervisor.state(card), ReceiveCardState::Failed);
}

void TestReceiverSupervisor::splitStderrLineIsEmittedOnce()
{
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=stderr-split")});
    QStringList lines;
    QObject::connect(&supervisor, &ReceiverSupervisor::workerStderr,
                     [&lines](int, const QString &line) { lines.append(line); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    // The worker wrote "partial-", paused, then "rest\n": one line, not two.
    QTRY_VERIFY_WITH_TIMEOUT(lines.contains(QStringLiteral("partial-rest")), 5000);
    QCOMPARE(lines.count(QStringLiteral("partial-")), 0);
}

namespace {

// Captures the supervisor's Qt warnings/info, which is how the card lifecycle lines (with the
// redacted url and the card log path) are observable without a log file.
QStringList g_capturedMessages;

void captureMessage(QtMsgType, const QMessageLogContext &, const QString &message)
{
    g_capturedMessages.append(message);
}

class MessageCapture {
  public:
    MessageCapture() { g_previous = qInstallMessageHandler(&captureMessage); }
    ~MessageCapture() { qInstallMessageHandler(g_previous); }
    [[nodiscard]] bool contains(const QString &needle) const
    {
        return std::any_of(g_capturedMessages.cbegin(), g_capturedMessages.cend(),
                           [&needle](const QString &line) { return line.contains(needle); });
    }

  private:
    QtMessageHandler g_previous = nullptr;
};

int countLines(const QStringList &lines, const QString &prefix)
{
    return static_cast<int>(std::count_if(lines.cbegin(), lines.cend(), [&prefix](const QString &l) {
        return l == prefix;
    }));
}

}  // namespace

void TestReceiverSupervisor::keepsFollowingStderrLinesAfterAnOverlongLine_data()
{
    QTest::addColumn<QString>("mode");
    // The literal single write, and the same payload with one line in front so the overlong line
    // and its tail reach the loop in one buffer rather than as a delimiter-free run.
    QTest::newRow("single-write") << QStringLiteral("--mode=stderr-huge-with-tail");
    QTest::newRow("line-then-huge") << QStringLiteral("--mode=stderr-huge-tail-after-line");
}

void TestReceiverSupervisor::keepsFollowingStderrLinesAfterAnOverlongLine()
{
    // R3: the loop dropped an overlong line and then kept using the newline index it had already
    // consumed, so the rest of the buffer was sliced as one mangled line and wiped - the line after
    // the overlong one never arrived and the partial tail was lost.
    QFETCH(QString, mode);
    QStringList lines;  // declared before the supervisor so it outlives any signal it emits
    ReceiverSupervisor supervisor(fakeWorkerPath(), {mode});
    connect(&supervisor, &ReceiverSupervisor::workerStderr, this,
            [&lines](int, const QString &line) { lines.append(line); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    QTRY_VERIFY2_WITH_TIMEOUT(lines.contains(QStringLiteral("after-huge")),
                              qPrintable(QStringLiteral("mode %1 never delivered after-huge; got %2")
                                             .arg(mode, lines.join(QStringLiteral("|")))),
                              5000);
    QVERIFY2(supervisor.droppedStderrBytes(card) > 64 * 1024,
             qPrintable(QStringLiteral("dropped=%1").arg(supervisor.droppedStderrBytes(card))));
    for (const QString &line : lines) {
        QVERIFY2(line.size() < 4096,
                 qPrintable(QStringLiteral("oversized line of %1 bytes").arg(line.size())));
    }
    // The tail has no delimiter, so it must still be pending: "partial" is seven bytes.
    QCOMPARE(supervisor.pendingStderrBytes(card), qint64(7));
}
void TestReceiverSupervisor::dropsHugeStderrLineFromASingleRead()
{
    // M1: the cap used to protect only the delimiter-free case. One write holding 96 KiB *and* its
    // newline produced a complete line that went straight to the parent log.
    QStringList lines;  // declared before the supervisor so it outlives any signal it emits
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=stderr-huge-line")});
    connect(&supervisor, &ReceiverSupervisor::workerStderr, this,
            [&lines](int, const QString &line) { lines.append(line); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    QTRY_VERIFY_WITH_TIMEOUT(lines.contains(QStringLiteral("after-huge")), 5000);
    QVERIFY2(supervisor.droppedStderrBytes(card) > 64 * 1024,
             qPrintable(QStringLiteral("dropped=%1").arg(supervisor.droppedStderrBytes(card))));
    for (const QString &line : lines) {
        QVERIFY2(line.size() < 4096,
                 qPrintable(QStringLiteral("oversized line of %1 bytes").arg(line.size())));
    }
}

void TestReceiverSupervisor::destructorKillsWorkersWithoutAJobObject()
{
    // M3: when the job object could not be created, closing the handle is not available as a kill,
    // so the destructor has to kill explicitly or the worker outlives the parent.
    QTest::failOnWarning(QRegularExpression(QStringLiteral("QProcess: Destroyed while process")));
    quint64 pid = 0;
    {
        ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
        supervisor.setJobObjectEnabled(false);
        QVERIFY2(!supervisor.jobObjectValid(), "this test needs the no-job-object path");

        const int card = supervisor.addCard(cardConfig());
        supervisor.activate(card);
        QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
        pid = supervisor.workerPid(card);
        QVERIFY(pid != 0);
    }
#ifdef _WIN32
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (process != nullptr) {
        QCOMPARE(WaitForSingleObject(process, 5000), static_cast<DWORD>(WAIT_OBJECT_0));
        CloseHandle(process);
    }
#endif
}

void TestReceiverSupervisor::crashRestartNeverHostsTheClearFrame()
{
    // M3 + spec: on a crash the supervisor must not host a clear-frame sender of its own. It reaps
    // the worker, frees the name, and the restarting worker clears before content - so the parent
    // hook must not fire, and a second Start must reach the child.
    QTemporaryDir markerDir;
    QVERIFY(markerDir.isValid());
    // Both are captured by the lambdas below, so they must be constructed before the supervisor and
    // therefore destroyed after it: a stderr read during its destruction must not write into them.
    QStringList lines;
    QVector<int> hookCards;
    ReceiverSupervisor supervisor(
        fakeWorkerPath(),
        {QStringLiteral("--mode=crash-once"), QStringLiteral("--echo-commands"),
         QStringLiteral("--marker=") + markerDir.filePath(QStringLiteral("crashed.marker"))});
    connect(&supervisor, &ReceiverSupervisor::workerStderr, this,
            [&lines](int, const QString &line) { lines.append(line); });
    supervisor.setClearFrameHook([&hookCards](int card) { hookCards.append(card); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
    QTRY_COMPARE_WITH_TIMEOUT(countLines(lines, QStringLiteral("CMD:start")), 2, 15000);

    QVERIFY2(hookCards.isEmpty(), "a crash restart must not run the parent clear-frame hook");
    QCOMPARE(supervisor.totalRestartCount(card), 1);
    supervisor.deactivate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Stopped, 15000);
}

void TestReceiverSupervisor::repeatedDeactivateSendsOneStop()
{
    // M3: deactivate is idempotent. A second call while the first stop is still in flight must not
    // send a second Stop or restack the state.
    QStringList lines;  // outlives the supervisor, see above
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=slow-stop"),
                                                     QStringLiteral("--echo-commands")});
    connect(&supervisor, &ReceiverSupervisor::workerStderr, this,
            [&lines](int, const QString &line) { lines.append(line); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
    supervisor.deactivate(card);
    supervisor.deactivate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Stopped, 15000);
    QTest::qWait(400);
    QCOMPARE(supervisor.state(card), ReceiveCardState::Stopped);
    QCOMPARE(countLines(lines, QStringLiteral("CMD:stop")), 1);
}

void TestReceiverSupervisor::redactedUrlAndLogPathReachTheLogLines()
{
    // M5 + N2: the card's redacted url is what the lifecycle lines print (never the raw one), and
    // every stop/crash line names the card log so a support bundle can follow it.
    MessageCapture capture;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    supervisor.setLogDirectory(dir.path());
    ReceiveCardConfig config = cardConfig();
    config.redactedUrl = "https://vdo.ninja/?view=abc123&password=***";
    const int card = supervisor.addCard(config);
    const QString logPath = supervisor.cardLogPath(card);

    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
    QVERIFY2(capture.contains(QStringLiteral("code=receiver.start")), "no start line was logged");
    QVERIFY2(capture.contains(QStringLiteral("url=https://vdo.ninja/?view=abc123&password=***")),
             "the start line did not carry the redacted url");
    QVERIFY2(!capture.contains(QStringLiteral("secret")), "the raw password reached the log");

    supervisor.deactivate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Stopped, 15000);
    QVERIFY2(capture.contains(QStringLiteral("code=receiver.stop")), "no stop line was logged");
    QVERIFY2(capture.contains(QStringLiteral("log=") + logPath),
             qPrintable(QStringLiteral("the stop line did not carry %1").arg(logPath)));
}

void TestReceiverSupervisor::statsAreCachedAndWorkerPidClearsOnStop()
{
    // M3: the last stats event is kept so a UI that attaches late still sees numbers, and the pid
    // is cleared once the worker is gone instead of naming a recycled pid.
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    QTRY_VERIFY_WITH_TIMEOUT(supervisor.lastStats(card).has_value(), 5000);
    QCOMPARE(supervisor.lastStats(card)->fps, 30.0);
    QVERIFY(supervisor.workerPid(card) != 0);

    supervisor.deactivate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Stopped, 15000);
    QCOMPARE(supervisor.workerPid(card), quint64{0});
}

void TestReceiverSupervisor::diagnosticsReportTotalsStatsAndConfiguredLogPath()
{
    // R7: the diagnostics entry has to carry what actually happened - every restart, the live stats,
    // the log path the card was given, and a url that is redacted even if the caller handed in
    // something raw.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString explicitLog = dir.filePath(QStringLiteral("explicit-card.log"));

    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    ReceiveCardConfig config = cardConfig();
    config.logPath = explicitLog.toStdString();
    config.redactedUrl = "https://vdo.ninja/?view=abc123&password=hunter2";
    const int card = supervisor.addCard(config);

    QCOMPARE(supervisor.cardLogPath(card), explicitLog);

    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(supervisor.lastStats(card).has_value(), 5000);

    const nlohmann::json receive = supervisor.receiveDiagnostics();
    QCOMPARE(receive.size(), std::size_t{1});
    const nlohmann::json &entry = receive[0];
    QCOMPARE(entry["log_path"].get<std::string>(), explicitLog.toStdString());
    QVERIFY2(entry["url"].get<std::string>().find("hunter2") == std::string::npos,
             entry["url"].dump().c_str());
    QVERIFY2(entry["url"].get<std::string>().find("password=***") != std::string::npos,
             entry["url"].dump().c_str());
    QCOMPARE(entry["fps"].get<double>(), 30.0);
    QCOMPARE(entry["bitrate_kbps"].get<int>(), 4000);
    QCOMPARE(entry["buffer_ms"].get<int>(), 60);
    QCOMPARE(entry["reconnects"].get<int>(), 0);
    supervisor.deactivate(card);
}

void TestReceiverSupervisor::liveDuringReapDoesNotEmitLive()
{
    // R9: once a stop is in flight the card is leaving, so a worker that claims "live" on its way
    // out must not put it back into Live.
    QStringList states;
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=stop-then-live")});
    connect(&supervisor, &ReceiverSupervisor::cardStateChanged, this,
            [&states](int, ReceiveCardState state, const QString &) {
                states.append(QString::number(static_cast<int>(state)));
            });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    supervisor.deactivate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Stopped, 15000);
    QTest::qWait(700);
    // The worker announced "live" after the stop: the card must still be Stopped, and no Live
    // transition may appear after the stop was requested.
    QCOMPARE(supervisor.state(card), ReceiveCardState::Stopped);
    const int liveValue = static_cast<int>(ReceiveCardState::Live);
    int liveAfterStop = 0;
    bool stopSeen = false;
    for (const QString &state : states) {
        if (state == QString::number(static_cast<int>(ReceiveCardState::Stopped))) {
            stopSeen = true;
            continue;
        }
        if (stopSeen && state == QString::number(liveValue)) {
            ++liveAfterStop;
        }
    }
    QCOMPARE(liveAfterStop, 0);
}

void TestReceiverSupervisor::reapTimeoutFailsWithNamedDetailInsteadOfRestarting()
{
    // R9: if the old worker somehow survives the bounded reap, the card must fail with a named
    // detail instead of calling start() on a running QProcess. TerminateProcess makes that state
    // almost unreachable on Windows, so the seam forces the branch.
    QStringList lines;
    // The card reaches Live first; asking the worker for a buffer change kills it, which is the
    // restart path where startProcess reaps the old worker. The seam then models a worker that
    // survives being killed.
    ReceiverSupervisor supervisor(fakeWorkerPath(),
                                  {QStringLiteral("--mode=crash-on-command"),
                                   QStringLiteral("--echo-commands")});
    connect(&supervisor, &ReceiverSupervisor::workerStderr, this,
            [&lines](int, const QString &line) { lines.append(line); });

    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
    QCOMPARE(countLines(lines, QStringLiteral("CMD:start")), 1);

    supervisor.setReapSimulationForTesting(true);
    supervisor.applyBuffer(card, 999);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Failed, 15000);
    QVERIFY2(supervisor.stateDetail(card).contains(QStringLiteral("did not exit")),
             qPrintable(supervisor.stateDetail(card)));
    QTest::qWait(400);
    QCOMPARE(supervisor.state(card), ReceiveCardState::Failed);
    QCOMPARE(countLines(lines, QStringLiteral("CMD:start")), 1);
}
QTEST_GUILESS_MAIN(TestReceiverSupervisor)
#include "test_receiver_supervisor.moc"

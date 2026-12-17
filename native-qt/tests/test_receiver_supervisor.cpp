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
    void deactivateLeavesAFailedCardFailed();

    void deactivateThenActivateStaysLive();
    void stopKeepsTheCardLiveUntilTheWorkerExits();
    void deferredStdoutIsDrainedBeforeClassifyingTheExit();
    void destructorKillsAWorkerThatTheJobObjectNeverCovered();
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
    void diagnosticsPublishMeasuredMetrics();
    void diagnosticsReconnectsCombineWorkerRestartsAndViewerReconnects();
    void liveDuringReapDoesNotEmitLive();
    void reapTimeoutFailsWithNamedDetailInsteadOfRestarting();

    // Backlog C (closeout 01#4, 01#5, 01#9).
    void addCardClampsOutOfRangeNumericFields();
    void destructorSharesOneDeadlineAcrossLiveCards();
    void failedIsEmittedAfterTheWorkerIsReapedAndCleared();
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

void TestReceiverSupervisor::deactivateLeavesAFailedCardFailed()
{
    // Review 01#8: Stop on a card that already failed used to relabel it Stopped, erasing the named
    // failure (and logging a stop nobody asked for). Failed is terminal; deactivate is a no-op there.
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=failed-exit")});
    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);

    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Failed, 15000);
    QVERIFY2(supervisor.stateDetail(card).contains(QStringLiteral("decoder unavailable")),
             qPrintable(supervisor.stateDetail(card)));
    const QString failedDetail = supervisor.stateDetail(card);

    supervisor.deactivate(card);
    QTest::qWait(200);
    QCOMPARE(supervisor.state(card), ReceiveCardState::Failed);
    QCOMPARE(supervisor.stateDetail(card), failedDetail);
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
    // Review 01#3: the worker's own words must survive, and no crash-loop restart may be counted.
    // finished() can arrive before its stdout, so without the drain this becomes "restarting after
    // exit code 0" and then "worker exited again within 60 s".
    QCOMPARE(supervisor.restartCount(card), 0);
    QCOMPARE(supervisor.totalRestartCount(card), 0);
    QVERIFY2(supervisor.stateDetail(card).contains(QStringLiteral("decoder unavailable")),
             qPrintable(supervisor.stateDetail(card)));
}

void TestReceiverSupervisor::stopKeepsTheCardLiveUntilTheWorkerExits()
{
    // Review 01#1: the card must not read Stopped (nor drop its pid) while the worker is still running
    // its clear-frame hold, or a caller that reacts to Stopped tears down the job and kills the worker
    // mid-clear. ignore-stop makes the worker outlive the Stop long enough to observe.
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=ignore-stop")});
    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);

    supervisor.deactivate(card);
    // Synchronously after the call: still Live, still running. The transition belongs to handleFinished.
    QCOMPARE(supervisor.state(card), ReceiveCardState::Live);
    QVERIFY(supervisor.workerRunning(card));

    // The grace path kills it once the hold expires, and only then does the card become Stopped.
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Stopped, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(card), 5000);
}
void TestReceiverSupervisor::deferredStdoutIsDrainedBeforeClassifyingTheExit()
{
    // Review 01#3, deterministically. Windows can deliver QProcess::finished before
    // readyReadStandardOutput, so a worker that reports "failed" and exits at once would be classified
    // from a stale state as an unexpected crash - restarted, counted, and its reason overwritten by the
    // crash-loop text. The seam holds the readyRead-driven read back so the reporting line is provably
    // still queued when finished() arrives; only the drain inside handleFinished can see it.
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=failed-exit")});
    QVector<int> clearedCards;
    supervisor.setClearFrameHook([&clearedCards](int cardIndex) { clearedCards.append(cardIndex); });
    const int card = supervisor.addCard(cardConfig());
    supervisor.setStdoutDeferredForTesting(card, true);
    supervisor.activate(card);

    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Failed, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(card), 5000);
    QTest::qWait(300);

    // The worker's own words, not a crash classification: no restart was counted, and the detail is the
    // one it reported rather than "worker exited (code ...)".
    QCOMPARE(supervisor.restartCount(card), 0);
    QCOMPARE(supervisor.totalRestartCount(card), 0);
    QVERIFY2(supervisor.stateDetail(card).contains(QStringLiteral("decoder unavailable")),
             qPrintable(supervisor.stateDetail(card)));
    QVERIFY2(!supervisor.stateDetail(card).contains(QStringLiteral("restarting")),
             qPrintable(supervisor.stateDetail(card)));
    QCOMPARE(clearedCards.size(), 1);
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
    // Stopped now means "the worker finished its clear hold", which can be a tick before the process
    // handle closes; the pid clears with the exit (review 01#1).
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.workerPid(card), quint64{0}, 5000);
}

void TestReceiverSupervisor::diagnosticsReportTotalsStatsAndConfiguredLogPath()
{
    // R7: the diagnostics entry has to carry what actually happened - every restart, the live stats,
    // the log path the card was given, and a url that is redacted even if the caller handed in
    // something raw.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString explicitLog = dir.filePath(QStringLiteral("explicit-card.log"));

    ReceiverSupervisor supervisor(
        fakeWorkerPath(),
        {QStringLiteral("--mode=live"), QStringLiteral("--frames-dropped=7")});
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
    // review 01#5: late_drops used to be published as a permanent 0 even though the worker counted the
    // drops. The fake worker reports 7 through --frames-dropped, so 0 can only mean "not wired".
    QCOMPARE(entry["late_drops"].get<int>(), 7);
    // The decoder facts the worker reports now reach the diagnostics too; before this they were
    // written as empty strings and zeros because the stats event carried no such fields.
    QCOMPARE(entry["codec"].get<std::string>(), std::string("H.264"));
    QCOMPARE(entry["decoder_backend"].get<std::string>(), std::string("Media Foundation"));
    QCOMPARE(entry["coded_width"].get<int>(), 1920);
    QCOMPARE(entry["coded_height"].get<int>(), 1088);
    QCOMPARE(entry["display_width"].get<int>(), 1920);
    QCOMPARE(entry["display_height"].get<int>(), 1080);
    QCOMPARE(entry["reconnects"].get<int>(), 0);
    // A worker that has not measured these reports them absent; diagnostics must say null rather
    // than dressing an invented zero up as a measurement.
    QVERIFY(entry.contains("decode_ms"));
    QVERIFY(entry["decode_ms"].is_null());
    QVERIFY(entry.contains("av_offset_ms"));
    QVERIFY(entry["av_offset_ms"].is_null());
    supervisor.deactivate(card);
}

void TestReceiverSupervisor::diagnosticsPublishMeasuredMetrics()
{
    // The fake worker reports a measured decode time, A/V offset and in-process viewer reconnect
    // count; all three must reach diagnostics unchanged.
    ReceiverSupervisor supervisor(fakeWorkerPath(),
                                  {QStringLiteral("--mode=live"), QStringLiteral("--decode-ms=3.5"),
                                   QStringLiteral("--av-offset-ms=-12.25"),
                                   QStringLiteral("--viewer-reconnects=2")});
    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(supervisor.lastStats(card).has_value(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(
        supervisor.receiveDiagnostics()[0]["decode_ms"].is_number(), 5000);

    const nlohmann::json receive = supervisor.receiveDiagnostics();
    const nlohmann::json &entry = receive[0];
    QCOMPARE(entry["decode_ms"].get<double>(), 3.5);
    QCOMPARE(entry["av_offset_ms"].get<double>(), -12.25);
    // No worker-process restart happened; the 2 is the in-process viewer reconnect attempt count.
    QCOMPARE(entry["reconnects"].get<int>(), 2);
    supervisor.deactivate(card);
}

void TestReceiverSupervisor::diagnosticsReconnectsCombineWorkerRestartsAndViewerReconnects()
{
    // crash-once lets the first worker report its viewer reconnect count and exit; the replacement
    // worker reports its own count. Diagnostics must sum both worker-process restart(s) and both
    // workers' in-process reconnect attempts instead of reporting only one of them.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString marker = dir.filePath(QStringLiteral("crashed.marker"));
    ReceiverSupervisor supervisor(
        fakeWorkerPath(),
        {QStringLiteral("--mode=crash-once"), QStringLiteral("--marker=") + marker,
         QStringLiteral("--viewer-reconnects=2")});
    const int card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.totalRestartCount(card), 1, 15000);
    // 1 worker-process restart + 2 viewer attempts from the first process + 2 from the current one.
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.receiveDiagnostics()[0]["reconnects"].get<int>(), 5, 15000);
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
void TestReceiverSupervisor::destructorKillsAWorkerThatTheJobObjectNeverCovered()
{
    // Review 01#7: the destructor decided from the supervisor-wide jobObjectValid flag, so a card whose
    // AssignProcessToJobObject failed - job object valid, card->inJob false - was never killed by the
    // handle and never killed by the destructor either, and the worker outlived the parent.
    quint64 pid = 0;
    // A running QProcess destroyed at scope exit makes Qt print "QProcess: Destroyed while process"
    // and kill it behind the supervisor's back: the kill happens, but late and without the wait
    // this supervisor promises. Failing on that warning is what makes this slot red on the old
    // destructor branch.
    QTest::failOnWarning(QRegularExpression(QStringLiteral("QProcess: Destroyed while process")));
    {
        ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
        // The worker is never assigned to the job object: the same state a failed
        // AssignProcessToJobObject/OpenProcess leaves behind, with the job object itself valid.
        supervisor.skipJobAssignmentForTesting(true);
        const int card = supervisor.addCard(cardConfig());
        supervisor.activate(card);
        QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
        pid = supervisor.workerPid(card);
        QVERIFY(pid != 0);
        QVERIFY2(!supervisor.processInJob(card),
                 "the seam must leave the worker outside the job, or the destructor's kill is moot");
    }

#ifdef _WIN32
    // No handle means the process object is gone entirely - the good case. A live worker still
    // has one, and then it must be signalled within the kill window.
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (process != nullptr) {
        const DWORD waited = WaitForSingleObject(process, 2000);
        CloseHandle(process);
        QVERIFY2(waited == WAIT_OBJECT_0, "the worker was still running after the supervisor died");
    }
#else
    QSKIP("process liveness is only checked on Windows");
#endif
}

void TestReceiverSupervisor::addCardClampsOutOfRangeNumericFields()
{
    // S01#9: addCard stores the config startProcess sends with Start/SetAudio/SetBuffer. A hand-edited
    // setting outside the worker protocol's range used to be forwarded as-is, and the worker refuses
    // the command - so the card came up with no audio, or with a buffer nobody asked for.
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    ReceiveCardConfig config = cardConfig();
    config.volume = -40;
    config.bufferMs = 9999;
    config.splitFraction = 0.95;
    const int low = supervisor.addCard(config);
    QCOMPARE(supervisor.cardConfig(low).volume, 0);
    QCOMPARE(supervisor.cardConfig(low).bufferMs, 250);
    QCOMPARE(supervisor.cardConfig(low).splitFraction, 0.60);

    config.volume = 400;
    config.bufferMs = -5;
    config.splitFraction = 0.10;
    const int high = supervisor.addCard(config);
    QCOMPARE(supervisor.cardConfig(high).volume, 100);
    QCOMPARE(supervisor.cardConfig(high).bufferMs, 0);
    QCOMPARE(supervisor.cardConfig(high).splitFraction, 0.40);

    // And the clamped values are what startProcess actually sends: the fake worker echoes the audio
    // gain and the buffer it applied. The defaults it starts from are rms 1.0 and 0 ms, so 0.0 and
    // 250 can only come from the two commands carrying the clamped config.
    QSignalSpy stats(&supervisor, &ReceiverSupervisor::cardStats);
    supervisor.activate(low);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(low), ReceiveCardState::Live, 15000);

    const auto saw = [&stats, low](auto matches) {
        for (const auto &arguments : stats) {
            if (arguments.at(0).toInt() == low && matches(arguments.at(1).value<WorkerStats>())) {
                return true;
            }
        }
        return false;
    };
    QTRY_VERIFY_WITH_TIMEOUT(saw([](const WorkerStats &s) { return s.audioLevelRms == 0.0; }), 5000);
    QVERIFY2(saw([](const WorkerStats &s) { return s.audioLevelRms == 0.0; }),
             "the clamped volume 0 must reach the worker as set_audio");
    QTRY_VERIFY_WITH_TIMEOUT(saw([](const WorkerStats &s) { return s.bufferMs == 250; }), 5000);
    QVERIFY2(saw([](const WorkerStats &s) { return s.bufferMs == 250; }),
             "the clamped buffer 250 must reach the worker as set_buffer");
    supervisor.deactivate(low);
}

void TestReceiverSupervisor::destructorSharesOneDeadlineAcrossLiveCards()
{
    // S01#4: the destructor used to wait kStopGraceMs (2000 ms) *per* live card, so three workers were
    // ~6 s of blocked GUI thread on close. The wait is one shared deadline now, and cards that were
    // never told to stop are not waited for at all - the job handle kills them.
    QTest::failOnWarning(QRegularExpression(QStringLiteral("QProcess: Destroyed while process")));
    QElapsedTimer timer;
    {
        ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=ignore-stop")});
        for (int i = 0; i < 3; ++i) {
            const int card = supervisor.addCard(cardConfig());
            supervisor.activate(card);
            QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Live, 15000);
            QVERIFY2(supervisor.workerRunning(card), "each card must own a live worker");
        }
        timer.start();
    }
    // A per-card grace would be 6000 ms here; one shared deadline stays well under it.
    QVERIFY2(timer.elapsed() < 3000,
             qPrintable(QStringLiteral("the destructor stalled %1 ms on 3 live cards")
                            .arg(timer.elapsed())));
}

void TestReceiverSupervisor::failedIsEmittedAfterTheWorkerIsReapedAndCleared()
{
    // S01#5: failCard() used to emit cardStateChanged(Failed) before killing the worker, so a slot that
    // reacted to the signal still saw a running worker and had not been told to clear the frame. The
    // ordering is only observable from inside the signal, which is what this slot does.
    ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=error-alive")});
    bool hookRan = false;
    supervisor.setClearFrameHook([&hookRan](int) { hookRan = true; });

    int card = -1;
    bool sawFailed = false;
    bool workerRunningAtFailed = true;
    quint64 pidAtFailed = 1;
    bool hookRanAtFailed = false;
    connect(&supervisor, &ReceiverSupervisor::cardStateChanged, this,
            [&](int index, ReceiveCardState state, const QString &) {
                if (state != ReceiveCardState::Failed || index != card || sawFailed) {
                    return;
                }
                // The first Failed emission is the contract: by then the worker must be gone and the
                // hook must have run. A later duplicate cannot repair a premature first one.
                sawFailed = true;
                workerRunningAtFailed = supervisor.workerRunning(card);
                pidAtFailed = supervisor.workerPid(card);
                hookRanAtFailed = hookRan;
            });

    card = supervisor.addCard(cardConfig());
    supervisor.activate(card);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(card), ReceiveCardState::Failed, 15000);

    QVERIFY2(sawFailed, "the card never reported Failed");
    QVERIFY2(!workerRunningAtFailed,
             "Failed was emitted while the worker was still running: kill/reap must come first");
    QCOMPARE(pidAtFailed, quint64{0});
    QVERIFY2(hookRanAtFailed,
             "Failed was emitted before clearFrameHook ran: the frame was not cleared yet");
}

QTEST_GUILESS_MAIN(TestReceiverSupervisor)
#include "test_receiver_supervisor.moc"

#include <QtTest>

#include <QCoreApplication>
#include <QDir>
#include <QTemporaryDir>

#include "versus/sender/sender_supervisor.h"

using namespace versus::sender;

namespace {

QString fakeWorkerPath()
{
    return QDir(QCoreApplication::applicationDirPath())
        .filePath(QStringLiteral("fake_sender_worker.exe"));
}

SenderStartConfig sampleConfig(int slot, const QString &logDir, const std::string &streamId)
{
    SenderStartConfig cfg;
    cfg.slot = slot;
    cfg.logPath = QDir(logDir).filePath(QStringLiteral("sender_%1.log").arg(slot)).toStdString();
    cfg.selectedSourceId = "win-1";
    cfg.startOptions.streamId = streamId;
    cfg.encoderConfig.bitrate = 6000;
    return cfg;
}

}  // namespace

class TestSenderSupervisor : public QObject {
    Q_OBJECT

  private slots:
    void happyPathMultipleIsolatedSlotsAndCleanStop()
    {
        QTemporaryDir logDir;
        QVERIFY(logDir.isValid());

        SenderSupervisor sup(fakeWorkerPath(), {QStringLiteral("--mode=live")});
        sup.setLogDirectory(logDir.path());

        QVERIFY(sup.start(0, sampleConfig(0, logDir.path(), "s0")));
        QVERIFY(sup.start(1, sampleConfig(1, logDir.path(), "s1")));

        QTRY_COMPARE_WITH_TIMEOUT(sup.state(0), SenderSlotState::Live, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(sup.state(1), SenderSlotState::Live, 10000);
        QVERIFY(sup.workerRunning(0));
        QVERIFY(sup.workerRunning(1));
        QVERIFY(sup.workerPid(0) != sup.workerPid(1));
        QVERIFY(sup.processInJob(0));
        QVERIFY(sup.processInJob(1));

        sup.requestDiagnostics(0);
        QTRY_VERIFY_WITH_TIMEOUT(!sup.lastDiagnosticsJson(0).isEmpty(), 5000);

        const nlohmann::json diag = sup.senderDiagnostics();
        QVERIFY(diag.is_array());
        QCOMPARE(static_cast<int>(diag.size()), 2);

        sup.stop(0);
        QTRY_COMPARE_WITH_TIMEOUT(sup.state(0), SenderSlotState::Stopped, 10000);
        // Slot 1 remains completely unaffected by stopping Slot 0.
        QCOMPARE(sup.state(1), SenderSlotState::Live);

        sup.stopAll();
        QTRY_COMPARE_WITH_TIMEOUT(sup.state(1), SenderSlotState::Stopped, 10000);
    }

    void unexpectedCrashAutoRestartsOnceAndRecoversWithoutAffectingSibling()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString marker = dir.filePath(QStringLiteral("crash_once.marker"));

        SenderSupervisor siblingSup(fakeWorkerPath(), {QStringLiteral("--mode=live")});
        siblingSup.setLogDirectory(dir.path());
        QVERIFY(siblingSup.start(0, sampleConfig(0, dir.path(), "sibling")));
        QTRY_COMPARE_WITH_TIMEOUT(siblingSup.state(0), SenderSlotState::Live, 10000);

        SenderSupervisor crashSup(
            fakeWorkerPath(),
            {QStringLiteral("--mode=crash-once"), QStringLiteral("--marker=") + marker});
        crashSup.setLogDirectory(dir.path());
        QVERIFY(crashSup.start(1, sampleConfig(1, dir.path(), "restarted")));

        QTRY_COMPARE_WITH_TIMEOUT(crashSup.state(1), SenderSlotState::Live, 15000);
        QCOMPARE(crashSup.restartCount(1), 1);
        QCOMPARE(siblingSup.state(0), SenderSlotState::Live);

        crashSup.stopAll();
        siblingSup.stopAll();
    }

    void crashLoopLatchesFailedAfterSecondExit()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        SenderSupervisor sup(fakeWorkerPath(), {QStringLiteral("--mode=crash-loop")});
        sup.setLogDirectory(dir.path());
        QVERIFY(sup.start(0, sampleConfig(0, dir.path(), "loop")));

        QTRY_COMPARE_WITH_TIMEOUT(sup.state(0), SenderSlotState::Failed, 15000);
        QCOMPARE(sup.restartCount(0), 1);
        QVERIFY(!sup.workerRunning(0));
    }

    void liveBitratePersistsAcrossWorkerRestart()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        SenderSupervisor sup(fakeWorkerPath(), {QStringLiteral("--mode=crash-on-bitrate")});
        sup.setLogDirectory(dir.path());
        QVERIFY(sup.start(0, sampleConfig(0, dir.path(), "bitrate")));
        QTRY_COMPARE_WITH_TIMEOUT(sup.state(0), SenderSlotState::Live, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(sup.lastStats(0).has_value() &&
                                     qFuzzyCompare(sup.lastStats(0)->metrics.videoBitrateKbps, 6000.0),
                                 5000);

        sup.setLiveBitrate(0, 7500);

        // The fake worker exits on the bitrate command; the supervisor's one restart must hand
        // the replacement the persisted bitrate rather than the pre-live 6000 kbps.
        QTRY_COMPARE_WITH_TIMEOUT(sup.restartCount(0), 1, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(sup.lastStats(0).has_value() &&
                                     qFuzzyCompare(sup.lastStats(0)->metrics.videoBitrateKbps, 7500.0),
                                 10000);
        QTRY_COMPARE_WITH_TIMEOUT(sup.state(0), SenderSlotState::Live, 10000);
        sup.stopAll();
    }

    void stopKillsAWorkerThatIgnoresStop()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        SenderSupervisor sup(fakeWorkerPath(), {QStringLiteral("--mode=ignore-stop")});
        sup.setLogDirectory(dir.path());
        QVERIFY(sup.start(0, sampleConfig(0, dir.path(), "ignore-stop")));
        QTRY_COMPARE_WITH_TIMEOUT(sup.state(0), SenderSlotState::Live, 10000);
        QVERIFY(sup.workerRunning(0));

        sup.stop(0);
        // The worker ignores Stop; only the stop-grace kill can end it and return the slot to
        // Stopped.
        QTRY_COMPARE_WITH_TIMEOUT(sup.state(0), SenderSlotState::Stopped, 15000);
        QVERIFY(!sup.workerRunning(0));
    }

    void cleanProtocolFailureNeverRestarts()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        SenderSupervisor sup(fakeWorkerPath(), {QStringLiteral("--mode=clean-fail")});
        sup.setLogDirectory(dir.path());
        QVERIFY(sup.start(0, sampleConfig(0, dir.path(), "failclean")));

        QTRY_COMPARE_WITH_TIMEOUT(sup.state(0), SenderSlotState::Failed, 10000);
        QCOMPARE(sup.totalRestartCount(0), 0);
        QVERIFY(!sup.workerRunning(0));
    }
};

QTEST_MAIN(TestSenderSupervisor)
#include "test_sender_supervisor.moc"

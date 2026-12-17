#include <QtTest/QtTest>

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QLineEdit>
#include <QPushButton>
#include <QSettings>
#include <QSpinBox>
#include <QTabWidget>
#include <QDir>
#include <QTemporaryDir>

#include "versus/receiver/receive_settings.h"
#include "versus/ui/main_window.h"
#include "versus/ui/receive_card.h"
#include "versus/receiver/receiver_supervisor.h"
#include "versus/ui/receive_tab.h"

using versus::ui::MainWindow;
using versus::ui::ReceiveCard;
using versus::ui::ReceiveCardUiState;
using versus::ui::ReceiveTab;
using versus::receiver::ReceiveCardSettings;
using versus::receiver::ReceiveSettings;

class TestReceiveUi : public QObject {
    Q_OBJECT

  private slots:
    void initTestCase();
    void init();

    void mainWindowHasTabsAroundTheSendPage();
    void tabStartsAtTheDefaultCardCount();
    void cardCountClampsAndWarnsAboveEight();
    void cardObjectNamesFollowThePlan();
    void fiveStatesRenderTheirText();
    void advancedFieldsPersistPerCard();
    void bufferUsesTheHigherOfGlobalAndCard();
    void advancedFieldRangesMatchTheSpec();
    void audioComboKeepsAnUnavailableSavedDevice();
    void spoutNameDerivesFromTheStreamId();
    void autoStartSurvivesAReload();
    void activationStartsTheSupervisorCard();
    void stopTearsDownThroughTheSupervisor();
    void failureDetailComesFromTheSupervisor();
    void autoStartActivatesTheSavedCard();
    void unparsableLinkFailsWithoutAWorker();

  private:
    QTemporaryDir settingsDir_;
};

void TestReceiveUi::initTestCase()
{
    QVERIFY(settingsDir_.isValid());
    QCoreApplication::setOrganizationName(QStringLiteral("SpoutPutTests"));
    QCoreApplication::setApplicationName(QStringLiteral("ReceiveUiTest"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir_.path());
}

void TestReceiveUi::init()
{
    ReceiveSettings settings;
    settings.clear();
}

void TestReceiveUi::mainWindowHasTabsAroundTheSendPage()
{
    // The tab widget is the only structural change: the existing page keeps its object names, so
    // every objectName-based MainWindow test still finds its widget.
    MainWindow window(nullptr);
    auto *tabs = window.findChild<QTabWidget *>(QStringLiteral("mainTabs"));
    QVERIFY2(tabs != nullptr, "the main window has no mainTabs widget");
    QCOMPARE(tabs->count(), 2);
    QCOMPARE(tabs->tabText(0), QStringLiteral("Send"));
    QCOMPARE(tabs->tabText(1), QStringLiteral("Receive"));
    QVERIFY2(window.findChild<QWidget *>(QStringLiteral("mainScrollArea")) != nullptr,
             "the Send page lost its scroll area");
    QVERIFY2(window.findChild<ReceiveTab *>() != nullptr, "no ReceiveTab on the tab widget");
}

void TestReceiveUi::tabStartsAtTheDefaultCardCount()
{
    ReceiveTab tab;
    QCOMPARE(tab.cardCount(), ReceiveSettings::kDefaultCardCount);
    QVERIFY(tab.card(0) != nullptr);
    QVERIFY(tab.card(ReceiveSettings::kDefaultCardCount - 1) != nullptr);
    QVERIFY2(tab.card(ReceiveSettings::kDefaultCardCount) == nullptr,
             "a card exists past the configured count");
    QVERIFY(!tab.isMaxWarningVisible());
}

void TestReceiveUi::cardCountClampsAndWarnsAboveEight()
{
    ReceiveTab tab;
    tab.setCardCount(12);
    QCOMPARE(tab.cardCount(), 12);
    tab.show();
    QVERIFY(tab.isMaxWarningVisible());
    QVERIFY(!tab.maxWarningText().isEmpty());

    tab.setCardCount(99);
    QCOMPARE(tab.cardCount(), ReceiveSettings::kMaxCardCount);
    tab.setCardCount(4);
    QCOMPARE(tab.cardCount(), 4);
    QVERIFY(!tab.isMaxWarningVisible());
}

void TestReceiveUi::cardObjectNamesFollowThePlan()
{
    ReceiveTab tab;
    QVERIFY(tab.card(3) != nullptr);
    QCOMPARE(tab.card(3)->objectName(), QStringLiteral("receiveCard3"));
    QVERIFY(tab.card(3)->findChild<QLineEdit *>(QStringLiteral("receiveCard3Url")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QLineEdit *>(QStringLiteral("receiveCard3Label")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QPushButton *>(QStringLiteral("receiveCard3Activate")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QWidget *>(QStringLiteral("receiveCard3Status")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QWidget *>(QStringLiteral("receiveCard3AutoStart")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QWidget *>(QStringLiteral("receiveCard3SpoutName")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QWidget *>(QStringLiteral("receiveCard3AudioDevice")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QWidget *>(QStringLiteral("receiveCard3Volume")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QWidget *>(QStringLiteral("receiveCard3Mute")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QWidget *>(QStringLiteral("receiveCard3BufferMs")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QWidget *>(QStringLiteral("receiveCard3SplitPoint")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QWidget *>(QStringLiteral("receiveCard3LimitedRange")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QWidget *>(QStringLiteral("receiveCard3AlphaGain")) != nullptr);
    QVERIFY(tab.card(3)->findChild<QWidget *>(QStringLiteral("receiveCard3AlphaLift")) != nullptr);
    QCOMPARE(tab.card(3)->sectionId(), QStringLiteral("receiveCard3"));
}

void TestReceiveUi::fiveStatesRenderTheirText()
{
    ReceiveTab tab;
    ReceiveCard *card = tab.card(0);
    QVERIFY(card != nullptr);

    // A fresh card rests in Stopped with Activate available: the previous default (Starting) left
    // every card permanently "Connecting" with a disabled button.
    QCOMPARE(card->state(), ReceiveCardUiState::Stopped);
    QCOMPARE(card->statusText(), QStringLiteral("Stopped"));
    auto *button = card->findChild<QPushButton *>(QStringLiteral("receiveCard0Activate"));
    QVERIFY(button != nullptr);
    QVERIFY2(button->isEnabled(), "Activate must be available at rest");
    QCOMPARE(button->text(), QStringLiteral("Activate"));

    card->setState(ReceiveCardUiState::Starting);
    QVERIFY2(card->statusText().contains(QStringLiteral("Connecting")),
             qPrintable(card->statusText()));
    card->setState(ReceiveCardUiState::Reconnecting, QStringLiteral("last frame 2 s ago"));
    QVERIFY2(card->statusText().contains(QStringLiteral("Reconnecting")),
             qPrintable(card->statusText()));
    card->setState(ReceiveCardUiState::Live);
    QCOMPARE(card->statusText(), QStringLiteral("Live"));
    card->setState(ReceiveCardUiState::Stopped);
    QCOMPARE(card->statusText(), QStringLiteral("Stopped"));
    card->setState(ReceiveCardUiState::Failed, QStringLiteral("salt/password mismatch"));
    QVERIFY2(card->statusText().contains(QStringLiteral("Failed")),
             qPrintable(card->statusText()));
    QVERIFY2(card->statusText().contains(QStringLiteral("salt/password mismatch")),
             qPrintable(card->statusText()));

    // The button follows the state: Activate while stopped or failed, Stop while running.
    card->setState(ReceiveCardUiState::Starting);
    QCOMPARE(card->findChild<QPushButton *>(QStringLiteral("receiveCard0Activate"))->text(),
             QStringLiteral("Stop"));
    QVERIFY2(card->findChild<QPushButton *>(QStringLiteral("receiveCard0Activate"))->isEnabled(),
             "Stop must be available while starting");
    card->setState(ReceiveCardUiState::Live);
    QCOMPARE(card->findChild<QPushButton *>(QStringLiteral("receiveCard0Activate"))->text(),
             QStringLiteral("Stop"));
    card->setState(ReceiveCardUiState::Failed, QStringLiteral("worker exited"));
    QCOMPARE(card->findChild<QPushButton *>(QStringLiteral("receiveCard0Activate"))->text(),
             QStringLiteral("Activate"));
    QVERIFY(card->findChild<QPushButton *>(QStringLiteral("receiveCard0Activate"))->isEnabled());
}

void TestReceiveUi::advancedFieldsPersistPerCard()
{
    ReceiveSettings settings;
    {
        ReceiveTab tab;
        tab.setCardCount(3);
        ReceiveCardSettings card;
        card.streamId = "guest7";
        card.label = "Guest 7";
        card.spoutName = "SpoutPut: Guest 7";
        card.volume = 55;
        card.mute = true;
        card.bufferMs = 140;
        card.splitFraction = 0.55;
        card.limitedRange = true;
        card.alphaGain = 1.5;
        card.alphaLift = -0.20;
        card.autoStart = true;
        tab.card(1)->applySettings(card);
        tab.saveToSettings(&settings);
    }

    // A second tab reads the same blobs back; the neighbouring card stays default.
    ReceiveTab reopened;
    reopened.loadFromSettings(settings);
    QCOMPARE(reopened.cardCount(), 3);
    const ReceiveCardSettings loaded = reopened.card(1)->settings();
    QCOMPARE(QString::fromStdString(loaded.streamId), QStringLiteral("guest7"));
    QCOMPARE(QString::fromStdString(loaded.spoutName), QStringLiteral("SpoutPut: Guest 7"));
    QCOMPARE(loaded.volume, 55);
    QVERIFY(loaded.mute);
    QCOMPARE(loaded.bufferMs, 140);
    QCOMPARE(loaded.splitFraction, 0.55);
    QVERIFY(loaded.limitedRange);
    QCOMPARE(loaded.alphaGain, 1.5);
    QCOMPARE(loaded.alphaLift, -0.20);
    QVERIFY(reopened.card(1)->isAutoStartEnabled());
    QCOMPARE(reopened.card(0)->settings().volume, 100);
    QVERIFY2(!reopened.card(0)->isAutoStartEnabled(), "a default card must not auto-start");
}

void TestReceiveUi::bufferUsesTheHigherOfGlobalAndCard()
{
    ReceiveTab tab;
    tab.setCardCount(2);
    ReceiveCardSettings card;
    card.bufferMs = 90;
    tab.card(0)->applySettings(card);

    QCOMPARE(tab.effectiveBufferMs(0, 60), 90);
    QCOMPARE(tab.effectiveBufferMs(0, 120), 120);
    QCOMPARE(tab.effectiveBufferMs(1, 60), 60);
}

void TestReceiveUi::advancedFieldRangesMatchTheSpec()
{
    ReceiveTab tab;
    ReceiveCard *card = tab.card(0);
    QVERIFY(card != nullptr);
    auto *split = card->findChild<QDoubleSpinBox *>(QStringLiteral("receiveCard0SplitPoint"));
    auto *lift = card->findChild<QDoubleSpinBox *>(QStringLiteral("receiveCard0AlphaLift"));
    auto *buffer = card->findChild<QSpinBox *>(QStringLiteral("receiveCard0BufferMs"));
    auto *limited = card->findChild<QCheckBox *>(QStringLiteral("receiveCard0LimitedRange"));
    QVERIFY(split != nullptr);
    QVERIFY(lift != nullptr);
    QVERIFY(buffer != nullptr);
    QVERIFY(limited != nullptr);

    // Split is a fraction of the packed width, not a duration, and only the narrow band is valid.
    QCOMPARE(split->minimum(), 0.40);
    QCOMPARE(split->maximum(), 0.60);
    QCOMPARE(split->value(), 0.500);
    // Lift is normalised.
    QCOMPARE(lift->minimum(), -1.0);
    QCOMPARE(lift->maximum(), 1.0);
    QCOMPARE(lift->value(), 0.0);
    // Buffer inherits at 0 and clamps at the spec ceiling.
    QCOMPARE(buffer->minimum(), 0);
    QCOMPARE(buffer->maximum(), 250);
    QCOMPARE(buffer->value(), 0);
    QVERIFY2(limited->isChecked(), "limited-range expansion is on by default");
}

void TestReceiveUi::audioComboKeepsAnUnavailableSavedDevice()
{
    ReceiveTab tab;
    ReceiveCard *card = tab.card(0);
    auto *combo = card->findChild<QComboBox *>(QStringLiteral("receiveCard0AudioDevice"));
    QVERIFY(combo != nullptr);
    QVERIFY(combo->count() >= 1);
    QCOMPARE(combo->itemText(0), QStringLiteral("System default"));

    std::vector<versus::audio::AudioDeviceInfo> devices(2);
    devices[0].id = "{0.0.0.00000000}.{speakers}";
    devices[0].name = "Speakers";
    devices[0].isDefault = true;
    devices[1].id = "{0.0.0.00000000}.{headset}";
    devices[1].name = "Headset";
    card->setAudioDevices(devices);
    QCOMPARE(combo->count(), 3);
    QCOMPARE(combo->itemText(1), QStringLiteral("Speakers"));

    // A saved endpoint that is no longer present stays selected, with an explicit marker.
    ReceiveCardSettings settings;
    settings.audioDeviceId = "{0.0.0.00000000}.{unplugged}";
    card->applySettings(settings);
    QCOMPARE(combo->currentData().toString(),
             QStringLiteral("{0.0.0.00000000}.{unplugged}"));
    QVERIFY2(combo->currentText().contains(QStringLiteral("unavailable")),
             qPrintable(combo->currentText()));
}

void TestReceiveUi::spoutNameDerivesFromTheStreamId()
{
    ReceiveTab tab;
    ReceiveCard *card = tab.card(0);
    auto *url = card->findChild<QLineEdit *>(QStringLiteral("receiveCard0Url"));
    auto *label = card->findChild<QLineEdit *>(QStringLiteral("receiveCard0Label"));
    QVERIFY(url != nullptr);
    QVERIFY(label != nullptr);

    url->setText(QStringLiteral("https://vdo.ninja/?view=guest7&password=x"));
    QCOMPARE(card->effectiveSpoutName(), QStringLiteral("SpoutPut: guest7"));

    label->setText(QStringLiteral("Guest Seven"));
    QCOMPARE(card->effectiveSpoutName(), QStringLiteral("SpoutPut: Guest Seven"));

    // An explicit sender name wins over the derived one.
    card->findChild<QLineEdit *>(QStringLiteral("receiveCard0SpoutName"))
        ->setText(QStringLiteral("SpoutPut: Custom"));
    QCOMPARE(card->effectiveSpoutName(), QStringLiteral("SpoutPut: Custom"));
}

void TestReceiveUi::autoStartSurvivesAReload()
{
    ReceiveSettings settings;
    {
        ReceiveTab tab;
        tab.setCardCount(2);
        ReceiveCardSettings card;
        card.streamId = "guest7";
        card.autoStart = true;
        tab.card(0)->applySettings(card);
        tab.saveToSettings(&settings);
    }

    ReceiveTab reopened;
    reopened.loadFromSettings(settings);
    QVERIFY2(reopened.card(0)->isAutoStartEnabled(),
             "an auto-start card lost its toggle across a save/load");
    QVERIFY2(!reopened.card(1)->isAutoStartEnabled(),
             "a default card must not start on launch");
}
namespace {

// The supervisor test's fake worker: it speaks the protocol without a signalling server, which is what
// lets these slots prove activation and teardown with no room and no window.
QString fakeWorkerPath()
{
    return QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("fake_receiver_worker.exe"));
}

ReceiveCardSettings playableCard(const QString &streamId)
{
    ReceiveCardSettings settings;
    settings.streamId = QStringLiteral("https://vdo.ninja/?view=%1").arg(streamId).toStdString();
    settings.label = std::string("Probe");
    return settings;
}

}  // namespace

void TestReceiveUi::activationStartsTheSupervisorCard()
{
    ReceiveTab tab;
    tab.setCardCount(1);
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    tab.card(0)->applySettings(playableCard(QStringLiteral("probe")));

    QVERIFY(tab.activateCard(0));
    // Starting is set by the tab before the worker can answer, so the click has visible effect at once.
    QCOMPARE(tab.card(0)->state(), ReceiveCardUiState::Starting);
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Live, 8000);
    // Live carries the sender name the worker was told to publish.
    QVERIFY2(tab.card(0)->statusText().contains(QStringLiteral("SpoutPut")),
             qPrintable(tab.card(0)->statusText()));
    QCOMPARE(supervisor.state(0), versus::receiver::ReceiveCardState::Live);
    tab.deactivateAll();
}

void TestReceiveUi::stopTearsDownThroughTheSupervisor()
{
    ReceiveTab tab;
    tab.setCardCount(1);
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    tab.card(0)->applySettings(playableCard(QStringLiteral("probe")));

    QVERIFY(tab.activateCard(0));
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Live, 8000);

    tab.deactivateCard(0);
    QCOMPARE(tab.card(0)->state(), ReceiveCardUiState::Stopped);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(0), versus::receiver::ReceiveCardState::Stopped, 8000);
    // The worker has acknowledged the stop and is exiting; the process handle closes on its own.
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(0), 8000);
}

void TestReceiveUi::failureDetailComesFromTheSupervisor()
{
    ReceiveTab tab;
    tab.setCardCount(1);
    // The worker announces live and then fails: the card must show the supervisor's words, not a
    // generic "failed".
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(),
                                                    {QStringLiteral("--mode=failed-exit")});
    tab.setSupervisorForTesting(&supervisor);
    tab.card(0)->applySettings(playableCard(QStringLiteral("probe")));

    QVERIFY(tab.activateCard(0));
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Failed, 8000);
    QVERIFY2(!supervisor.stateDetail(0).isEmpty(), "the supervisor must name the failure");
    QVERIFY2(tab.card(0)->statusText().contains(supervisor.stateDetail(0)),
             qPrintable(tab.card(0)->statusText()));
    tab.deactivateAll();
}

void TestReceiveUi::autoStartActivatesTheSavedCard()
{
    ReceiveTab tab;
    tab.setCardCount(2);
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);

    versus::receiver::ReceiveSettings settings;
    auto card0 = playableCard(QStringLiteral("auto"));
    card0.autoStart = true;
    settings.setCard(0, card0);
    settings.setCard(1, playableCard(QStringLiteral("manual")));
    tab.loadFromSettings(settings);

    tab.applyAutoStart();
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Live, 8000);
    // The second card did not ask to start, so it must still be at rest.
    QCOMPARE(tab.card(1)->state(), ReceiveCardUiState::Stopped);
    QCOMPARE(supervisor.state(0), versus::receiver::ReceiveCardState::Live);
    tab.deactivateAll();
}

void TestReceiveUi::unparsableLinkFailsWithoutAWorker()
{
    ReceiveTab tab;
    tab.setCardCount(1);
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    ReceiveCardSettings settings;
    settings.streamId = "definitely not a link";
    tab.card(0)->applySettings(settings);

    QVERIFY(!tab.activateCard(0));
    QCOMPARE(tab.card(0)->state(), ReceiveCardUiState::Failed);
    QVERIFY2(tab.card(0)->statusText().contains(QStringLiteral("not a VDO.Ninja link")),
             qPrintable(tab.card(0)->statusText()));
    // Nothing was started, so the supervisor has no worker to reap.
    QVERIFY(!supervisor.workerRunning(0));
}
QTEST_MAIN(TestReceiveUi)
#include "test_receive_ui.moc"

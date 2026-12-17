#include <QtTest/QtTest>

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSettings>
#include <QSignalSpy>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>
#include <QDir>
#include <QTemporaryDir>
#include <QWheelEvent>

#include "versus/receiver/receive_settings.h"
#include "versus/ui/main_window.h"
#include "versus/ui/receive_card.h"
#include "versus/receiver/receiver_supervisor.h"
#include "versus/ui/receive_tab.h"
#include "versus/ui/settings_tab.h"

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
    void bufferUsesPerCardOverrideOrGlobal();
    void advancedFieldRangesMatchTheSpec();
    void audioComboKeepsAnUnavailableSavedDevice();
    void spoutNameDerivesFromTheStreamId();
    void loadingSettingsDoesNotEmitSettingsEdited();
    void autoStartSurvivesAReload();
    void activationStartsTheSupervisorCard();
    void stopTearsDownThroughTheSupervisor();
    void failureDetailComesFromTheSupervisor();
    void autoStartActivatesTheSavedCard();
    void unparsableLinkFailsWithoutAWorker();
    void roomOnlyLinkFailsWithoutAWorker();
    void clickingTheCardButtonStartsAndStopsTheSupervisorCard();
    void stopWhileStartingDoesNotStartASecondWorker();
    void derivedLabelUsesTheParserNotSubstrings();
    void autoLabelFollowsTheLinkUntilTheUserTypesOne();
    void hiddenCardsAreStoppedAndUnreachable();
    void loweringCardCountResetsAHiddenLiveCard();
    void cardHeaderControlsAndDividersFollowTheLayout();
    void alphaSlidersAndSpinBoxesStayInSync();
    void statsLabelCarriesTheWorkerNumbers();
    void globalBufferAppliesUntilPerCardOverride();
    void liveCardIdentityFieldsAreReadOnly();
    void receiveControlsHaveAccessibleNames();
    void unpackControlsReachTheSupervisorConfig();
    void senderPacksSbsOptionIsExplicitAndReachesTheSupervisor();
    void aNonZeroCardIndexDrivesItsOwnSupervisorSlot();
    void anEditedLinkIsReparsedOnReactivation();
    void receiveFieldsIgnoreScrollWheelExceptVolumeAndGlobalBuffer();
    void lowBufferForRttWarnsAndClearsOnOverride();
    void topBarReceiveChipReflectsAggregateStatusAndJumpsToAttentionCard();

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
    QCOMPARE(tabs->count(), 4);
    QCOMPARE(tabs->tabText(0), QStringLiteral("Send"));
    QCOMPARE(tabs->tabText(1), QStringLiteral("+ New sender"));
    QCOMPARE(tabs->tabText(2), QStringLiteral("Receive"));
    QCOMPARE(tabs->tabText(3), QStringLiteral("Settings"));
    QVERIFY2(window.findChild<QWidget *>(QStringLiteral("mainScrollArea")) != nullptr,
             "the Send page lost its scroll area");
    QVERIFY2(window.findChild<ReceiveTab *>() != nullptr, "no ReceiveTab on the tab widget");
    QVERIFY2(window.findChild<versus::ui::SettingsTab *>() != nullptr,
             "no SettingsTab on the tab widget");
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
    QVERIFY(tab.card(3)->findChild<QWidget *>(QStringLiteral("receiveCard3SenderPacksSbs")) != nullptr);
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
        card.senderPacksSbs = true;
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
    QVERIFY2(loaded.senderPacksSbs, "the per-card SBS declaration must persist");
    QVERIFY(reopened.card(1)->isAutoStartEnabled());
    QCOMPARE(reopened.card(0)->settings().volume, 100);
    QVERIFY2(!reopened.card(0)->isAutoStartEnabled(), "a default card must not auto-start");
}

void TestReceiveUi::bufferUsesPerCardOverrideOrGlobal()
{
    ReceiveTab tab;
    tab.setCardCount(2);
    ReceiveCardSettings card;
    card.bufferMs = 90;
    tab.card(0)->applySettings(card);

    QCOMPARE(tab.effectiveBufferMs(0, 60), 90);
    QCOMPARE(tab.effectiveBufferMs(0, 120), 90);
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
    QCOMPARE(lift->value(), 0.25);
    auto *liftSlider = card->findChild<QSlider *>(QStringLiteral("receiveCard0AlphaLiftSlider"));
    QVERIFY(liftSlider != nullptr);
    QCOMPARE(liftSlider->value(), 25);
    // Buffer inherits Global at 0 and clamps at the spec ceiling.
    QCOMPARE(buffer->minimum(), 0);
    QCOMPARE(buffer->maximum(), 250);
    QCOMPARE(buffer->value(), 0);
    QCOMPARE(buffer->specialValueText(), QStringLiteral("Global"));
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
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Stopped, 10000);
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

void TestReceiveUi::roomOnlyLinkFailsWithoutAWorker()
{
    ReceiveTab tab;
    tab.setCardCount(1);
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    ReceiveCardSettings settings;
    settings.streamId = "https://vdo.ninja/?room=Studio%20A&password=sekrit";
    tab.card(0)->applySettings(settings);

    QVERIFY(!tab.activateCard(0));
    QCOMPARE(tab.card(0)->state(), ReceiveCardUiState::Failed);
    QVERIFY2(tab.card(0)->statusText().contains(QStringLiteral(
                 "has no view= stream id (room-only links are not supported in 0.3.0)")),
             qPrintable(tab.card(0)->statusText()));
    // The refusal names the link the operator typed, so the password in it must be masked.
    QVERIFY2(tab.card(0)->statusText().contains(QStringLiteral("***")),
             qPrintable(tab.card(0)->statusText()));
    QVERIFY2(!tab.card(0)->statusText().contains(QStringLiteral("sekrit")),
             qPrintable(tab.card(0)->statusText()));
    // Nothing was started, so the supervisor has no worker to reap.
    QVERIFY(!supervisor.workerRunning(0));
}
void TestReceiveUi::clickingTheCardButtonStartsAndStopsTheSupervisorCard()
{
    // Review 04#1: the buttons used to emit an outward signal nobody handled, so a click did nothing.
    ReceiveTab tab;
    tab.setCardCount(1);
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    tab.card(0)->applySettings(playableCard(QStringLiteral("probe")));

    auto *button = tab.card(0)->findChild<QPushButton *>(QStringLiteral("receiveCard0Activate"));
    QVERIFY(button != nullptr);
    QCOMPARE(button->text(), QStringLiteral("Activate"));

    QTest::mouseClick(button, Qt::LeftButton);
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Live, 8000);
    QCOMPARE(supervisor.state(0), versus::receiver::ReceiveCardState::Live);
    QCOMPARE(button->text(), QStringLiteral("Stop"));

    QTest::mouseClick(button, Qt::LeftButton);
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Stopped, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(0), versus::receiver::ReceiveCardState::Stopped, 8000);
}

void TestReceiveUi::stopWhileStartingDoesNotStartASecondWorker()
{
    // Review 04#3: the label said Stop for Starting while the click still emitted Activate, and the
    // supervisor's activate is a no-op for a card that is already starting - so Stop did nothing. This
    // slot clicks the real button and asserts the signal AND the supervisor, so it fails on that code.
    ReceiveTab tab;
    tab.setCardCount(1);
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    tab.card(0)->applySettings(playableCard(QStringLiteral("probe")));
    tab.activateCard(0);
    QCOMPARE(tab.card(0)->state(), ReceiveCardUiState::Starting);

    auto *button = tab.card(0)->findChild<QPushButton *>(QStringLiteral("receiveCard0Activate"));
    QVERIFY(button != nullptr);
    QCOMPARE(button->text(), QStringLiteral("Stop"));
    QVERIFY(ReceiveCard::isRunningState(ReceiveCardUiState::Starting));

    QSignalSpy stopSpy(tab.card(0), &ReceiveCard::stopRequested);
    QSignalSpy activateSpy(tab.card(0), &ReceiveCard::activateRequested);
    QTest::mouseClick(button, Qt::LeftButton);

    // The click asks for a stop, not another start. On the old code these two counts were reversed.
    QCOMPARE(activateSpy.count(), 0);
    QCOMPARE(stopSpy.count(), 1);

    // And the request reaches the supervisor: the card leaves Starting and the worker goes away.
    QCOMPARE(supervisor.restartCount(0), 0);
    QCOMPARE(supervisor.receiveDiagnostics().size(), std::size_t{1});
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(0), versus::receiver::ReceiveCardState::Stopped, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(0), 15000);
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Stopped, 15000);
    QCOMPARE(button->text(), QStringLiteral("Activate"));
}

void TestReceiveUi::aNonZeroCardIndexDrivesItsOwnSupervisorSlot()
{
    // Review 04#2: rendering by supervisor slot meant activating card 2 updated card 0.
    ReceiveTab tab;
    tab.setCardCount(3);
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    tab.card(0)->applySettings(playableCard(QStringLiteral("first")));
    tab.card(1)->applySettings(playableCard(QStringLiteral("second")));
    tab.card(2)->applySettings(playableCard(QStringLiteral("third")));

    QVERIFY(tab.activateCard(2));
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(2)->state(), ReceiveCardUiState::Live, 8000);
    // The two cards that were never activated must stay at rest, and the active one owns its slot.
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Stopped, 10000);
    QCOMPARE(tab.card(1)->state(), ReceiveCardUiState::Stopped);
    const nlohmann::json cards = supervisor.receiveDiagnostics();
    QCOMPARE(cards.size(), std::size_t{3});
    QCOMPARE(cards.at(2)["card"].get<int>(), 2);
    QCOMPARE(cards.at(2)["state"].get<std::string>(), std::string("live"));
    QCOMPARE(cards.at(0)["state"].get<std::string>(), std::string("stopped"));
    QCOMPARE(cards.at(1)["state"].get<std::string>(), std::string("stopped"));
    tab.deactivateAll();
}

void TestReceiveUi::anEditedLinkIsReparsedOnReactivation()
{
    // Review 04#2: the config was captured once, so an edited link was ignored on the next Activate.
    ReceiveTab tab;
    tab.setCardCount(1);
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    tab.card(0)->applySettings(playableCard(QStringLiteral("first")));

    QVERIFY(tab.activateCard(0));
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Live, 8000);
    auto *url = tab.card(0)->findChild<QLineEdit *>(QStringLiteral("receiveCard0Url"));
    QVERIFY(url != nullptr);
    QVERIFY2(supervisor.receiveDiagnostics().at(0)["url"].get<std::string>().find("first") !=
                 std::string::npos,
             supervisor.receiveDiagnostics().at(0)["url"].get<std::string>().c_str());

    tab.deactivateCard(0);
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(0), 10000);
    url->setText(QStringLiteral("https://vdo.ninja/?view=second"));
    QVERIFY(tab.activateCard(0));
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Live, 8000);
    // The worker was started from the link the card holds now, not the one it held first.
    bool foundSecond = false;
    for (const auto &entry : supervisor.receiveDiagnostics()) {
        if (entry["state"].get<std::string>() == "live" &&
            entry["url"].get<std::string>().find("second") != std::string::npos) {
            foundSecond = true;
        }
    }
    QVERIFY2(foundSecond, supervisor.receiveDiagnostics().dump().c_str());
    tab.deactivateAll();
}
void TestReceiveUi::derivedLabelUsesTheParserNotSubstrings()
{
    // Review 04#19: substring matching on "view=" read "preview=1" as a stream named "1", and missed
    // streamid=, v=, pull= and room= entirely. The card now asks the same parser the app trusts.
    ReceiveTab tab;
    tab.setCardCount(1);
    auto *card = tab.card(0);
    QVERIFY(card != nullptr);
    auto *url = card->findChild<QLineEdit *>(QStringLiteral("receiveCard0Url"));
    auto *name = card->findChild<QLabel *>(QStringLiteral("receiveCard0Name"));
    QVERIFY(url != nullptr);

    url->setText(QStringLiteral("https://vdo.ninja/?preview=1"));
    QCOMPARE(card->derivedLabel(), QStringLiteral("Stream 1"));

    url->setText(QStringLiteral("https://vdo.ninja/?streamid=abc123"));
    QCOMPARE(card->derivedLabel(), QStringLiteral("abc123"));

    url->setText(QStringLiteral("https://vdo.ninja/?v=xyz789"));
    QCOMPARE(card->derivedLabel(), QStringLiteral("xyz789"));

    url->setText(QStringLiteral("https://vdo.ninja/?pull=guest42"));
    QCOMPARE(card->derivedLabel(), QStringLiteral("guest42"));

    url->setText(QStringLiteral("https://vdo.ninja/?room=Studio%20A"));
    // The parser maps a space to an underscore in a room name; the label shows what the parser says.
    QCOMPARE(card->derivedLabel(), QStringLiteral("Studio_A"));

    Q_UNUSED(name);
}

void TestReceiveUi::autoLabelFollowsTheLinkUntilTheUserTypesOne()
{
    ReceiveTab tab;
    tab.setCardCount(1);
    ReceiveCard *card = tab.card(0);
    QVERIFY(card != nullptr);
    auto *url = card->findChild<QLineEdit *>(QStringLiteral("receiveCard0Url"));
    auto *label = card->findChild<QLineEdit *>(QStringLiteral("receiveCard0Label"));
    QVERIFY(url != nullptr);
    QVERIFY(label != nullptr);
    QVERIFY2(label->text().isEmpty(), "a fresh card must not invent a label");

    // Typing the link fills the advanced label with what the URL says.
    QTest::keyClicks(url, QStringLiteral("https://vdo.ninja/?view=guest7&password=x"));
    QCOMPARE(label->text(), QStringLiteral("guest7"));
    QCOMPARE(card->settings().label, std::string("guest7"));

    // A later link edit keeps following the URL while the value is still the card's own.
    url->clear();
    QTest::keyClicks(url, QStringLiteral("https://vdo.ninja/?view=guest8"));
    QCOMPARE(label->text(), QStringLiteral("guest8"));

    // A typed label is the user's: the next link edit must not overwrite it.
    label->setText(QStringLiteral("Front camera"));
    url->clear();
    QTest::keyClicks(url, QStringLiteral("https://vdo.ninja/?view=guest9"));
    QCOMPARE(label->text(), QStringLiteral("Front camera"));
    QCOMPARE(card->derivedLabel(), QStringLiteral("Front camera"));
}

void TestReceiveUi::cardHeaderControlsAndDividersFollowTheLayout()
{
    ReceiveTab tab;
    tab.setCardCount(2);
    ReceiveCard *first = tab.card(0);
    ReceiveCard *second = tab.card(1);
    QVERIFY(first != nullptr);
    QVERIFY(second != nullptr);

    // The rule lives between cards, not above the first one.
    QVERIFY(first->findChild<QFrame *>(QStringLiteral("receiveCard0Divider")) == nullptr);
    QVERIFY(second->findChild<QFrame *>(QStringLiteral("receiveCard1Divider")) != nullptr);

    // Mute is a checkable button on the card header (not a checkbox inside Advanced).
    auto *mute = first->findChild<QPushButton *>(QStringLiteral("receiveCard0Mute"));
    QVERIFY(mute != nullptr);
    QVERIFY(mute->isCheckable());
    QVERIFY(!first->settings().mute);
    QTest::mouseClick(mute, Qt::LeftButton);
    QVERIFY(first->settings().mute);

    // Volume is a slider with its numeric value beside it.
    auto *volume = first->findChild<QSlider *>(QStringLiteral("receiveCard0Volume"));
    auto *value = first->findChild<QLabel *>(QStringLiteral("receiveCard0VolumeValue"));
    QVERIFY(volume != nullptr);
    QVERIFY(value != nullptr);
    volume->setValue(42);
    QCOMPARE(first->settings().volume, 42);
    QCOMPARE(value->text(), QStringLiteral("42"));

    // Status colours follow the send-side palette.
    auto *status = first->findChild<QLabel *>(QStringLiteral("receiveCard0Status"));
    QVERIFY(status != nullptr);
    first->setState(ReceiveCardUiState::Live);
    QVERIFY2(status->styleSheet().contains(QStringLiteral("#00c2ff")),
             qPrintable(status->styleSheet()));
    first->setState(ReceiveCardUiState::Failed);
    QVERIFY2(status->styleSheet().contains(QStringLiteral("#ff4d5a")),
             qPrintable(status->styleSheet()));
}

void TestReceiveUi::alphaSlidersAndSpinBoxesStayInSync()
{
    ReceiveTab tab;
    tab.setCardCount(1);
    ReceiveCard *card = tab.card(0);
    QVERIFY(card != nullptr);
    auto *gainSlider = card->findChild<QSlider *>(QStringLiteral("receiveCard0AlphaGainSlider"));
    auto *gainSpin = card->findChild<QDoubleSpinBox *>(QStringLiteral("receiveCard0AlphaGain"));
    auto *liftSlider = card->findChild<QSlider *>(QStringLiteral("receiveCard0AlphaLiftSlider"));
    auto *liftSpin = card->findChild<QDoubleSpinBox *>(QStringLiteral("receiveCard0AlphaLift"));
    QVERIFY(gainSlider != nullptr);
    QVERIFY(gainSpin != nullptr);
    QVERIFY(liftSlider != nullptr);
    QVERIFY(liftSpin != nullptr);

    gainSlider->setValue(150);
    QCOMPARE(gainSpin->value(), 1.50);
    QCOMPARE(card->settings().alphaGain, 1.50);

    gainSpin->setValue(2.25);
    QCOMPARE(gainSlider->value(), 225);

    liftSlider->setValue(-40);
    QCOMPARE(liftSpin->value(), -0.40);
    QCOMPARE(card->settings().alphaLift, -0.40);

    liftSpin->setValue(0.25);
    QCOMPARE(liftSlider->value(), 25);

    // Split point keeps the documented fraction (0.500 = centred) and two synced views.
    auto *splitSlider = card->findChild<QSlider *>(QStringLiteral("receiveCard0SplitPointSlider"));
    auto *splitSpin = card->findChild<QDoubleSpinBox *>(QStringLiteral("receiveCard0SplitPoint"));
    QVERIFY(splitSlider != nullptr);
    QVERIFY(splitSpin != nullptr);
    splitSlider->setValue(450);
    QCOMPARE(splitSpin->value(), 0.450);
    splitSpin->setValue(0.525);
    QCOMPARE(splitSlider->value(), 525);
    QCOMPARE(card->settings().splitFraction, 0.525);
}

void TestReceiveUi::hiddenCardsAreStoppedAndUnreachable()
{
    // Review 04#14: reducing the count hid a card whose worker kept publishing, and card(index) still
    // handed the hidden card out.
    ReceiveTab tab;
    tab.setCardCount(2);
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    tab.card(1)->applySettings(playableCard(QStringLiteral("probe-b")));
    QVERIFY(tab.activateCard(1));
    // UI card 1 owns supervisor slot 1, so the worker to watch is slot 1.
    QTRY_VERIFY_WITH_TIMEOUT(supervisor.workerRunning(1), 15000);

    QVERIFY(tab.card(1) != nullptr);
    tab.setCardCount(1);
    QVERIFY2(tab.card(1) == nullptr, "a hidden card must not be handed out");
    QVERIFY(tab.card(0) != nullptr);
    // The worker behind the hidden card is gone: hiding is not stopping.
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(1), 15000);
}

void TestReceiveUi::loweringCardCountResetsAHiddenLiveCard()
{
    // Lowering the count below a live card must still deliver the supervisor's Stopped transition
    // to the card being hidden, or re-showing it presents a stuck "Live" card with disabled inputs.
    ReceiveTab tab;
    tab.setCardCount(2);
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    tab.card(1)->applySettings(playableCard(QStringLiteral("hidden-live")));
    QVERIFY(tab.activateCard(1));
    QTRY_VERIFY_WITH_TIMEOUT(supervisor.workerRunning(1), 15000);
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(1)->state(), ReceiveCardUiState::Live, 8000);

    // Keep the widget alive across hiding: card(1) stops handing it out once hidden.
    ReceiveCard *hidden = tab.card(1);
    tab.setCardCount(1);
    QTRY_COMPARE_WITH_TIMEOUT(hidden->state(), ReceiveCardUiState::Stopped, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(1), 15000);

    // Re-showing the card must present the stopped state with editable identity inputs.
    tab.setCardCount(2);
    QVERIFY(tab.card(1) == hidden);
    QCOMPARE(tab.card(1)->state(), ReceiveCardUiState::Stopped);
    auto *urlEdit = hidden->findChild<QLineEdit *>(QStringLiteral("receiveCard1Url"));
    QVERIFY(urlEdit != nullptr);
    QVERIFY2(urlEdit->isEnabled(), "a re-shown hidden card kept its live inputs disabled");
    QVERIFY2(!ReceiveCard::isRunningState(tab.card(1)->state()),
             "a re-shown hidden card stayed in a running state");
}

void TestReceiveUi::statsLabelCarriesTheWorkerNumbers()
{
    // Review 04#20: the statistics label stayed "No stream statistics yet" for ever because only the
    // status line was written.
    ReceiveTab tab;
    tab.setCardCount(1);
    auto *card = tab.card(0);
    QVERIFY(card != nullptr);
    auto *stats = card->findChild<QLabel *>(QStringLiteral("receiveCard0Stats"));
    QVERIFY(stats != nullptr);
    QCOMPARE(stats->text(), QStringLiteral("No stream statistics yet"));

    card->setSupervisorDetails(2, 59.9, 12000);
    QVERIFY2(stats->text().contains(QStringLiteral("59.9 fps")), qPrintable(stats->text()));
    QVERIFY2(stats->text().contains(QStringLiteral("12000 kbps")), qPrintable(stats->text()));
    QVERIFY2(stats->text().contains(QStringLiteral("restarts: 2")), qPrintable(stats->text()));
}

void TestReceiveUi::globalBufferAppliesUntilPerCardOverride()
{
    // Review 04#13: activation passed settings.bufferMs straight through, so a page-level default had
    // nowhere to live. A nonzero per-card override, otherwise the global value, must reach the worker,
    // and the control must not write
    // QSettings on its own - the window decides whether this run persists, which is what keeps
    // --temporary-settings from touching a saved buffer.
    ReceiveTab tab;
    auto *control = tab.findChild<QSpinBox *>(QStringLiteral("receiveGlobalBuffer"));
    QVERIFY2(control != nullptr, "the page must expose one global buffer control");
    QCOMPARE(control->maximum(), versus::receiver::ReceiveSettings::kMaxBufferMs);

    const int storedBefore = versus::receiver::ReceiveSettings().globalBufferMs();
    tab.setGlobalBufferMs(90);
    QCOMPARE(tab.globalBufferMs(), 90);
    QCOMPARE(versus::receiver::ReceiveSettings().globalBufferMs(), storedBefore);
    tab.setGlobalBufferMs(9999);
    QCOMPARE(tab.globalBufferMs(), versus::receiver::ReceiveSettings::kMaxBufferMs);

    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    tab.setCardCount(1);
    versus::receiver::ReceiveCardSettings settings = playableCard(QStringLiteral("buf-a"));
    settings.bufferMs = 0;  // Global
    tab.card(0)->applySettings(settings);

    // Card set to Global (0) tracks globalBufferMs = 250.
    tab.setGlobalBufferMs(250);
    QVERIFY(tab.activateCard(0));
    QTRY_VERIFY_WITH_TIMEOUT(supervisor.lastStats(0).has_value(), 15000);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.lastStats(0)->bufferMs, 250, 15000);

    // Editing per-card buffer live overrides Global downward (250 -> 40) immediately.
    auto *cardBufferSpin = tab.card(0)->findChild<QSpinBox *>(QStringLiteral("receiveCard0BufferMs"));
    QVERIFY(cardBufferSpin != nullptr);
    cardBufferSpin->setValue(40);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.lastStats(0)->bufferMs, 40, 15000);

    // Returning per-card buffer to Global (0) reverts to Global (250) immediately.
    cardBufferSpin->setValue(0);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.lastStats(0)->bufferMs, 250, 15000);

    // Lowering Global while card is Global (0) pushes 40 to the worker.
    tab.setGlobalBufferMs(40);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.lastStats(0)->bufferMs, 40, 15000);

    // Editing per-card buffer live overrides Global upward (40 -> 180) and stays independent of
    // subsequent Global changes (180 stays 180 when Global moves to 210).
    cardBufferSpin->setValue(180);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.lastStats(0)->bufferMs, 180, 15000);
    tab.setGlobalBufferMs(210);
    QCoreApplication::processEvents();
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.lastStats(0)->bufferMs, 180, 15000);
    tab.deactivateAll();

    // Persistence round-trip: saveToSettings -> loadFromSettings restores globalBufferMs,
    // and clear() + loadFromSettings resets it back to 0.
    versus::receiver::ReceiveSettings saved;
    tab.setGlobalBufferMs(135);
    tab.saveToSettings(&saved);
    ReceiveTab reloaded;
    reloaded.loadFromSettings(saved);
    QCOMPARE(reloaded.globalBufferMs(), 135);
    saved.clear();
    reloaded.loadFromSettings(saved);
    QCOMPARE(reloaded.globalBufferMs(), versus::receiver::ReceiveSettings::kDefaultGlobalBufferMs);
}

void TestReceiveUi::liveCardIdentityFieldsAreReadOnly()
{
    ReceiveTab tab;
    tab.setCardCount(1);
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(),
                                                    {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    tab.card(0)->applySettings(playableCard(QStringLiteral("identity-a")));

    QVERIFY(tab.activateCard(0));
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Live, 8000);
    auto *url = tab.card(0)->findChild<QLineEdit *>(QStringLiteral("receiveCard0Url"));
    auto *label = tab.card(0)->findChild<QLineEdit *>(QStringLiteral("receiveCard0Label"));
    auto *spout = tab.card(0)->findChild<QLineEdit *>(QStringLiteral("receiveCard0SpoutName"));
    QVERIFY(url && label && spout);
    QVERIFY2(!url->isEnabled(), "a live link cannot be changed without restarting the worker");
    QVERIFY2(!label->isEnabled(), "a live label cannot silently diverge from the worker");
    QVERIFY2(!spout->isEnabled(), "a live Spout name cannot silently diverge from the worker");

    tab.deactivateCard(0);
    QTRY_COMPARE_WITH_TIMEOUT(tab.card(0)->state(), ReceiveCardUiState::Stopped, 10000);
    QVERIFY(url->isEnabled());
    QVERIFY(label->isEnabled());
    QVERIFY(spout->isEnabled());
}

void TestReceiveUi::receiveControlsHaveAccessibleNames()
{
    ReceiveTab tab;
    tab.setCardCount(1);
    ReceiveCard *card = tab.card(0);
    QVERIFY(card != nullptr);

    auto *url = card->findChild<QLineEdit *>(QStringLiteral("receiveCard0Url"));
    auto *label = card->findChild<QLineEdit *>(QStringLiteral("receiveCard0Label"));
    auto *activate = card->findChild<QPushButton *>(QStringLiteral("receiveCard0Activate"));
    QVERIFY(url && label && activate);
    QCOMPARE(url->accessibleName(), QStringLiteral("Receive card 1 VDO.Ninja link"));
    QCOMPARE(label->accessibleName(), QStringLiteral("Receive card 1 label"));
    QCOMPARE(activate->accessibleName(), QStringLiteral("Activate receive card 1"));

    auto *count = tab.findChild<QSpinBox *>(QStringLiteral("receiveCardCount"));
    auto *globalBuffer = tab.findChild<QSpinBox *>(QStringLiteral("receiveGlobalBuffer"));
    QVERIFY(count && globalBuffer);
    QCOMPARE(count->accessibleName(), QStringLiteral("Receive card count"));
    QCOMPARE(globalBuffer->accessibleName(), QStringLiteral("Global receive buffer"));

    // Every interactive control this card creates must at least expose a non-empty name; otherwise
    // a screen reader announces a row of indistinguishable edits/sliders/spins.
    const QList<QWidget *> children = card->findChildren<QWidget *>();
    for (QWidget *child : children) {
        if (!child->objectName().startsWith(QStringLiteral("receiveCard0"))) {
            continue;
        }
        const bool interactive =
            qobject_cast<QLineEdit *>(child) != nullptr ||
            qobject_cast<QComboBox *>(child) != nullptr ||
            qobject_cast<QSpinBox *>(child) != nullptr ||
            qobject_cast<QDoubleSpinBox *>(child) != nullptr ||
            qobject_cast<QSlider *>(child) != nullptr ||
            qobject_cast<QPushButton *>(child) != nullptr ||
            qobject_cast<QCheckBox *>(child) != nullptr;
        if (interactive) {
            QVERIFY2(!child->accessibleName().isEmpty(),
                     qPrintable(QStringLiteral("missing accessibleName on ") + child->objectName()));
        }
    }
}

void TestReceiveUi::unpackControlsReachTheSupervisorConfig()
{
    // Review 04#20, the UI end: the card stored split/limited-range/gain/lift and the supervisor never
    // heard of them. Activating a card must carry the four values into its config, and moving a control
    // on a live card must reach the running worker through applyUnpack - no restart.
    ReceiveTab tab;
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(), {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    tab.setCardCount(1);

    versus::receiver::ReceiveCardSettings settings = playableCard(QStringLiteral("unpack-a"));
    settings.splitFraction = 0.55;
    settings.limitedRange = false;
    settings.alphaGain = 1.5;
    settings.alphaLift = 0.2;
    tab.card(0)->applySettings(settings);
    QVERIFY(tab.activateCard(0));
    QTRY_VERIFY_WITH_TIMEOUT(supervisor.workerRunning(0), 15000);

    const versus::receiver::ReceiveCardConfig config = supervisor.cardConfig(0);
    QCOMPARE(config.splitFraction, 0.55);
    QCOMPARE(config.limitedRange, false);
    QCOMPARE(config.alphaGain, 1.5);
    QCOMPARE(config.alphaLift, 0.2);

    // Live edit through the real control: the spinbox emits settingsEdited, which is the path the tab
    // uses to push settings to a running worker.
    auto *split = tab.card(0)->findChild<QDoubleSpinBox *>(QStringLiteral("receiveCard0SplitPoint"));
    auto *gain = tab.card(0)->findChild<QDoubleSpinBox *>(QStringLiteral("receiveCard0AlphaGain"));
    QVERIFY2(split != nullptr, "the split control must exist");
    QVERIFY2(gain != nullptr, "the gain control must exist");
    split->setValue(0.45);
    gain->setValue(2.0);
    QCoreApplication::processEvents();

    const versus::receiver::ReceiveCardConfig live = supervisor.cardConfig(0);
    QCOMPARE(live.splitFraction, 0.45);
    QCOMPARE(live.alphaGain, 2.0);
    tab.deactivateAll();
}

void TestReceiveUi::senderPacksSbsOptionIsExplicitAndReachesTheSupervisor()
{
    // The shipped 0.2.82 publisher packs SBS 2W x H but never sends the packed-sbs-v1 announcement,
    // so the only honest signal is the operator's per-card declaration. It must default off, explain
    // itself, persist, and reach the supervisor config that the worker's Start command is built from.
    ReceiveTab tab;
    ReceiveCard *card = tab.card(0);
    QVERIFY(card != nullptr);
    auto *toggle = card->findChild<QCheckBox *>(QStringLiteral("receiveCard0SenderPacksSbs"));
    QVERIFY2(toggle != nullptr, "the Advanced area must expose the SBS declaration");
    QVERIFY2(!toggle->isChecked(), "an unannounced 2W x H stream must not be unpacked by default");
    const QString tooltip = toggle->toolTip();
    QVERIFY2(tooltip.contains(QStringLiteral("2W x H")), qPrintable(tooltip));
    QVERIFY2(tooltip.contains(QStringLiteral("0.2.82")), qPrintable(tooltip));
    QVERIFY2(tooltip.contains(QStringLiteral("packed-sbs-v1")), qPrintable(tooltip));
    // The worker applies packedAlpha in openVideoPath, so a live session cannot change layout: the
    // operator has to be told the toggle takes effect on the next Start.
    QVERIFY2(tooltip.contains(QStringLiteral("next Start")), qPrintable(tooltip));

    QSignalSpy spy(card, &ReceiveCard::settingsEdited);
    toggle->setChecked(true);
    QCOMPARE(spy.count(), 1);
    QVERIFY(card->settings().senderPacksSbs);

    // Activation carries the declaration into the supervisor's stored config, which it reads when it
    // builds the worker's Start command.
    versus::receiver::ReceiverSupervisor supervisor(fakeWorkerPath(),
                                                    {QStringLiteral("--mode=live")});
    tab.setSupervisorForTesting(&supervisor);
    tab.setCardCount(1);
    versus::receiver::ReceiveCardSettings settings = playableCard(QStringLiteral("packed-a"));
    settings.senderPacksSbs = false;
    tab.card(0)->applySettings(settings);
    QVERIFY(tab.activateCard(0));
    QTRY_VERIFY_WITH_TIMEOUT(supervisor.workerRunning(0), 15000);
    QVERIFY(!supervisor.cardConfig(0).senderPacksSbs);

    // A live toggle cannot change the running session's layout, but it must reach the supervisor's
    // stored config so a worker restart rebuilds Start with the declaration rather than opaque.
    toggle->setChecked(true);
    QCoreApplication::processEvents();
    QVERIFY2(supervisor.cardConfig(0).senderPacksSbs,
             "the declaration must be pushed to the running card");

    // An edit made while the card is stopped must reach the config on the next activation.
    tab.deactivateAll();
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(0), versus::receiver::ReceiveCardState::Stopped,
                              15000);
    versus::receiver::ReceiveCardSettings rearmed = tab.card(0)->settings();
    rearmed.senderPacksSbs = false;
    tab.card(0)->applySettings(rearmed);
    QVERIFY(tab.activateCard(0));
    QTRY_VERIFY_WITH_TIMEOUT(supervisor.workerRunning(0), 15000);
    QVERIFY2(!supervisor.cardConfig(0).senderPacksSbs,
             "a stopped-card edit must be pushed before Start is built");
    tab.deactivateAll();
}

void TestReceiveUi::loadingSettingsDoesNotEmitSettingsEdited()
{
    // Review 04#21: applySettings() fills fourteen widgets; without blocking their signals each one
    // emitted settingsEdited(), so loading a stored card also saved a half-loaded one back over it.
    ReceiveTab tab;
    ReceiveCard *card = tab.card(0);
    QSignalSpy spy(card, &ReceiveCard::settingsEdited);
    ReceiveCardSettings settings;
    settings.streamId = "loaded";
    settings.label = "loaded label";
    settings.volume = 42;
    settings.autoStart = true;
    card->applySettings(settings);
    QCOMPARE(spy.count(), 0);
    QCOMPARE(card->settings().streamId, std::string("loaded"));
}

void TestReceiveUi::receiveFieldsIgnoreScrollWheelExceptVolumeAndGlobalBuffer()
{
    ReceiveTab tab;
    tab.setCardCount(1);
    ReceiveCard *card = tab.card(0);
    QVERIFY(card != nullptr);

    auto *countSpin = tab.findChild<QSpinBox *>(QStringLiteral("receiveCardCount"));
    auto *globalBufferSpin = tab.findChild<QSpinBox *>(QStringLiteral("receiveGlobalBuffer"));
    auto *volumeSlider = card->findChild<QSlider *>(QStringLiteral("receiveCard0Volume"));
    auto *audioDevice = card->findChild<QComboBox *>(QStringLiteral("receiveCard0AudioDevice"));
    auto *cardBuffer = card->findChild<QSpinBox *>(QStringLiteral("receiveCard0BufferMs"));
    auto *gainSlider = card->findChild<QSlider *>(QStringLiteral("receiveCard0AlphaGainSlider"));
    auto *gainSpin = card->findChild<QDoubleSpinBox *>(QStringLiteral("receiveCard0AlphaGain"));
    auto *liftSlider = card->findChild<QSlider *>(QStringLiteral("receiveCard0AlphaLiftSlider"));
    auto *liftSpin = card->findChild<QDoubleSpinBox *>(QStringLiteral("receiveCard0AlphaLift"));
    auto *splitSlider = card->findChild<QSlider *>(QStringLiteral("receiveCard0SplitPointSlider"));
    auto *splitSpin = card->findChild<QDoubleSpinBox *>(QStringLiteral("receiveCard0SplitPoint"));

    QVERIFY(countSpin && globalBufferSpin && volumeSlider && audioDevice && cardBuffer &&
            gainSlider && gainSpin && liftSlider && liftSpin && splitSlider && splitSpin);

    audioDevice->addItem(QStringLiteral("Headphones"), QStringLiteral("dev-1"));
    volumeSlider->setValue(50);

    auto sendWheelUp = [](QWidget *target) {
        QWheelEvent wheel(QPointF(5.0, 5.0), QPointF(5.0, 5.0), QPoint(0, 0), QPoint(0, 120),
                          Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(target, &wheel);
    };

    // Immune fields must stay unchanged even when hovered/focused and scrolled.
    const int beforeCount = countSpin->value();
    const int beforeAudioIdx = audioDevice->currentIndex();
    const int beforeBuffer = cardBuffer->value();
    const int beforeGainSlider = gainSlider->value();
    const double beforeGainSpin = gainSpin->value();
    const int beforeLiftSlider = liftSlider->value();
    const double beforeLiftSpin = liftSpin->value();
    const int beforeSplitSlider = splitSlider->value();
    const double beforeSplitSpin = splitSpin->value();

    sendWheelUp(countSpin);
    sendWheelUp(audioDevice);
    sendWheelUp(cardBuffer);
    sendWheelUp(gainSlider);
    sendWheelUp(gainSpin);
    sendWheelUp(liftSlider);
    sendWheelUp(liftSpin);
    sendWheelUp(splitSlider);
    sendWheelUp(splitSpin);

    QCOMPARE(countSpin->value(), beforeCount);
    QCOMPARE(audioDevice->currentIndex(), beforeAudioIdx);
    QCOMPARE(cardBuffer->value(), beforeBuffer);
    QCOMPARE(gainSlider->value(), beforeGainSlider);
    QCOMPARE(gainSpin->value(), beforeGainSpin);
    QCOMPARE(liftSlider->value(), beforeLiftSlider);
    QCOMPARE(liftSpin->value(), beforeLiftSpin);
    QCOMPARE(splitSlider->value(), beforeSplitSlider);
    QCOMPARE(splitSpin->value(), beforeSplitSpin);

    // Volume and global buffer keep normal scrollwheel adjustment.
    const int beforeGlobalBuffer = globalBufferSpin->value();
    sendWheelUp(globalBufferSpin);
    QVERIFY(globalBufferSpin->value() > beforeGlobalBuffer);

    const int beforeVolume = volumeSlider->value();
    sendWheelUp(volumeSlider);
    QVERIFY(volumeSlider->value() > beforeVolume);
}

void TestReceiveUi::lowBufferForRttWarnsAndClearsOnOverride()
{
    QCOMPARE(ReceiveCard::recommendedBufferMsForRtt(60, 0), 0);
    QCOMPARE(ReceiveCard::recommendedBufferMsForRtt(219, 0), 240);
    QCOMPARE(ReceiveCard::recommendedBufferMsForRtt(280, 0), 250);
    QCOMPARE(ReceiveCard::recommendedBufferMsForRtt(280, 250), 0);
    QCOMPARE(ReceiveCard::recommendedBufferMsForRtt(219, 230), 0);

    ReceiveTab tab;
    tab.setCardCount(1);
    ReceiveCard *card = tab.card(0);
    QVERIFY(card != nullptr);
    auto *statusLabel = card->findChild<QLabel *>(QStringLiteral("receiveCard0Status"));
    auto *statsLabel = card->findChild<QLabel *>(QStringLiteral("receiveCard0Stats"));
    QVERIFY(statusLabel != nullptr);
    QVERIFY(statsLabel != nullptr);

    card->setState(ReceiveCardUiState::Live, QStringLiteral("SpoutPut: Manila"));
    card->setSupervisorDetails(0, 30.0, 4500, 219);
    QVERIFY2(statsLabel->text().contains(QStringLiteral("219 ms RTT")), qPrintable(statsLabel->text()));

    card->setBufferRttWarning(219, 240);
    QVERIFY(card->hasBufferRttWarning());
    QVERIFY2(card->statusText().contains(QStringLiteral("High RTT (219 ms)")),
             qPrintable(card->statusText()));
    QVERIFY2(card->statusText().contains(QStringLiteral("240 ms")),
             qPrintable(card->statusText()));
    QVERIFY2(statusLabel->styleSheet().contains(QStringLiteral("#f0b84d")),
             qPrintable(statusLabel->styleSheet()));

    card->setBufferRttWarning(0, 0);
    QVERIFY(!card->hasBufferRttWarning());
    QVERIFY2(card->statusText().contains(QStringLiteral("Live: SpoutPut: Manila")),
             qPrintable(card->statusText()));
    QVERIFY2(!statusLabel->styleSheet().contains(QStringLiteral("#f0b84d")),
             qPrintable(statusLabel->styleSheet()));

    card->setBufferRttWarning(219, 240);
    QVERIFY(card->hasBufferRttWarning());
    card->setState(ReceiveCardUiState::Stopped, QString());
    QVERIFY(!card->hasBufferRttWarning());
}

void TestReceiveUi::topBarReceiveChipReflectsAggregateStatusAndJumpsToAttentionCard()
{
    MainWindow window(nullptr);
    auto *tabs = window.findChild<QTabWidget *>(QStringLiteral("mainTabs"));
    auto *receiveTab = window.findChild<ReceiveTab *>();
    auto *chip = window.findChild<QPushButton *>(QStringLiteral("receiveStatusChip"));
    QVERIFY(tabs != nullptr);
    QVERIFY(receiveTab != nullptr);
    QVERIFY(chip != nullptr);

    QCOMPARE(chip->text(), QStringLiteral("Receive: Idle"));

    receiveTab->setCardCount(3);
    for (int i = 0; i < 3; ++i) {
        receiveTab->card(i)->setState(ReceiveCardUiState::Live, QStringLiteral("Stream %1").arg(i));
    }
    QCOMPARE(chip->text(), QStringLiteral("Receive: 3 LIVE"));
    QVERIFY2(chip->styleSheet().contains(QStringLiteral("#00c2ff")),
             qPrintable(chip->styleSheet()));
    QCOMPARE(receiveTab->focusAttentionCard(), -1);

    receiveTab->card(2)->setBufferRttWarning(219, 240);
    QCOMPARE(chip->text(), QStringLiteral("Receive: 3 LIVE \u00b7 1 WARN"));
    QVERIFY2(chip->styleSheet().contains(QStringLiteral("#f0b84d")),
             qPrintable(chip->styleSheet()));
    QCOMPARE(receiveTab->statusSummary().firstAttentionCard, 2);

    tabs->setCurrentIndex(0);
    QVERIFY(tabs->currentWidget() != receiveTab);
    chip->click();
    QCOMPARE(tabs->currentWidget(), receiveTab);
    QCOMPARE(receiveTab->focusAttentionCard(), 2);

    receiveTab->card(1)->setState(ReceiveCardUiState::Failed, QStringLiteral("timeout"));
    QCOMPARE(chip->text(), QStringLiteral("Receive: 2 LIVE \u00b7 1 WARN \u00b7 1 FAILED"));
    QVERIFY2(chip->styleSheet().contains(QStringLiteral("#ff4d5a")),
             qPrintable(chip->styleSheet()));
    QCOMPARE(receiveTab->statusSummary().firstAttentionCard, 1);

    for (int i = 0; i < 3; ++i) {
        receiveTab->card(i)->setState(ReceiveCardUiState::Stopped, QString());
    }
    QCOMPARE(chip->text(), QStringLiteral("Receive: Idle"));
}

QTEST_MAIN(TestReceiveUi)
#include "test_receive_ui.moc"

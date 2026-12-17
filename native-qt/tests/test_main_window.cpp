#include <QtTest/QtTest>
#include <QtTest/qtestwheel.h>
#include <QAccessible>
#include <QAction>
#include <QApplication>
#include <QTemporaryDir>
#include <QAbstractButton>
#include <QAbstractItemView>
#include <QPushButton>
#include <QLabel>
#include <QLineEdit>
#include <QComboBox>
#include <QSlider>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QTimer>
#include <QCheckBox>
#include <QMessageBox>
#include <QToolButton>
#include <QClipboard>
#include <QGuiApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QMenuBar>
#include <QPalette>
#include <QProgressBar>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSignalBlocker>
#include <QStringList>
#include <QStyle>
#include <QStyleHints>
#include <QSystemTrayIcon>

#include <algorithm>
#include <memory>

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/spdlog.h>

#include "versus/app/versus_app.h"
#include "versus/diagnostics/utf8_paths.h"
#include "versus/ui/collapsible_section.h"
#include "versus/receiver/receiver_supervisor.h"
#include "versus/ui/main_window.h"
#include "versus/ui/receive_card.h"
#include "versus/ui/receive_tab.h"
#include "versus/ui/preset_store.h"
#include "versus/ui/settings_tab.h"
#include "versus/receiver/receive_settings.h"
#include "versus/ui/send_tab.h"
#include "versus/ui/source_enumerator.h"

namespace presets = versus::ui::presets;
#include "versus/ui/window_list_widget.h"
#include "versus/ui/stats_panel.h"

namespace {

// Puts spdlog's default logger back when the slot leaves, including on a failed assertion: the
// capture installed by MainWindow's diagnostics toggle test must not leak into later slots.
struct LogCaptureScope {
    std::shared_ptr<spdlog::logger> previous;
    ~LogCaptureScope()
    {
        if (previous != nullptr) {
            spdlog::set_default_logger(previous);
        }
    }
};

}  // namespace

namespace versus::ui {

class MainWindowTestAccess {
  public:
    static versus::video::EncoderConfig buildEncoderConfigFromUi(
        const MainWindow &window,
        int width,
        int height,
        int fps,
        int bitrate) {
        return window.buildEncoderConfigFromUi(width, height, fps, bitrate);
    }

    static versus::app::StartOptions buildStartOptionsFromUi(
        const MainWindow &window) {
        return window.buildStartOptionsFromUi();
    }

    static versus::sender::SenderStartConfig buildStartConfigFromUi(
        const MainWindow &window) {
        auto *tab = window.primarySendTab();
        return tab ? tab->buildStartConfigFromUi() : versus::sender::SenderStartConfig{};
    }

    static void setConfigControlsEnabled(MainWindow &window, bool enabled) {
        window.setConfigControlsEnabled(enabled);
    }

    static void syncCodecUiState(MainWindow &window) {
        window.syncCodecUiState();
    }

    static ReceiveTab *receiveTab(MainWindow &window) { return window.receiveTab_; }
    static void stopReceiveWorkers(MainWindow &window) { window.stopReceiveWorkers(); }
    static void saveReceiveSettings(MainWindow &window) { window.saveReceiveSettings(); }
    static void setMinimizeToTrayOnClose(MainWindow &window, bool enabled)
    {
        window.minimizeToTrayOnClose_ = enabled;
    }
    static void setTrayUnavailableForTesting(MainWindow &window, bool unavailable)
    {
        window.forceTrayUnavailableForTesting_ = unavailable;
    }
    static void setSendTabPreviewTimerInterval(SendTab *tab, int intervalMs)
    {
        if (tab != nullptr && tab->previewTimer_ != nullptr) {
            tab->previewTimer_->setInterval(intervalMs);
        }
    }
    static bool resetPersistedSettingsToDefaults(MainWindow &window) {
        return window.resetPersistedSettingsToDefaults();
    }

    static QToolButton *advancedToggle(MainWindow &window) {
        return window.findChild<QToolButton *>(QStringLiteral("sectionToggleAdvanced"));
    }

    static QWidget *advancedPanel(MainWindow &window) {
        auto *tab = window.primarySendTab();
        return (tab && tab->advancedSection_) ? tab->advancedSection_->contentWidget() : nullptr;
    }

    static void applyQualityPreset(MainWindow &window, int slot) {
        window.applyQualityPreset(slot);
    }

    static void refreshShareLinkState(MainWindow &window) { window.updateShareLinkState(); }

    static bool micFeedsPrimarySource(const QString &mode, bool includeMic) {
        return MainWindow::micFeedsPrimarySource(mode, includeMic);
    }

    static int chooseSaveSlot(MainWindow &window, presets::StoreKind kind) {
        return window.chooseSaveSlot(kind);
    }

    static void saveQualityPresetAs(MainWindow &window, int slot, const QString &name) {
        window.saveQualityPresetAs(slot, name);
    }

    static void resetQualityToPreset(MainWindow &window) {
        window.resetQualityToPreset();
    }

    static QString goingLiveText(MainWindow &window) {
        auto *tab = window.primarySendTab();
        return (tab && tab->goingLiveAsLabel_) ? tab->goingLiveAsLabel_->text() : QString();
    }

    static void expandAllSections(MainWindow &window) {
        for (const auto &name : {QStringLiteral("sectionToggleRoom"), QStringLiteral("sectionToggleAudio"),
                                 QStringLiteral("sectionToggleEncoding"),
                                 QStringLiteral("sectionToggleAdvanced")}) {
            if (auto *toggle = window.findChild<QToolButton *>(name)) toggle->setChecked(true);
        }
    }

    static QComboBox *alphaPackingSelect(MainWindow &window) {
        auto *tab = window.primarySendTab();
        return tab ? tab->alphaPackingSelect_ : nullptr;
    }

    static QCheckBox *packedBitrateAutoScaleCheck(MainWindow &window) {
        auto *tab = window.primarySendTab();
        return tab ? tab->packedBitrateAutoScaleCheck_ : nullptr;
    }

    static int selectedBitrateKbps(const MainWindow &window) {
        return window.selectedBitrateKbps();
    }

    static void updateHealth(
        MainWindow &window,
        const versus::app::ConnectionHealth &health) {
        window.updateOperatorHealthUi(health);
    }

    static void setLive(MainWindow &window, bool live) {
        if (auto *tab = window.primarySendTab()) {
            tab->isLive_ = live;
        }
        window.refreshMuteButtons();
        window.refreshLiveTweaks();
    }

    static void applyLiveBitrate(MainWindow &window, int kbps) {
        window.applyLiveBitrate(kbps);
    }

    static void resetToDefaults(MainWindow &window) { window.onResetToDefaults(); }

    static void selectOutputProtocol(MainWindow &window, const QString &protocol)
    {
        auto *tab = window.primarySendTab();
        if (tab == nullptr || tab->outputSelect_ == nullptr) {
            return;
        }
        const int index = tab->outputSelect_->findData(protocol);
        if (index >= 0) {
            tab->outputSelect_->setCurrentIndex(index);
        }
    }

    static bool resolutionPresetEnabled(const MainWindow &window, const QString &preset)
    {
        auto *tab = window.primarySendTab();
        if (tab == nullptr || tab->resolutionSelect_ == nullptr) {
            return false;
        }
        auto *model = qobject_cast<QStandardItemModel *>(tab->resolutionSelect_->model());
        if (model == nullptr) {
            return false;
        }
        const int index = tab->resolutionSelect_->findData(preset);
        return index >= 0 && model->item(index) != nullptr && model->item(index)->isEnabled();
    }

    static void applyQualityToUi(MainWindow &window, const presets::QualitySettings &quality) {
        window.applyQualityToUi(quality);
    }

    static QString selectedResolutionPreset(const MainWindow &window) {
        auto *tab = window.primarySendTab();
        return (tab == nullptr || tab->resolutionSelect_ == nullptr)
                   ? QString()
                   : tab->resolutionSelect_->currentData().toString();
    }

    static void applyConnectionPreset(MainWindow &window, int slot) {
        window.applyConnectionPreset(slot);
    }

    static void saveConnectionPresetAs(MainWindow &window, int slot, const QString &name) {
        window.saveConnectionPresetAs(slot, name);
    }

    static int activeConnectionSlot(const MainWindow &window) {
        auto *tab = window.primarySendTab();
        return tab ? tab->activeConnectionSlot_ : -1;
    }

    static QString activeDiagnosticsJsonPath(const MainWindow &window) {
        return window.activeDiagnosticsJsonPath_;
    }

    static bool diagnosticsTimerActive(const MainWindow &window) {
        return window.diagnosticsTimer_ && window.diagnosticsTimer_->isActive();
    }

    static void removeEmptyTrailingSlots(MainWindow &window) {
        window.removeEmptyTrailingSlots();
    }
    static QSpinBox *wheelContractSpinBox(
        MainWindow &window,
        const QString &objectName) {
        if (objectName == QStringLiteral("customBitrateSpin")) {
            // The custom field is hidden unless the preset is Custom; select it
            // so the wheel contract can position a visible target.
            if (auto *combo = window.findChild<QComboBox *>(QStringLiteral("bitrateSelect"))) {
                const int custom = combo->findData(-1);
                if (custom >= 0) combo->setCurrentIndex(custom);
                QCoreApplication::processEvents();
            }
            auto *tab = window.primarySendTab();
            return tab ? tab->customBitrateSpin_ : nullptr;
        }
        return window.findChild<QSpinBox *>(objectName);
    }
};

}  // namespace versus::ui

namespace {

const QString kRoomQualityUnavailableText = QStringLiteral(
    "Room Quality is unavailable with this codec. Select H.264 to use it.");
const QString kRoomQualityUnavailableAccessibleName = QStringLiteral(
    "Room Quality unavailable. H.264 is required.");
const QString kRoomQualityUnavailableAccessibleDescription = QStringLiteral(
    "Your saved Room Quality preference will be restored when H.264 is selected.");

void addSpinBoxWheelContractRows() {
    QTest::addColumn<QString>("objectName");
    QTest::addColumn<int>("initialValue");

    QTest::newRow("custom-bitrate")
        << QStringLiteral("customBitrateSpin") << 4000;
    QTest::newRow("max-viewers")
        << QStringLiteral("viewerLimitSpin") << 10;
    QTest::newRow("game-audio-gain")
        << QStringLiteral("primaryAudioGainSpin") << 100;
    QTest::newRow("microphone-gain")
        << QStringLiteral("microphoneAudioGainSpin") << 100;
}

bool sendWheelEvent(QWidget *target, int angleDeltaY) {
    QWindow *targetWindow = target->window()->windowHandle();
    if (!targetWindow) {
        return false;
    }

    const QPoint localCenter = target->rect().center();
    const QPoint windowPosition = target->mapTo(target->window(), localCenter);
    QTest::wheelEvent(
        targetWindow,
        QPointF(windowPosition),
        QPoint(0, angleDeltaY));
    return true;
}

bool sendFocusedSpinWheelEvent(QSpinBox *target, int angleDeltaY) {
    if (!target || !target->hasFocus()) {
        return false;
    }

    const QPoint localCenter = target->rect().center();
    QWheelEvent event(
        QPointF(localCenter),
        QPointF(target->mapToGlobal(localCenter)),
        QPoint(),
        QPoint(0, angleDeltaY),
        Qt::NoButton,
        Qt::NoModifier,
        Qt::NoScrollPhase,
        false);
    const bool delivered = QApplication::sendEvent(target, &event);
    QCoreApplication::processEvents();
    return delivered;
}

bool probeUnfocusedSpinWheelGuard(
    QSpinBox *target,
    int angleDeltaY,
    bool *eventAcceptedOut) {
    if (!target || target->hasFocus() || !eventAcceptedOut) {
        return false;
    }

    const QPoint localCenter = target->rect().center();
    QWheelEvent event(
        QPointF(localCenter),
        QPointF(target->mapToGlobal(localCenter)),
        QPoint(),
        QPoint(0, angleDeltaY),
        Qt::NoButton,
        Qt::NoModifier,
        Qt::NoScrollPhase,
        false);
    const bool delivered = QApplication::sendEvent(target, &event);
    *eventAcceptedOut = event.isAccepted();
    QCoreApplication::processEvents();
    return delivered;
}

bool widgetIsOrDescendsFrom(const QWidget *widget, const QWidget *ancestor) {
    for (auto *current = widget; current; current = current->parentWidget()) {
        if (current == ancestor) {
            return true;
        }
    }
    return false;
}

bool positionWheelTarget(QScrollArea *scrollArea, QWidget *target) {
    if (!scrollArea || !target || !scrollArea->widget() || !scrollArea->viewport()) {
        return false;
    }

    auto *scrollBar = scrollArea->verticalScrollBar();
    if (!scrollBar || scrollBar->maximum() <= scrollBar->minimum()) {
        return false;
    }

    const int movementMargin = std::max(24, scrollBar->pageStep() / 8);
    const int lower = scrollBar->minimum() + movementMargin;
    const int upper = scrollBar->maximum() - movementMargin;
    if (lower >= upper) {
        return false;
    }

    const QPoint targetInContent = target->mapTo(
        scrollArea->widget(),
        target->rect().center());
    const int desired = std::clamp(
        targetInContent.y() - (scrollArea->viewport()->height() / 2),
        lower,
        upper);
    scrollBar->setValue(desired);
    QCoreApplication::processEvents();

    const QPoint globalCenter = target->mapToGlobal(target->rect().center());
    const QRect viewportGlobalRect(
        scrollArea->viewport()->mapToGlobal(QPoint(0, 0)),
        scrollArea->viewport()->size());
    return viewportGlobalRect.adjusted(2, 2, -2, -2).contains(globalCenter) &&
        widgetIsOrDescendsFrom(QApplication::widgetAt(globalCenter), target);
}

void selectOffPacking(versus::ui::MainWindow *window) {
    if (auto *packing = versus::ui::MainWindowTestAccess::alphaPackingSelect(*window)) {
        const int index = packing->findData(QStringLiteral("none"));
        if (index >= 0) packing->setCurrentIndex(index);
        QCoreApplication::processEvents();
    }
}

void selectSpoutSource(versus::ui::MainWindow *window) {
    if (auto *source = window->findChild<QComboBox *>(QStringLiteral("sourceModeSelect"))) {
        const int index = source->findData(QStringLiteral("spout"));
        if (index >= 0) source->setCurrentIndex(index);
        QCoreApplication::processEvents();
    }
}

void selectH264(versus::ui::MainWindow *window) {
    if (auto *codec = window->findChild<QComboBox *>(QStringLiteral("codecSelect"))) {
        const int index = codec->findData(QStringLiteral("h264"));
        if (index >= 0) codec->setCurrentIndex(index);
        QCoreApplication::processEvents();
    }
}

}  // namespace
class TestMainWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    void testInitialState();
    void testNonPresetResolutionFallsBackToPreset();
    void testResolutionGatingUnderH264Packing();
    void testResolutionGatingClearsForHevcAndUnpacked();
    void testPortraitPresetsStayEnabledUnderH264Packing();
    void testDarkThemeApplied();
    void testCloseToTrayKeepsReceiveStreamsRunning();
    void testStopReceiveWorkersTearsStreamsDownThroughTheSupervisor();
    void testTemporarySettingsIgnorePersistedReceiveCards();
    void testTemporarySettingsStillGateTheResolutionPresets();
    void resetRefusedWhileSendLiveKeepsTheReceiveCards();
    void resetStopsActiveReceiveCardsAndClearsTheStore();
    void resetClearsExtraSenderSlotSettings();
    void resetUnavailableWithTemporarySettings();
    void qualityResetStaysEnabledAfterConfigGate();
    void receiveSettingsSaveIsCoalesced();
    void autoStartReceivesCachedCodecAllowlist();
    void sceneSetupSkipConfirmPersistsThroughMainWindow();
    void hiddenSendTabDoesNotAutoRefreshWindowList();
    void hiddenSendTabDoesNotRefreshPreviewOnTimer();
    void externalOutputForcesH264Gating();
    void qualityWithAnUnsupportedResolutionFallsBackToTheDefaultPreset();
    void testGoLiveButtonDisabledInitially();
    void testGoLiveButtonEnabledAfterSelection();
    void testResetDefaultsRestoresFreshInstallState();
    void testStatusLabelUpdates();
    void testSystemTrayExists();
    void testStatsPanelHiddenInitially();
    void testInputFieldsExist();
    void testPasswordInputDefaults();
    void testClosedComboBoxesIgnoreWheel();
    void testClosedSpinBoxesIgnoreWheel_data();
    void testClosedSpinBoxesIgnoreWheel();
    void testSpinBoxWheelTargetsHaveStableNames_data();
    void testSpinBoxWheelTargetsHaveStableNames();
    void testFocusedSpinBoxesUseNativeWheel_data();
    void testFocusedSpinBoxesUseNativeWheel();
    void testDisabledSpinBoxesPassWheelToPage_data();
    void testDisabledSpinBoxesPassWheelToPage();
    void testParseStreamTargetInput();
    void testSectionsExistAndPersist();
    void testAdvancedToggleIsGone();
    void testCodecOrderIsAv1First();
    void testFreshInstallDefaultsSbsPacking();
    void testSavedCodecIsPreserved();
    void testHevcCodecWarnsAboutObs33();
    void testSavedHevcCodecShowsObs33Warning();
    void testAv1CodecTooltipMentionsAmdVcnFloor();
    void testShareCopyEnabledBeforeLive();
    void testShareCopyWarnsWhenLinkChanges();
    void testInvalidClipboardShowsNotice();
    void testSavePrefersEmptySlot();
    void testSaveGrowsWhenAllConnectionSlotsFilled();
    void testQualitySlotsGrow();
    void testLinkStatusAboveAudioMetersAndLinksInline();
    void testShareLinksHiddenWhileLive();
    void testMicPrimarySourceDecision();
    void testRemoteControlControls();
    void testResolutionOptions();
    void testVideoSourceModeControl();
    void testCameraBasicOptions();
    void testPersistedCameraOptions();
    void testPersistedSpoutModeUsesNoAudio();
    void testPersistedCameraModeLeavesMicrophoneOff();
    void testMissingSavedMicrophoneDisablesCapture();
    void testSpoutSelectionPreviewMessaging();
    void testCameraSelectionPreviewMessaging();
    void testIceModeOptions();
    void testIceModeMapping_data();
    void testIceModeMapping();
    void testPersistedIceModePreserved_data();
    void testPersistedIceModePreserved();
    void testInvalidPersistedIceModeDefaultsToAuto();
    void testAudioSourceOptions();
    void testAudioMixControls();
    void testAudioEncodingPersistenceAndReset();
    void testSixChannelModeRequiresOpus();
    void testRoomModeQualityToggle();
    void testRoomQualityAvailabilityExplanationInitialState();
    void testRoomQualityUnavailableUi_data();
    void testRoomQualityUnavailableUi();
    void testRoomQualityLatentPreferenceSurvivesRestart();
    void testRoomQualityFalsePreferenceRemainsFalse();
    void testRoomQualityCodecSyncDoesNotToggleAlpha();
    void testRoomQualityStartUsesLatentPreference_data();
    void testRoomQualityStartUsesLatentPreference();
    void testRoomQualityConfigLockWinsCodecSync();
    void testRoomQualityUnavailableStartupPersistence_data();
    void testRoomQualityUnavailableStartupPersistence();
    void testRoomQualityCodecSyncPreservesAlphaAndEncoder_data();
    void testRoomQualityCodecSyncPreservesAlphaAndEncoder();
    void testRoomQualityH265LatentAlphaEffectiveUi_data();
    void testRoomQualityH265LatentAlphaEffectiveUi();
    void testBitrateOptions();
    void testStreamingDefaultsAndSavedChoices();
    void testCustomBitrateControl();
    void testAudioMeterExists();
    void testSourceAndPresetsHeaders();
    void testEncodingSectionOpenByDefault();
    void testCustomBitrateRowVisibility();
    void testLiveTweaksSectionHoldsLiveControls();
    void testLiveBitrateApplyUpdatesCurrent();
    void testMuteButtonsAreLiveOnly();
    void testAudioSourceMetersExist();
    void testConnectionHealthPanelExists();
    void testEncoderStatusLabelExists();
    void testShareLinkButtonsExist();
    void testFfmpegAdvancedControls();
    void testCodecControls();
    void testAlphaBackgroundControls();
    void testFfmpegAlphaStatusMessaging();
    void testAlphaWorkflowMessaging();
    void testAlphaPackingDefaultsSbsAndRoundTrips();
    void testPackedBitrateAutoScaleAppliesAndClamps();
    void testPackedAlphaShoulderClampControl();
    void testAlphaPackingForcesNoBackgroundCompositing();
    void testSendPacingCheckboxExistsAndDefaultsOff();
    void testSendPacingQueueBoundControlExistsAndDefaultsToTodaysValue();
    void testSendPacingQueueBoundControlFollowsCodecSupport();
    void testSendPacingQueueBoundControlReachesTheEngine();
    void testSendPacingCheckboxPersistsAcrossRestart();
    void testSendPacingIsExemptFromTheConfigControlsGate();
    void testTogglingSendPacingWithoutACoreDoesNotCrash();
    void testOperatorLabelMentionsThePacerOnlyWhenPacingIsInEffect();
    void testOperatorLabelColourDoesNotLatchOnCumulativeOverflow();
    void testOperatorLabelReportsPacerSendFailures();
    void testSendPacingDisabledForVp9WithAStatedReason();
    void testSendPacingPersistedOnSurvivesTheVp9Detour();
    void testOperatorLabelOmitsPacerStatsWhenRequestedButNotInEffect();

    void testConnectionPresetBarDefaultsToSixSlots();
    void testConnectionPresetSaveAndApplyRestoresFields();
    void testConnectionPresetApplyResetsPasswordReveal();
    void testConnectionPresetLongNameElided();
    void testConnectionPresetBarRendersPersistedSlotCount();
    void testConnectionPresetBarDisabledWhileLive();
    void testConnectionPresetGrowsWhenAllFilled();
    void testConnectionPresetRemoveEmptyTrailingSlots();

    void testQualityChipsExist();
    void testQualityApplyIsSticky();
    void testQualityResetReturnsToPreset();
    void testGoingLiveLabelShowsPair();
    void testQualityEncoderFallsBackToAuto();
    void testLiveDisablesQualityChips();
    void testHelpMenuRecordDiagnosticsJsonWritesToLogFolderSessionOnly();
    void testStreamIdFieldSanitizesPlainInputAndPreservesUrls();
    void testExternalOutputsPreserveVdoAlphaSettings();
    void testCameraModeDecouplesCaptureAndCapsEncodeFps();
    void testOutputProtocolHidesVdoOnlyControls();
    void testMinimizedWindowStatusAndRestoredLive();
    void testEmptyStreamIdGeneratesAndRetainsSpoutputPrefix();
    void testAlphaPackingLockedOutForWindowAndCamera();

private:
    QTemporaryDir settingsDir_;
    versus::ui::MainWindow *window_ = nullptr;
};

void TestMainWindow::initTestCase() {
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QVERIFY(settingsDir_.isValid());
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir_.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settingsDir_.path());
}

void TestMainWindow::cleanupTestCase() {
    // Called once after all tests
}

void TestMainWindow::init() {
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.clear();
    settings.sync();

    // Pass nullptr for core since we're just testing UI
    window_ = new versus::ui::MainWindow(nullptr);
}

void TestMainWindow::cleanup() {
    delete window_;
    window_ = nullptr;
}

void TestMainWindow::testInitialState() {
    QVERIFY(window_ != nullptr);
    QCOMPARE(window_->windowTitle(), QString("Spout Put - Powered by VDO.Ninja"));
    QVERIFY(window_->width() >= 900);
    QVERIFY(window_->height() <= 760);
}

void TestMainWindow::testNonPresetResolutionFallsBackToPreset() {
    auto *resolution = window_->findChild<QComboBox *>("resolutionSelect");
    QVERIFY(resolution != nullptr);
    // Preset-only combo: no text entry, no insert policy, exactly the seven fixed resolutions.
    QVERIFY2(!resolution->isEditable(), "a typed resolution cannot be checked against the packed limit");
    QCOMPARE(resolution->insertPolicy(), QComboBox::NoInsert);
    QCOMPARE(resolution->count(), 7);
    for (const auto &preset : {"3840x2160", "2560x1440", "1920x1080", "1280x720", "960x540",
                               "1080x1920", "720x1280"}) {
        QVERIFY2(resolution->findData(QString::fromLatin1(preset)) >= 0, preset);
    }
    QCOMPARE(resolution->currentText(), QString("1920x1080"));

    // A profile from an older build held a custom size. It is not restored as text - the combo falls
    // back to 1920x1080 and that fallback is written back, so the next load starts from a preset.
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.setValue("video/resolution", QStringLiteral("3440x1440"));
    settings.sync();
    delete window_; window_ = new versus::ui::MainWindow(nullptr);
    resolution = window_->findChild<QComboBox *>("resolutionSelect");
    QCOMPARE(resolution->currentText(), QString("1920x1080"));
    QCOMPARE(settings.value("video/resolution").toString(), QString("1920x1080"));
    QVERIFY(versus::ui::MainWindowTestAccess::resetPersistedSettingsToDefaults(*window_));
    QCOMPARE(resolution->currentText(), QString("1920x1080"));
}

void TestMainWindow::testResolutionGatingUnderH264Packing() {
    selectSpoutSource(window_);
    auto *resolution = window_->findChild<QComboBox *>("resolutionSelect");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    auto *packing = window_->findChild<QComboBox *>("alphaPackingSelect");
    auto *label = window_->findChild<QLabel *>("resolutionGatingLabel");
    QVERIFY(resolution && codec && packing && label);

    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    packing->setCurrentIndex(packing->findData(QStringLiteral("side-by-side-horizontal")));
    QCoreApplication::processEvents();

    auto *model = qobject_cast<QStandardItemModel *>(resolution->model());
    QVERIFY(model != nullptr);
    const auto itemEnabled = [resolution, model](const char *preset) {
        const int index = resolution->findData(QString::fromLatin1(preset));
        return index >= 0 && model->item(index) != nullptr && model->item(index)->isEnabled();
    };
    // 2560x1440 packs to 5120x1440 and 3840x2160 to 7680x2160: both past H.264's 4096 per axis.
    QVERIFY2(!itemEnabled("2560x1440"), "1440p packs past the H.264 limit");
    QVERIFY2(!itemEnabled("3840x2160"), "4K packs past the H.264 limit");
    // 1920x1080 packs to 3840x1080, which fits; the rest are smaller.
    QVERIFY2(itemEnabled("1920x1080"), "1080p SBS must stay selectable");
    QVERIFY2(itemEnabled("1280x720"), "720p fits");
    QVERIFY2(itemEnabled("960x540"), "540p fits");

    // A disabled item explains itself instead of silently refusing the click.
    const QString tooltip = model->item(resolution->findData(QStringLiteral("2560x1440")))->toolTip();
    QVERIFY2(tooltip.contains(QStringLiteral("5120x1440")), qPrintable(tooltip));
    QVERIFY2(tooltip.contains(QStringLiteral("4096x4096")), qPrintable(tooltip));

    QVERIFY2(!label->isHidden(), "the warning must show while a preset is greyed out");
    QCOMPARE(label->text(),
             QString::fromUtf8("H.264 cannot pack 1440p/4K \xE2\x80\x94 switch to HEVC or AV1 for "
                               "higher resolutions."));

    // A selection that becomes invalid is forced to the compatible preset.
    codec->setCurrentIndex(codec->findData(QStringLiteral("h265")));
    resolution->setCurrentIndex(resolution->findData(QStringLiteral("3840x2160")));
    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    QCoreApplication::processEvents();
    QCOMPARE(resolution->currentText(), QString("1920x1080"));
}

void TestMainWindow::testResolutionGatingClearsForHevcAndUnpacked() {
    selectSpoutSource(window_);
    auto *resolution = window_->findChild<QComboBox *>("resolutionSelect");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    auto *packing = window_->findChild<QComboBox *>("alphaPackingSelect");
    auto *label = window_->findChild<QLabel *>("resolutionGatingLabel");
    QVERIFY(resolution && codec && packing && label);

    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    packing->setCurrentIndex(packing->findData(QStringLiteral("side-by-side-horizontal")));
    QCoreApplication::processEvents();
    QVERIFY(!label->isHidden());

    auto *model = qobject_cast<QStandardItemModel *>(resolution->model());
    QVERIFY(model != nullptr);

    // HEVC keeps every preset: 8192 covers even 7680x2160.
    codec->setCurrentIndex(codec->findData(QStringLiteral("h265")));
    QCoreApplication::processEvents();
    for (int index = 0; index < resolution->count(); ++index) {
        QVERIFY2(model->item(index)->isEnabled(), qPrintable(resolution->itemText(index)));
    }
    QVERIFY2(label->isHidden(), "no restriction, no warning");

    // H.264 without packing can encode 4K directly, both axes within 4096.
    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    packing->setCurrentIndex(packing->findData(QStringLiteral("none")));
    QCoreApplication::processEvents();
    for (int index = 0; index < resolution->count(); ++index) {
        QVERIFY2(model->item(index)->isEnabled(), qPrintable(resolution->itemText(index)));
    }
    QVERIFY2(label->isHidden(), "unpacked H.264 is not restricted");
}

void TestMainWindow::testPortraitPresetsStayEnabledUnderH264Packing() {
    selectSpoutSource(window_);
    auto *resolution = window_->findChild<QComboBox *>("resolutionSelect");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    auto *packing = window_->findChild<QComboBox *>("alphaPackingSelect");
    QVERIFY(resolution && codec && packing);

    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    packing->setCurrentIndex(packing->findData(QStringLiteral("side-by-side-horizontal")));
    QCoreApplication::processEvents();

    // Portrait presets are tall, not wide: 1080x1920 packs to 2160x1920 and 720x1280 to 1440x1280.
    auto *model = qobject_cast<QStandardItemModel *>(resolution->model());
    QVERIFY(model != nullptr);
    for (const auto &preset : {"1080x1920", "720x1280"}) {
        const int index = resolution->findData(QString::fromLatin1(preset));
        QVERIFY2(index >= 0, preset);
        QVERIFY2(model->item(index)->isEnabled(), preset);
    }
}

void TestMainWindow::testDarkThemeApplied() {
    // Check that the application has a stylesheet applied
    QString stylesheet = qApp->styleSheet();
    QVERIFY(!stylesheet.isEmpty());

    // Check for dark theme colors
    QVERIFY(stylesheet.contains("#0b1016"));  // Background color
    QVERIFY(stylesheet.contains("#00c2ff"));  // Accent color
    QVERIFY(stylesheet.contains("#06131a"));  // High-contrast text on bright controls
    QVERIFY(stylesheet.contains("QPushButton:disabled"));
    QVERIFY(stylesheet.contains("QPushButton:focus"));
    QVERIFY(stylesheet.contains("selection-color: #06131a"));
    QVERIFY(stylesheet.contains("QWidget#itemWidget[selectedSource=\"true\"]"));
    QVERIFY(stylesheet.contains("QTabWidget::pane"));
    QVERIFY(stylesheet.contains("QTabBar::tab"));
    QVERIFY(stylesheet.contains("QTabBar::tab:selected"));
    QVERIFY(stylesheet.contains("QGroupBox"));

    // Windows Light Mode protection: palette & color scheme must stay dark.
    QVERIFY(qApp->palette().color(QPalette::Window).lightness() < 64);
    QVERIFY(qApp->palette().color(QPalette::WindowText).lightness() > 180);
    QVERIFY(qApp->palette().color(QPalette::Button).lightness() < 64);
    QVERIFY(qApp->palette().color(QPalette::ButtonText).lightness() > 180);
    QVERIFY(qApp->style() != nullptr);
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    if (const QStyleHints *hints = QGuiApplication::styleHints()) {
        QVERIFY(hints->colorScheme() != Qt::ColorScheme::Light);
    }
#endif
}

void TestMainWindow::testGoLiveButtonDisabledInitially() {
    auto *goLiveButton = window_->findChild<QPushButton *>("goLiveButton");
    QVERIFY(goLiveButton != nullptr);
    QVERIFY(!goLiveButton->isEnabled());  // Should be disabled initially
    QCOMPARE(goLiveButton->text(), QString("SELECT A SOURCE"));
    QCOMPARE(goLiveButton->accessibleName(), QString("Go live unavailable"));
    QVERIFY(goLiveButton->accessibleDescription().contains("Select a video source"));
    QVERIFY(goLiveButton->toolTip().contains("Select a video source"));
    QVERIFY(goLiveButton->styleSheet().isEmpty());
}

void TestMainWindow::testGoLiveButtonEnabledAfterSelection() {
    // Find the WindowListWidget
    auto *windowList = window_->findChild<versus::ui::WindowListWidget*>();
    QVERIFY(windowList != nullptr);

    // Create a fake window list
    std::vector<versus::video::WindowInfo> windows;
    versus::video::WindowInfo win;
    win.id = "test_hwnd";
    win.name = "Test Window";
    win.executableName = "test.exe";
    windows.push_back(win);

    windowList->setWindowList(windows);

    // Simulate window selection
    auto *listWidget = windowList->findChild<QListWidget*>();
    QVERIFY(listWidget != nullptr);
    QCOMPARE(listWidget->accessibleName(), QString("Available capture sources"));
    QVERIFY(listWidget->item(0)->data(Qt::AccessibleTextRole).toString().contains("Test Window"));
    listWidget->setCurrentRow(0);
    QCoreApplication::processEvents();

    // Find GO LIVE button and check if enabled
    auto *goLiveButton = window_->findChild<QPushButton *>("goLiveButton");
    QVERIFY(goLiveButton != nullptr);
    QVERIFY(goLiveButton->isEnabled());  // Should be enabled after selection
    QCOMPARE(goLiveButton->text(), QString("GO LIVE"));
    QCOMPARE(goLiveButton->accessibleName(), QString("Go live"));
    QCOMPARE(
        listWidget->itemWidget(listWidget->item(0))->property("selectedSource").toBool(),
        true);
}

void TestMainWindow::testResetDefaultsRestoresFreshInstallState() {
    auto *resetAction = window_->findChild<QAction *>("resetDefaultsAction");
    auto *streamInput = window_->findChild<QLineEdit *>("streamIdInput");
    auto *passwordInput = window_->findChild<QLineEdit *>("passwordInput");
    auto *roomInput = window_->findChild<QLineEdit *>("roomInput");
    auto *labelInput = window_->findChild<QLineEdit *>("streamLabelInput");
    auto *advancedToggle = window_->findChild<QToolButton *>("sectionToggleAdvanced");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    auto *encoder = window_->findChild<QComboBox *>("encoderSelect");
    auto *resolution = window_->findChild<QComboBox *>("resolutionSelect");
    auto *fps = window_->findChild<QComboBox *>("fpsSelect");
    auto *viewerLimit = window_->findChild<QSpinBox *>("viewerLimitSpin");
    auto *remoteControl = window_->findChild<QCheckBox *>("remoteControlCheck");
    auto *remoteToken = window_->findChild<QLineEdit *>("remoteControlTokenInput");
    auto *goLiveButton = window_->findChild<QPushButton *>("goLiveButton");
    auto *windowList = window_->findChild<versus::ui::WindowListWidget *>();

    QVERIFY(resetAction != nullptr);
    QVERIFY(resetAction->isEnabled());
    QVERIFY(streamInput != nullptr);
    QVERIFY(passwordInput != nullptr);
    QVERIFY(roomInput != nullptr);
    QVERIFY(labelInput != nullptr);
    QVERIFY(advancedToggle != nullptr);
    QVERIFY(codec != nullptr);
    QVERIFY(encoder != nullptr);
    QVERIFY(resolution != nullptr);
    QVERIFY(fps != nullptr);
    QVERIFY(viewerLimit != nullptr);
    QVERIFY(remoteControl != nullptr);
    QVERIFY(remoteToken != nullptr);
    QVERIFY(goLiveButton != nullptr);
    QVERIFY(windowList != nullptr);

    streamInput->setText("https://vdo.ninja/?view=custom-stream");
    passwordInput->setText("secret");
    roomInput->setText("custom-room");
    labelInput->setText("custom-label");
    versus::ui::MainWindowTestAccess::expandAllSections(*window_);
    codec->setCurrentIndex(codec->findData("av1"));
    encoder->setCurrentIndex(encoder->findData("software"));
    resolution->setCurrentIndex(resolution->findData("1280x720"));
    fps->setCurrentIndex(fps->findData(30));
    viewerLimit->setValue(25);
    remoteControl->setChecked(true);
    remoteToken->setText("custom-token");

    std::vector<versus::video::WindowInfo> windows;
    versus::video::WindowInfo source;
    source.id = "reset-test-source";
    source.name = "Reset Test Source";
    source.executableName = "reset-test.exe";
    windows.push_back(source);
    windowList->setWindowList(windows);
    auto *listWidget = windowList->findChild<QListWidget *>("sourceList");
    QVERIFY(listWidget != nullptr);
    listWidget->setCurrentRow(0);
    QCoreApplication::processEvents();
    QVERIFY(goLiveButton->isEnabled());

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.setValue("test/obsoleteValue", "remove-me");
    settings.sync();

    QVERIFY(versus::ui::MainWindowTestAccess::resetPersistedSettingsToDefaults(*window_));

    QCOMPARE(streamInput->text(), QString());
    QCOMPARE(passwordInput->text(), QString());
    QCOMPARE(roomInput->text(), QString());
    QCOMPARE(labelInput->text(), QString());
    QVERIFY(!advancedToggle->isChecked());
    QCOMPARE(codec->currentData().toString(), QString("av1"));
    QCOMPARE(encoder->currentData().toString(), QString("auto"));
    QCOMPARE(resolution->currentData().toString(), QString("1920x1080"));
    QCOMPARE(fps->currentData().toInt(), 60);
    QCOMPARE(viewerLimit->value(), 10);
    QVERIFY(!remoteControl->isChecked());
    QCOMPARE(remoteToken->text(), QString());
    QCOMPARE(windowList->selectedWindowId(), QString());
    QVERIFY(!goLiveButton->isEnabled());
    QCOMPARE(goLiveButton->text(), QString("SELECT A SOURCE"));
    QCOMPARE(window_->size(), QSize(980, 720));
    QVERIFY(resetAction->isEnabled());

    settings.sync();
    QVERIFY(!settings.contains("test/obsoleteValue"));
    QCOMPARE(settings.value("video/codec").toString(), QString("av1"));
    QCOMPARE(settings.value("video/encoderMode").toString(), QString("auto"));
}

void TestMainWindow::testStatusLabelUpdates() {
    auto *statusLabel = window_->findChild<QLabel*>("statusLabel");
    QVERIFY(statusLabel != nullptr);
    QCOMPARE(statusLabel->text(), QString("Select a window to capture"));
    QVERIFY(statusLabel->wordWrap());
}

void TestMainWindow::testSystemTrayExists() {
    // System tray might not be available in test environment
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        QSKIP("System tray not available");
    }

    auto *trayIcon = window_->findChild<QSystemTrayIcon*>();
    QVERIFY(trayIcon != nullptr);
    QVERIFY(trayIcon->isVisible());
    QCOMPARE(trayIcon->toolTip(), QString("Spout Put - Idle"));
}

void TestMainWindow::testStatsPanelHiddenInitially() {
    auto *statsPanel = window_->findChild<versus::ui::StatsPanel*>();
    QVERIFY(statsPanel != nullptr);
    QVERIFY(!statsPanel->isVisible());
}

void TestMainWindow::testInputFieldsExist() {
    auto lineEdits = window_->findChildren<QLineEdit*>();

    // Should have room, password, and label inputs
    QVERIFY(lineEdits.size() >= 3);

    bool hasRoomPlaceholder = false;
    bool hasPasswordPlaceholder = false;
    bool hasLabelPlaceholder = false;

    for (auto *lineEdit : lineEdits) {
        QString placeholder = lineEdit->placeholderText();
        if (placeholder.contains("Room")) hasRoomPlaceholder = true;
        if (placeholder.contains("Password")) hasPasswordPlaceholder = true;
        if (placeholder.contains("label", Qt::CaseInsensitive)) hasLabelPlaceholder = true;
    }

    QVERIFY2(hasRoomPlaceholder, "Room input not found");
    QVERIFY2(hasPasswordPlaceholder, "Password input not found");
    QVERIFY2(hasLabelPlaceholder, "Label input not found");
}

void TestMainWindow::testResolutionOptions() {
    auto comboBoxes = window_->findChildren<QComboBox*>();

    QComboBox *resolutionCombo = nullptr;
    for (auto *combo : comboBoxes) {
        for (int i = 0; i < combo->count(); i++) {
            if (combo->itemText(i).contains("1920x1080")) {
                resolutionCombo = combo;
                break;
            }
        }
        if (resolutionCombo) break;
    }

    QVERIFY(resolutionCombo != nullptr);
    QVERIFY(resolutionCombo->count() >= 3);  // Should have at least 3 options

    // Check for expected resolutions
    QStringList expectedResolutions = {"1920x1080", "1280x720", "960x540"};
    for (const QString &res : expectedResolutions) {
        bool found = false;
        for (int i = 0; i < resolutionCombo->count(); i++) {
            if (resolutionCombo->itemText(i).contains(res)) {
                found = true;
                break;
            }
        }
        QVERIFY2(found, qPrintable(QString("Resolution %1 not found").arg(res)));
    }
}

void TestMainWindow::testStreamingDefaultsAndSavedChoices() {
    auto *fps = window_->findChild<QComboBox *>("fpsSelect");
    auto *bitrate = window_->findChild<QComboBox *>("bitrateSelect");
    auto *encoder = window_->findChild<QComboBox *>("encoderSelect");
    auto *audio = window_->findChild<QSpinBox *>("audioBitrateSpin");
    auto *aac = window_->findChild<QSpinBox *>("aacBitrateSpin");
    QVERIFY(fps && bitrate && encoder && audio && aac);
    QCOMPARE(fps->currentData().toInt(), 60);
    // Fork default: media_defaults.h carries 1080p60/12000, not upstream's 4000.
    QCOMPARE(bitrate->currentData().toInt(), 12000);
    QCOMPARE(encoder->currentData().toString(), QString("auto"));
    QCOMPARE(audio->value(), 128);
    QCOMPARE(aac->value(), 128);
    // GUI construction and CLI/core construction share the same policy.
    const auto ui = versus::ui::MainWindowTestAccess::buildEncoderConfigFromUi(
        *window_, 1280, 720, 0, 0);
    const versus::video::EncoderConfig core;
    QCOMPARE(ui.frameRate, core.frameRate);
    QCOMPARE(ui.bitrate, core.bitrate);
    QCOMPARE(ui.maxBitrate, core.maxBitrate);
    QCOMPARE(ui.gopSize, core.gopSize);
    QCOMPARE(ui.bFrames, 0);
    QVERIFY(!ui.explicitEncoderSelection);
    const auto portrait = versus::ui::MainWindowTestAccess::buildEncoderConfigFromUi(
        *window_, 720, 1280, 30, 2500);
    QCOMPARE(portrait.gopSize, 30);
    QCOMPARE(portrait.bitrate, 2500);
    // Upgrading must preserve explicit choices, including the old audio default.
    fps->setCurrentIndex(fps->findData(60));
    bitrate->setCurrentIndex(bitrate->findData(6000));
    encoder->setCurrentIndex(encoder->findData("software"));
    audio->setValue(192);
    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);
    QCOMPARE(window_->findChild<QComboBox *>("fpsSelect")->currentData().toInt(), 60);
    QCOMPARE(window_->findChild<QComboBox *>("bitrateSelect")->currentData().toInt(), 6000);
    QCOMPARE(window_->findChild<QComboBox *>("encoderSelect")->currentData().toString(), QString("software"));
    QCOMPARE(window_->findChild<QSpinBox *>("audioBitrateSpin")->value(), 192);
}

void TestMainWindow::testBitrateOptions() {
    auto comboBoxes = window_->findChildren<QComboBox*>();

    QComboBox *bitrateCombo = nullptr;
    for (auto *combo : comboBoxes) {
        for (int i = 0; i < combo->count(); i++) {
            if (combo->itemText(i).contains("kbps")) {
                bitrateCombo = combo;
                break;
            }
        }
        if (bitrateCombo) break;
    }

    QVERIFY(bitrateCombo != nullptr);
    QVERIFY(bitrateCombo->count() >= 4);  // Should have at least 4 options

    // Check for expected bitrate values
    QStringList expectedBitrates = {"20000", "12000", "6000", "3000"};
    for (const QString &bitrate : expectedBitrates) {
        bool found = false;
        for (int i = 0; i < bitrateCombo->count(); i++) {
            if (bitrateCombo->itemText(i).contains(bitrate)) {
                found = true;
                break;
            }
        }
        QVERIFY2(found, qPrintable(QString("Bitrate %1 not found").arg(bitrate)));
    }

    // New sessions use this fork's default. Pinned to the single source
    // (media_defaults.h) rather than a literal, so it cannot drift from it.
    QCOMPARE(bitrateCombo->currentData().toInt(), versus::defaults::VideoBitrateKbps);
}

void TestMainWindow::testVideoSourceModeControl() {
    auto *sourceCombo = window_->findChild<QComboBox*>("sourceModeSelect");
    auto *audioCombo = window_->findChild<QComboBox*>("audioSourceSelect");
    QVERIFY(sourceCombo != nullptr);
    QVERIFY(audioCombo != nullptr);
    QVERIFY(sourceCombo->findData("window") >= 0);
    QVERIFY(sourceCombo->findData("camera") >= 0);
    QVERIFY(sourceCombo->findData("spout") >= 0);
    QCOMPARE(sourceCombo->currentData().toString(), QString("window"));

    const int selectedWindowAudioIndex = audioCombo->findData("selected-window");
    QVERIFY(selectedWindowAudioIndex >= 0);
    audioCombo->setCurrentIndex(selectedWindowAudioIndex);
    QCOMPARE(audioCombo->currentData().toString(), QString("selected-window"));

    const int spoutIndex = sourceCombo->findData("spout");
    QVERIFY(spoutIndex >= 0);
    QVERIFY(sourceCombo->itemText(spoutIndex).contains("avatar", Qt::CaseInsensitive));
    QVERIFY(sourceCombo->toolTip().contains("VTube Studio"));
    QVERIFY(sourceCombo->toolTip().contains("Warudo"));
    QVERIFY(sourceCombo->toolTip().contains("same GPU", Qt::CaseInsensitive));
    sourceCombo->setCurrentIndex(spoutIndex);
    QCOMPARE(sourceCombo->currentData().toString(), QString("spout"));
    QCOMPARE(audioCombo->currentData().toString(), QString("none"));

    const int cameraIndex = sourceCombo->findData("camera");
    QVERIFY(cameraIndex >= 0);
    QVERIFY(sourceCombo->itemText(cameraIndex).contains("webcam", Qt::CaseInsensitive));
    sourceCombo->setCurrentIndex(cameraIndex);
    QCOMPARE(sourceCombo->currentData().toString(), QString("camera"));
    QCOMPARE(audioCombo->currentData().toString(), QString("none"));

    const int windowIndex = sourceCombo->findData("window");
    QVERIFY(windowIndex >= 0);
    sourceCombo->setCurrentIndex(windowIndex);
    QCOMPARE(sourceCombo->currentData().toString(), QString("window"));
    QCOMPARE(audioCombo->currentData().toString(), QString("selected-window"));

    const int defaultOutputIndex = audioCombo->findData("default-output");
    QVERIFY(defaultOutputIndex >= 0);
    audioCombo->setCurrentIndex(defaultOutputIndex);
    sourceCombo->setCurrentIndex(cameraIndex);
    sourceCombo->setCurrentIndex(windowIndex);
    QCOMPARE(audioCombo->currentData().toString(), QString("default-output"));
}

void TestMainWindow::testCameraBasicOptions() {
    auto *sourceCombo = window_->findChild<QComboBox*>("sourceModeSelect");
    auto *cameraPanel = window_->findChild<QWidget*>("cameraOptionsPanel");
    auto *resolution = window_->findChild<QComboBox*>("cameraResolutionSelect");
    auto *frameRate = window_->findChild<QComboBox*>("cameraFpsSelect");
    QVERIFY(sourceCombo != nullptr);
    QVERIFY(cameraPanel != nullptr);
    QVERIFY(resolution != nullptr);
    QVERIFY(frameRate != nullptr);
    QVERIFY(cameraPanel->isHidden());

    sourceCombo->setCurrentIndex(sourceCombo->findData("camera"));
    QVERIFY(!cameraPanel->isHidden());
    QVERIFY(resolution->findData("3840x2160") >= 0);
    QVERIFY(resolution->findData("2560x1440") >= 0);
    QVERIFY(resolution->findData("1920x1080") >= 0);
    QVERIFY(resolution->findData("1280x720") >= 0);
    QVERIFY(resolution->findData("640x480") >= 0);
    QCOMPARE(resolution->currentData().toString(), QString("1920x1080"));
    QVERIFY(frameRate->findData(60) >= 0);
    QVERIFY(frameRate->findData(30) >= 0);
    QVERIFY(frameRate->findData(24) >= 0);
    QCOMPARE(frameRate->currentData().toInt(), 30);
    QVERIFY(resolution->toolTip().contains("closest supported", Qt::CaseInsensitive));

    sourceCombo->setCurrentIndex(sourceCombo->findData("window"));
    QVERIFY(cameraPanel->isHidden());
}

void TestMainWindow::testPersistedCameraOptions() {
    delete window_;
    window_ = nullptr;

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.setValue("video/sourceMode", "camera");
    settings.setValue("camera/resolution", "1280x720");
    settings.setValue("camera/fps", 24);
    settings.sync();

    window_ = new versus::ui::MainWindow(nullptr);
    auto *cameraPanel = window_->findChild<QWidget*>("cameraOptionsPanel");
    auto *resolution = window_->findChild<QComboBox*>("cameraResolutionSelect");
    auto *frameRate = window_->findChild<QComboBox*>("cameraFpsSelect");
    QVERIFY(cameraPanel != nullptr);
    QVERIFY(resolution != nullptr);
    QVERIFY(frameRate != nullptr);
    QVERIFY(!cameraPanel->isHidden());
    QCOMPARE(resolution->currentData().toString(), QString("1280x720"));
    QCOMPARE(frameRate->currentData().toInt(), 24);
}

void TestMainWindow::testPersistedSpoutModeUsesNoAudio() {
    delete window_;
    window_ = nullptr;

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.setValue("video/sourceMode", "spout");
    settings.setValue("audio/source", "selected-window");
    settings.sync();

    window_ = new versus::ui::MainWindow(nullptr);

    auto *sourceCombo = window_->findChild<QComboBox*>("sourceModeSelect");
    auto *audioCombo = window_->findChild<QComboBox*>("audioSourceSelect");
    QVERIFY(sourceCombo != nullptr);
    QVERIFY(audioCombo != nullptr);
    QCOMPARE(sourceCombo->currentData().toString(), QString("spout"));
    QCOMPARE(audioCombo->currentData().toString(), QString("none"));
}

void TestMainWindow::testPersistedCameraModeLeavesMicrophoneOff() {
    delete window_;
    window_ = nullptr;

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.setValue("video/sourceMode", "camera");
    settings.setValue("audio/source", "selected-window");
    settings.sync();

    window_ = new versus::ui::MainWindow(nullptr);

    auto *sourceCombo = window_->findChild<QComboBox*>("sourceModeSelect");
    auto *audioCombo = window_->findChild<QComboBox*>("audioSourceSelect");
    auto *microphoneCombo = window_->findChild<QComboBox*>("microphoneDeviceSelect");
    QVERIFY(sourceCombo != nullptr);
    QVERIFY(audioCombo != nullptr);
    QVERIFY(microphoneCombo != nullptr);
    QCOMPARE(sourceCombo->currentData().toString(), QString("camera"));
    QCOMPARE(audioCombo->currentData().toString(), QString("none"));
    QVERIFY(microphoneCombo->toolTip().contains("No microphone", Qt::CaseInsensitive));
}

void TestMainWindow::testMissingSavedMicrophoneDisablesCapture() {
    delete window_;
    window_ = nullptr;
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.setValue("audio/source", "default-microphone");
    settings.setValue("audio/includeMicrophone", true);
    settings.setValue("audio/microphoneDeviceId", "disconnected-fixture-device");
    settings.sync();
    window_ = new versus::ui::MainWindow(nullptr);
    QCOMPARE(window_->findChild<QComboBox*>("microphoneDeviceSelect")->currentData().toString(), QString("none"));
    QCOMPARE(window_->findChild<QComboBox*>("audioSourceSelect")->currentData().toString(), QString("none"));
    QVERIFY(!window_->findChild<QCheckBox*>("includeMicrophoneCheck")->isChecked());
    QVERIFY(!window_->findChild<QPushButton*>("microphoneMuteButton")->isEnabled());
}

void TestMainWindow::testSpoutSelectionPreviewMessaging() {
    auto *sourceCombo = window_->findChild<QComboBox*>("sourceModeSelect");
    auto *windowList = window_->findChild<versus::ui::WindowListWidget*>();
    auto *preview = window_->findChild<QLabel*>("selectedPreview");
    QVERIFY(sourceCombo != nullptr);
    QVERIFY(windowList != nullptr);
    QVERIFY(preview != nullptr);

    const int spoutIndex = sourceCombo->findData("spout");
    QVERIFY(spoutIndex >= 0);
    sourceCombo->setCurrentIndex(spoutIndex);

    std::vector<versus::video::WindowInfo> senders;
    versus::video::WindowInfo sender;
    sender.id = "VTubeStudioSpout";
    sender.name = "VTubeStudioSpout";
    sender.executableName = "Spout2 sender";
    sender.width = 1920;
    sender.height = 1080;
    senders.push_back(sender);
    windowList->setWindowList(senders);

    auto *listWidget = windowList->findChild<QListWidget*>();
    QVERIFY(listWidget != nullptr);
    QCOMPARE(listWidget->count(), 1);
    listWidget->setCurrentRow(0);

    QVERIFY(preview->text().contains("Spout2 sender selected"));
    QVERIFY(preview->text().contains("VTubeStudioSpout"));
    QVERIFY(preview->text().contains("For transparency: VP9 alpha or chroma background"));
    QVERIFY(preview->text().contains("Video only"));
    QVERIFY(preview->text().contains("selected stream resolution"));
}

void TestMainWindow::testCameraSelectionPreviewMessaging() {
    auto *sourceCombo = window_->findChild<QComboBox*>("sourceModeSelect");
    auto *audioCombo = window_->findChild<QComboBox*>("audioSourceSelect");
    auto *windowList = window_->findChild<versus::ui::WindowListWidget*>();
    auto *preview = window_->findChild<QLabel*>("selectedPreview");
    QVERIFY(sourceCombo != nullptr);
    QVERIFY(audioCombo != nullptr);
    QVERIFY(windowList != nullptr);
    QVERIFY(preview != nullptr);

    const int cameraIndex = sourceCombo->findData("camera");
    QVERIFY(cameraIndex >= 0);
    sourceCombo->setCurrentIndex(cameraIndex);
    QCOMPARE(audioCombo->currentData().toString(), QString("none"));

    std::vector<versus::video::WindowInfo> cameras;
    versus::video::WindowInfo camera;
    camera.id = "camera-device-id";
    camera.name = "Test Webcam";
    camera.executableName = "Video input device";
    cameras.push_back(camera);
    windowList->setWindowList(cameras);

    auto *listWidget = windowList->findChild<QListWidget*>();
    QVERIFY(listWidget != nullptr);
    QCOMPARE(listWidget->count(), 1);
    listWidget->setCurrentRow(0);

    QVERIFY(preview->text().contains("Camera selected"));
    QVERIFY(preview->text().contains("Test Webcam"));
    QVERIFY(preview->text().contains("Microphone:"));
    QVERIFY(preview->text().contains("Audio is disabled"));
    QVERIFY(preview->text().contains("opens when streaming starts"));
}

void TestMainWindow::testIceModeOptions() {
    auto *iceModeCombo = window_->findChild<QComboBox*>("iceModeSelect");
    QVERIFY(iceModeCombo != nullptr);
    QCOMPARE(iceModeCombo->count(), 4);
    QCOMPARE(iceModeCombo->currentData().toString(), QString("all"));
    QVERIFY(iceModeCombo->findData("all") >= 0);
    QVERIFY(iceModeCombo->findData("relay") >= 0);
}

void TestMainWindow::testIceModeMapping_data() {
    QTest::addColumn<QString>("uiValue");
    QTest::addColumn<int>("expectedMode");

    QTest::newRow("auto-with-turn-fallback") << QString("all")
                                                << static_cast<int>(versus::webrtc::IceMode::All);
    QTest::newRow("direct-stun") << QString("stun-only")
                                  << static_cast<int>(versus::webrtc::IceMode::StunOnly);
    QTest::newRow("relay-only") << QString("relay")
                                 << static_cast<int>(versus::webrtc::IceMode::Relay);
    QTest::newRow("host-only") << QString("host-only")
                                << static_cast<int>(versus::webrtc::IceMode::HostOnly);
    QTest::newRow("invalid-defaults-to-auto") << QString("invalid")
                                               << static_cast<int>(versus::webrtc::IceMode::All);
}

void TestMainWindow::testIceModeMapping() {
    QFETCH(QString, uiValue);
    QFETCH(int, expectedMode);

    QCOMPARE(static_cast<int>(versus::ui::MainWindow::iceModeFromUiValue(uiValue)), expectedMode);
}

void TestMainWindow::testPersistedIceModePreserved_data() {
    QTest::addColumn<QString>("savedMode");
    QTest::newRow("auto") << QStringLiteral("all");
    QTest::newRow("direct-stun") << QStringLiteral("stun-only");
    QTest::newRow("relay") << QStringLiteral("relay");
    QTest::newRow("host") << QStringLiteral("host-only");
}

void TestMainWindow::testPersistedIceModePreserved() {
    QFETCH(QString, savedMode);
    delete window_;
    window_ = nullptr;

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.setValue("network/iceMode", savedMode);
    settings.sync();

    window_ = new versus::ui::MainWindow(nullptr);
    auto *iceModeCombo = window_->findChild<QComboBox *>("iceModeSelect");
    QVERIFY(iceModeCombo != nullptr);
    QCOMPARE(iceModeCombo->currentData().toString(), savedMode);
}

void TestMainWindow::testInvalidPersistedIceModeDefaultsToAuto() {
    delete window_;
    window_ = nullptr;

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.setValue("network/iceMode", "invalid-mode");
    settings.sync();

    window_ = new versus::ui::MainWindow(nullptr);
    auto *iceModeCombo = window_->findChild<QComboBox *>("iceModeSelect");
    QVERIFY(iceModeCombo != nullptr);
    QCOMPARE(iceModeCombo->currentData().toString(), QStringLiteral("all"));
}

void TestMainWindow::testAudioSourceOptions() {
    auto *audioSourceCombo = window_->findChild<QComboBox*>("audioSourceSelect");
    QVERIFY(audioSourceCombo != nullptr);
    QCOMPARE(audioSourceCombo->currentData().toString(), QString("selected-window"));
    QVERIFY(audioSourceCombo->findData("communications-output") >= 0);
    QVERIFY(audioSourceCombo->findData("default-microphone") >= 0);

    auto *includeMicCheck = window_->findChild<QCheckBox*>("includeMicrophoneCheck");
    QVERIFY(includeMicCheck != nullptr);
    QVERIFY(!includeMicCheck->isChecked());
    auto *microphoneCombo = window_->findChild<QComboBox*>("microphoneDeviceSelect");
    QVERIFY(microphoneCombo != nullptr);
    QVERIFY(microphoneCombo->count() >= 1);
    QCOMPARE(microphoneCombo->itemData(0).toString(), QString("none"));
    auto *mute = window_->findChild<QPushButton*>("microphoneMuteButton");
    QVERIFY(mute && !mute->isEnabled());
    microphoneCombo->setCurrentIndex(microphoneCombo->findData(QString()));
    QVERIFY(includeMicCheck->isChecked());
    versus::ui::MainWindowTestAccess::setLive(*window_, true);
    QVERIFY(mute->isEnabled());
    mute->click();
    QVERIFY(mute->isChecked());
    microphoneCombo->setCurrentIndex(0);
    QVERIFY(!includeMicCheck->isChecked());
    QVERIFY(!mute->isEnabled());
    versus::ui::MainWindowTestAccess::setLive(*window_, false);
}

void TestMainWindow::testAudioEncodingPersistenceAndReset() {
    auto *bitrate = window_->findChild<QSpinBox *>("audioBitrateSpin");
    auto *channels = window_->findChild<QComboBox *>("audioChannelsSelect");
    auto *codec = window_->findChild<QComboBox *>("audioCodecSelect");
    auto *red = window_->findChild<QCheckBox *>("audioRedCheck");
    auto *toggle = window_->findChild<QCheckBox *>("audioEncodingToggle");
    QVERIFY(codec && red && toggle);
    QVERIFY(!toggle->isChecked());
    QVERIFY(bitrate && channels);
    QCOMPARE(bitrate->value(), 128);
    QCOMPARE(channels->currentData().toInt(), 2);
    QVERIFY(red->isChecked());
    bitrate->setValue(320);
    channels->setCurrentIndex(channels->findData(1));
    red->setChecked(false);
    codec->setCurrentIndex(codec->findData("pcm"));
    QVERIFY(!bitrate->isEnabled() && !red->isEnabled());
    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);
    bitrate = window_->findChild<QSpinBox *>("audioBitrateSpin");
    channels = window_->findChild<QComboBox *>("audioChannelsSelect");
    codec = window_->findChild<QComboBox *>("audioCodecSelect");
    red = window_->findChild<QCheckBox *>("audioRedCheck");
    QCOMPARE(codec->currentData().toString(), QString("pcm"));
    QVERIFY(!red->isChecked() && !red->isEnabled());
    QVERIFY(!window_->findChild<QCheckBox *>("audioEncodingToggle")->isChecked());
    codec->setCurrentIndex(codec->findData("opus"));
    QCOMPARE(bitrate->value(), 320);
    QCOMPARE(channels->currentData().toInt(), 1);
    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, false);
    QVERIFY(!bitrate->isEnabled() && !channels->isEnabled());
    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, true);
    QVERIFY(bitrate->isEnabled() && channels->isEnabled());
    QVERIFY(versus::ui::MainWindowTestAccess::resetPersistedSettingsToDefaults(*window_));
    QCOMPARE(bitrate->value(), 128);
    QCOMPARE(channels->currentData().toInt(), 2);
    QCOMPARE(codec->currentData().toString(), QString("opus"));
    QVERIFY(red->isChecked());
}

void TestMainWindow::testSixChannelModeRequiresOpus() {
    auto *bitrate = window_->findChild<QSpinBox *>("audioBitrateSpin");
    auto *channels = window_->findChild<QComboBox *>("audioChannelsSelect");
    auto *codec = window_->findChild<QComboBox *>("audioCodecSelect");
    auto *red = window_->findChild<QCheckBox *>("audioRedCheck");
    QVERIFY(bitrate && channels && codec && red);
    QVERIFY(channels->findData(6) >= 0);
    auto *codecModel = qobject_cast<QStandardItemModel *>(codec->model());
    QVERIFY(codecModel);
    auto *pcmItem = codecModel->item(codec->findData("pcm"));
    QVERIFY(pcmItem && pcmItem->isEnabled());

    // Stereo PCM is a valid saved state; six channels must fall back to Opus.
    codec->setCurrentIndex(codec->findData("pcm"));
    QVERIFY(!bitrate->isEnabled() && !red->isEnabled());
    channels->setCurrentIndex(channels->findData(6));
    QCOMPARE(codec->currentData().toString(), QString("opus"));
    QVERIFY(!pcmItem->isEnabled());
    QVERIFY(bitrate->isEnabled());
    QVERIFY(!red->isEnabled());

    // Selecting PCM again is not possible while six channels are active.
    codec->setCurrentIndex(codec->findData("pcm"));
    QCOMPARE(codec->currentData().toString(), QString("opus"));

    // Six-channel Opus survives a restart with PCM still unavailable.
    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);
    bitrate = window_->findChild<QSpinBox *>("audioBitrateSpin");
    channels = window_->findChild<QComboBox *>("audioChannelsSelect");
    codec = window_->findChild<QComboBox *>("audioCodecSelect");
    red = window_->findChild<QCheckBox *>("audioRedCheck");
    QVERIFY(bitrate && channels && codec && red);
    QCOMPARE(channels->currentData().toInt(), 6);
    QCOMPARE(codec->currentData().toString(), QString("opus"));
    codecModel = qobject_cast<QStandardItemModel *>(codec->model());
    QVERIFY(codecModel);
    pcmItem = codecModel->item(codec->findData("pcm"));
    QVERIFY(pcmItem && !pcmItem->isEnabled());
    QVERIFY(!red->isEnabled());

    // Returning to stereo restores PCM and RED.
    channels->setCurrentIndex(channels->findData(2));
    QVERIFY(pcmItem->isEnabled());
    QVERIFY(red->isEnabled());
    codec->setCurrentIndex(codec->findData("pcm"));
    QCOMPARE(codec->currentData().toString(), QString("pcm"));
}

void TestMainWindow::testAudioMixControls() {
    auto *primaryGain = window_->findChild<QSpinBox*>("primaryAudioGainSpin");
    auto *micGain = window_->findChild<QSpinBox*>("microphoneAudioGainSpin");
    auto *limiter = window_->findChild<QCheckBox*>("audioLimiterCheck");

    QVERIFY(primaryGain != nullptr);
    QVERIFY(micGain != nullptr);
    QVERIFY(limiter != nullptr);
    QCOMPARE(primaryGain->minimum(), 0);
    QCOMPARE(primaryGain->maximum(), 200);
    QCOMPARE(primaryGain->value(), 100);
    QCOMPARE(micGain->minimum(), 0);
    QCOMPARE(micGain->maximum(), 200);
    QCOMPARE(micGain->value(), 100);
    QVERIFY(limiter->isChecked());
}

void TestMainWindow::testRoomModeQualityToggle() {
    selectH264(window_);
    auto *roomModeLqCheck = window_->findChild<QCheckBox*>("roomModeLqCheck");
    QVERIFY(roomModeLqCheck != nullptr);
    QVERIFY(roomModeLqCheck->isChecked());
    QVERIFY(roomModeLqCheck->text().contains("640x360"));
}

void TestMainWindow::testRoomQualityAvailabilityExplanationInitialState() {
    selectH264(window_);
    selectOffPacking(window_);
    auto *roomQuality = window_->findChild<QCheckBox *>("roomModeLqCheck");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    auto *explanation =
        window_->findChild<QLabel *>("roomModeLqAvailabilityLabel");

    QVERIFY(roomQuality != nullptr);
    QVERIFY(codec != nullptr);
    QCOMPARE(codec->currentData().toString(), QStringLiteral("h264"));
    QVERIFY(roomQuality->isEnabled());
    QVERIFY(roomQuality->isChecked());
    QVERIFY2(explanation != nullptr,
             "Room Quality needs a dedicated inline availability explanation");
    QVERIFY2(explanation->isHidden(),
             "The H.264 availability explanation must be explicitly hidden so its layout row collapses");
    QVERIFY(!explanation->isVisible());
    QCOMPARE(explanation->buddy(), roomQuality);
    QCOMPARE(explanation->text(), kRoomQualityUnavailableText);
    QCOMPARE(explanation->accessibleName(), kRoomQualityUnavailableAccessibleName);
    QCOMPARE(explanation->accessibleDescription(),
             kRoomQualityUnavailableAccessibleDescription);

    QAccessibleInterface *accessible =
        QAccessible::queryAccessibleInterface(explanation);
    QVERIFY(accessible != nullptr);
    QCOMPARE(accessible->text(QAccessible::Name),
             kRoomQualityUnavailableAccessibleName);
    QCOMPARE(accessible->text(QAccessible::Description),
             kRoomQualityUnavailableAccessibleDescription);
}

void TestMainWindow::testRoomQualityUnavailableUi_data() {
    QTest::addColumn<QString>("codecValue");

    QTest::newRow("vp9") << QStringLiteral("vp9");
    QTest::newRow("h265") << QStringLiteral("h265");
    QTest::newRow("av1") << QStringLiteral("av1");
}

void TestMainWindow::testRoomQualityUnavailableUi() {
    QFETCH(QString, codecValue);

    auto *roomQuality = window_->findChild<QCheckBox *>("roomModeLqCheck");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    QVERIFY(roomQuality != nullptr);
    QVERIFY(codec != nullptr);
    selectH264(window_);
    QVERIFY(roomQuality->isEnabled());
    QVERIFY(roomQuality->isChecked());

    QSignalSpy roomQualityToggles(roomQuality, &QCheckBox::toggled);
    const int codecIndex = codec->findData(codecValue);
    QVERIFY(codecIndex >= 0);
    codec->setCurrentIndex(codecIndex);
    QCoreApplication::processEvents();

    QVERIFY2(!roomQuality->isEnabled(),
             "Room Quality must be disabled for a selected non-H.264 codec");
    QVERIFY2(!roomQuality->isChecked(),
             "Unavailable Room Quality must be visually unchecked");
    QCOMPARE(roomQualityToggles.count(), 0);

    auto *explanation =
        window_->findChild<QLabel *>("roomModeLqAvailabilityLabel");
    QVERIFY2(explanation != nullptr,
             "Room Quality needs a dedicated inline availability explanation");
    QVERIFY2(!explanation->isHidden(),
             "The inline Room Quality explanation must be shown while unavailable");
    QCOMPARE(explanation->buddy(), roomQuality);
    QCOMPARE(explanation->text(), kRoomQualityUnavailableText);
    QCOMPARE(explanation->accessibleName(), kRoomQualityUnavailableAccessibleName);
    QCOMPARE(explanation->accessibleDescription(),
             kRoomQualityUnavailableAccessibleDescription);

    QAccessibleInterface *accessible =
        QAccessible::queryAccessibleInterface(explanation);
    QVERIFY(accessible != nullptr);
    QCOMPARE(accessible->text(QAccessible::Name),
             kRoomQualityUnavailableAccessibleName);
    QCOMPARE(accessible->text(QAccessible::Description),
             kRoomQualityUnavailableAccessibleDescription);

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.sync();
    QCOMPARE(settings.value("stream/roomModeLqEnabled").toBool(), true);

    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    QCoreApplication::processEvents();
    QVERIFY(roomQuality->isEnabled());
    QVERIFY(roomQuality->isChecked());
    QCOMPARE(roomQualityToggles.count(), 0);
    QVERIFY(explanation->isHidden());
}

void TestMainWindow::testRoomQualityLatentPreferenceSurvivesRestart() {
    auto *roomQuality = window_->findChild<QCheckBox *>("roomModeLqCheck");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    QVERIFY(roomQuality != nullptr);
    QVERIFY(codec != nullptr);
    selectH264(window_);
    QVERIFY(roomQuality->isChecked());

    QSignalSpy roomQualityToggles(roomQuality, &QCheckBox::toggled);
    codec->setCurrentIndex(codec->findData(QStringLiteral("vp9")));
    QCoreApplication::processEvents();
    QCOMPARE(roomQualityToggles.count(), 0);

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.sync();
    QCOMPARE(settings.value("video/codec").toString(), QStringLiteral("vp9"));
    QCOMPARE(settings.value("stream/roomModeLqEnabled").toBool(), true);

    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);
    roomQuality = window_->findChild<QCheckBox *>("roomModeLqCheck");
    codec = window_->findChild<QComboBox *>("codecSelect");
    QVERIFY(roomQuality != nullptr);
    QVERIFY(codec != nullptr);
    QCOMPARE(codec->currentData().toString(), QStringLiteral("vp9"));
    QVERIFY(!roomQuality->isEnabled());
    QVERIFY(!roomQuality->isChecked());

    settings.sync();
    QCOMPARE(settings.value("stream/roomModeLqEnabled").toBool(), true);
    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    QCoreApplication::processEvents();
    QVERIFY(roomQuality->isEnabled());
    QVERIFY(roomQuality->isChecked());
}

void TestMainWindow::testRoomQualityFalsePreferenceRemainsFalse() {
    auto *roomQuality = window_->findChild<QCheckBox *>("roomModeLqCheck");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    QVERIFY(roomQuality != nullptr);
    QVERIFY(codec != nullptr);

    selectH264(window_);
    roomQuality->setChecked(false);
    QSignalSpy roomQualityToggles(roomQuality, &QCheckBox::toggled);
    codec->setCurrentIndex(codec->findData(QStringLiteral("vp9")));
    QCoreApplication::processEvents();
    QVERIFY(!roomQuality->isEnabled());
    QVERIFY(!roomQuality->isChecked());
    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    QCoreApplication::processEvents();
    QVERIFY(roomQuality->isEnabled());
    QVERIFY(!roomQuality->isChecked());
    QCOMPARE(roomQualityToggles.count(), 0);

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.sync();
    QCOMPARE(settings.value("stream/roomModeLqEnabled").toBool(), false);
}

void TestMainWindow::testRoomQualityCodecSyncDoesNotToggleAlpha() {
    auto *roomQuality = window_->findChild<QCheckBox *>("roomModeLqCheck");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    auto *alpha = window_->findChild<QCheckBox *>("alphaWorkflowCheck");
    QVERIFY(roomQuality != nullptr);
    QVERIFY(codec != nullptr);
    QVERIFY(alpha != nullptr);

    alpha->setChecked(true);
    QVERIFY(alpha->isChecked());
    QSignalSpy alphaToggles(alpha, &QCheckBox::toggled);
    QSignalSpy roomQualityToggles(roomQuality, &QCheckBox::toggled);
    codec->setCurrentIndex(codec->findData(QStringLiteral("vp9")));
    QCoreApplication::processEvents();

    QVERIFY(alpha->isChecked());
    QCOMPARE(alphaToggles.count(), 0);
    QVERIFY(!roomQuality->isEnabled());
    QVERIFY(!roomQuality->isChecked());
    QCOMPARE(roomQualityToggles.count(), 0);
}

void TestMainWindow::testRoomQualityStartUsesLatentPreference_data() {
    QTest::addColumn<bool>("requested");

    QTest::newRow("latent-true") << true;
    QTest::newRow("latent-false") << false;
}

void TestMainWindow::testRoomQualityStartUsesLatentPreference() {
    QFETCH(bool, requested);

    auto *roomQuality = window_->findChild<QCheckBox *>("roomModeLqCheck");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    auto *alpha = window_->findChild<QCheckBox *>("alphaWorkflowCheck");
    auto *encoder = window_->findChild<QComboBox *>("encoderSelect");
    QVERIFY(roomQuality != nullptr);
    QVERIFY(codec != nullptr);
    QVERIFY(alpha != nullptr);
    QVERIFY(encoder != nullptr);
    selectH264(window_);

    if (roomQuality->isChecked() != requested) {
        roomQuality->click();
    }
    alpha->setChecked(true);
    encoder->setCurrentIndex(encoder->findData(QStringLiteral("software")));
    QCoreApplication::processEvents();

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.sync();
    QCOMPARE(settings.value("stream/roomModeLqEnabled").toBool(), requested);

    QSignalSpy roomQualityToggles(roomQuality, &QCheckBox::toggled);
    QSignalSpy alphaToggles(alpha, &QCheckBox::toggled);
    codec->setCurrentIndex(codec->findData(QStringLiteral("vp9")));
    QCoreApplication::processEvents();

    // Model the required unavailable visual projection while this test isolates
    // the production StartOptions path from the separate availability renderer.
    if (roomQuality->isChecked()) {
        QSignalBlocker blocker(roomQuality);
        roomQuality->setChecked(false);
    }
    QVERIFY(!roomQuality->isChecked());
    QVERIFY(!roomQuality->signalsBlocked());
    QCOMPARE(roomQualityToggles.count(), 0);
    QVERIFY(alpha->isChecked());
    QCOMPARE(alphaToggles.count(), 0);
    QCOMPARE(encoder->currentData().toString(), QStringLiteral("software"));

    const versus::app::StartOptions options =
        versus::ui::MainWindowTestAccess::buildStartOptionsFromUi(*window_);
    QCOMPARE(options.roomModeLqEnabled, requested);

    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    QCoreApplication::processEvents();
    QVERIFY(roomQuality->isEnabled());
    QCOMPARE(roomQuality->isChecked(), requested);
    QCOMPARE(roomQualityToggles.count(), 0);
    QVERIFY(!roomQuality->signalsBlocked());
    QVERIFY(alpha->isChecked());
    QCOMPARE(alphaToggles.count(), 0);
    QCOMPARE(encoder->currentData().toString(), QStringLiteral("software"));

    roomQuality->click();
    QCoreApplication::processEvents();
    QCOMPARE(roomQualityToggles.count(), 1);
    QCOMPARE(roomQuality->isChecked(), !requested);
    QVERIFY(!roomQuality->signalsBlocked());
    settings.sync();
    QCOMPARE(settings.value("stream/roomModeLqEnabled").toBool(), !requested);
}

void TestMainWindow::testRoomQualityConfigLockWinsCodecSync() {
    auto *roomQuality = window_->findChild<QCheckBox *>("roomModeLqCheck");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    auto *alpha = window_->findChild<QCheckBox *>("alphaWorkflowCheck");
    auto *encoder = window_->findChild<QComboBox *>("encoderSelect");
    auto *explanation =
        window_->findChild<QLabel *>("roomModeLqAvailabilityLabel");
    QVERIFY(roomQuality != nullptr);
    QVERIFY(codec != nullptr);
    QVERIFY(alpha != nullptr);
    QVERIFY(encoder != nullptr);
    selectH264(window_);

    alpha->setChecked(true);
    encoder->setCurrentIndex(encoder->findData(QStringLiteral("software")));
    QCoreApplication::processEvents();
    QSignalSpy roomQualityToggles(roomQuality, &QCheckBox::toggled);
    QSignalSpy alphaToggles(alpha, &QCheckBox::toggled);

    const bool initialH264ExplanationHidden = explanation && explanation->isHidden();
    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, false);
    codec->setCurrentIndex(codec->findData(QStringLiteral("vp9")));
    QCoreApplication::processEvents();
    const bool lockedNonH264Disabled = !roomQuality->isEnabled();
    const bool lockedNonH264ExplanationVisible = explanation && !explanation->isHidden();

    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    QCoreApplication::processEvents();
    const bool lockedH264Disabled = !roomQuality->isEnabled();
    const bool lockedH264ExplanationHidden = explanation && explanation->isHidden();

    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, true);
    const bool unlockedH264Enabled = roomQuality->isEnabled();
    codec->setCurrentIndex(codec->findData(QStringLiteral("vp9")));
    QCoreApplication::processEvents();
    const bool unlockedNonH264Disabled = !roomQuality->isEnabled();
    const bool unlockedNonH264ExplanationVisible = explanation && !explanation->isHidden();

    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, false);
    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, true);
    const bool relockedThenUnlockedNonH264Disabled = !roomQuality->isEnabled();
    const bool relockedNonH264ExplanationVisible = explanation && !explanation->isHidden();

    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    QCoreApplication::processEvents();
    const bool finalH264Enabled = roomQuality->isEnabled();
    const bool finalH264ExplanationHidden = explanation && explanation->isHidden();

    QVERIFY(lockedNonH264Disabled);
    QVERIFY(lockedH264Disabled);
    QVERIFY(unlockedH264Enabled);
    QVERIFY2(unlockedNonH264Disabled,
             "Unlocking config controls must not enable Room Quality for a non-H.264 codec");
    QVERIFY2(relockedThenUnlockedNonH264Disabled,
             "Repeated global lock rendering must keep unavailable Room Quality disabled");
    QVERIFY(finalH264Enabled);
    QVERIFY2(explanation != nullptr,
             "Room Quality needs a dedicated inline availability explanation");
    QVERIFY(initialH264ExplanationHidden);
    QVERIFY(lockedNonH264ExplanationVisible);
    QVERIFY(lockedH264ExplanationHidden);
    QVERIFY(unlockedNonH264ExplanationVisible);
    QVERIFY(relockedNonH264ExplanationVisible);
    QVERIFY(finalH264ExplanationHidden);
    QCOMPARE(roomQualityToggles.count(), 0);
    QVERIFY(!roomQuality->signalsBlocked());
    QVERIFY(alpha->isChecked());
    QCOMPARE(alphaToggles.count(), 0);
    QCOMPARE(encoder->currentData().toString(), QStringLiteral("software"));
}

void TestMainWindow::testRoomQualityUnavailableStartupPersistence_data() {
    QTest::addColumn<QString>("codecValue");
    QTest::addColumn<bool>("requested");

    QTest::newRow("vp9-latent-true") << QStringLiteral("vp9") << true;
    QTest::newRow("vp9-latent-false") << QStringLiteral("vp9") << false;
    QTest::newRow("h265-latent-true") << QStringLiteral("h265") << true;
    QTest::newRow("h265-latent-false") << QStringLiteral("h265") << false;
    QTest::newRow("av1-latent-true") << QStringLiteral("av1") << true;
    QTest::newRow("av1-latent-false") << QStringLiteral("av1") << false;
}

void TestMainWindow::testRoomQualityUnavailableStartupPersistence() {
    QFETCH(QString, codecValue);
    QFETCH(bool, requested);

    delete window_;
    window_ = nullptr;
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.clear();
    settings.setValue("video/codec", codecValue);
    settings.setValue("video/encoderMode", QStringLiteral("software"));
    settings.setValue("video/alphaWorkflow", false);
    settings.setValue("stream/roomModeLqEnabled", requested);
    settings.setValue("stream/label", QStringLiteral("before-unrelated-save"));
    settings.sync();

    window_ = new versus::ui::MainWindow(nullptr);
    auto *roomQuality = window_->findChild<QCheckBox *>("roomModeLqCheck");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    auto *alpha = window_->findChild<QCheckBox *>("alphaWorkflowCheck");
    auto *encoder = window_->findChild<QComboBox *>("encoderSelect");
    QLineEdit *label = nullptr;
    for (auto *candidate : window_->findChildren<QLineEdit *>()) {
        if (candidate->placeholderText() == QStringLiteral("Stream label (optional)")) {
            label = candidate;
            break;
        }
    }
    auto *explanation =
        window_->findChild<QLabel *>("roomModeLqAvailabilityLabel");
    QVERIFY(roomQuality != nullptr);
    QVERIFY(codec != nullptr);
    QVERIFY(alpha != nullptr);
    QVERIFY(encoder != nullptr);
    QVERIFY(label != nullptr);
    QCOMPARE(codec->currentData().toString(), codecValue);
    QCOMPARE(encoder->currentData().toString(), QStringLiteral("software"));
    QVERIFY(!alpha->isChecked());

    QSignalSpy roomQualityToggles(roomQuality, &QCheckBox::toggled);
    QSignalSpy alphaToggles(alpha, &QCheckBox::toggled);
    versus::ui::MainWindowTestAccess::syncCodecUiState(*window_);
    versus::ui::MainWindowTestAccess::syncCodecUiState(*window_);
    QCoreApplication::processEvents();
    const bool unavailableAtStartup =
        !roomQuality->isEnabled() && !roomQuality->isChecked();
    const bool explanationVisibleAtStartup = explanation && !explanation->isHidden();

    // Keep the unavailable visual projection fixed so this row isolates whether
    // an unrelated save overwrites the latent preference.
    if (roomQuality->isChecked()) {
        QSignalBlocker blocker(roomQuality);
        roomQuality->setChecked(false);
    }
    QVERIFY(!roomQuality->signalsBlocked());
    QCOMPARE(roomQualityToggles.count(), 0);
    QCOMPARE(alphaToggles.count(), 0);

    label->setText(QStringLiteral("unrelated-save-%1-%2")
                       .arg(codecValue, requested ? QStringLiteral("true")
                                                  : QStringLiteral("false")));
    QCoreApplication::processEvents();
    settings.sync();
    QCOMPARE(settings.value("stream/roomModeLqEnabled").toBool(), requested);
    QCOMPARE(settings.value("video/codec").toString(), codecValue);
    QCOMPARE(settings.value("video/encoderMode").toString(), QStringLiteral("software"));
    QCOMPARE(settings.value("video/alphaWorkflow").toBool(), false);

    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);
    roomQuality = window_->findChild<QCheckBox *>("roomModeLqCheck");
    codec = window_->findChild<QComboBox *>("codecSelect");
    alpha = window_->findChild<QCheckBox *>("alphaWorkflowCheck");
    encoder = window_->findChild<QComboBox *>("encoderSelect");
    explanation = window_->findChild<QLabel *>("roomModeLqAvailabilityLabel");
    QVERIFY(roomQuality != nullptr);
    QVERIFY(codec != nullptr);
    QVERIFY(alpha != nullptr);
    QVERIFY(encoder != nullptr);
    QCOMPARE(codec->currentData().toString(), codecValue);
    QCOMPARE(encoder->currentData().toString(), QStringLiteral("software"));
    QVERIFY(!alpha->isChecked());
    const bool unavailableAfterRestart =
        !roomQuality->isEnabled() && !roomQuality->isChecked();
    const bool explanationVisibleAfterRestart = explanation && !explanation->isHidden();

    QSignalSpy restartRoomQualityToggles(roomQuality, &QCheckBox::toggled);
    QSignalSpy restartAlphaToggles(alpha, &QCheckBox::toggled);
    versus::ui::MainWindowTestAccess::syncCodecUiState(*window_);
    versus::ui::MainWindowTestAccess::syncCodecUiState(*window_);
    QCoreApplication::processEvents();
    QCOMPARE(restartRoomQualityToggles.count(), 0);
    QCOMPARE(restartAlphaToggles.count(), 0);

    if (roomQuality->isChecked()) {
        QSignalBlocker blocker(roomQuality);
        roomQuality->setChecked(false);
    }
    QVERIFY(!roomQuality->signalsBlocked());
    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    QCoreApplication::processEvents();
    QVERIFY(roomQuality->isEnabled());
    QCOMPARE(roomQuality->isChecked(), requested);
    QCOMPARE(restartRoomQualityToggles.count(), 0);
    QVERIFY(!roomQuality->signalsBlocked());
    QVERIFY(!alpha->isChecked());
    QCOMPARE(restartAlphaToggles.count(), 0);
    QCOMPARE(encoder->currentData().toString(), QStringLiteral("software"));
    QVERIFY(!explanation || explanation->isHidden());

    const versus::app::StartOptions options =
        versus::ui::MainWindowTestAccess::buildStartOptionsFromUi(*window_);
    QCOMPARE(options.roomModeLqEnabled, requested);
    settings.sync();
    QCOMPARE(settings.value("stream/roomModeLqEnabled").toBool(), requested);

    QVERIFY2(unavailableAtStartup,
             "A persisted non-H.264 codec must project Room Quality as unavailable during initial load");
    QVERIFY2(unavailableAfterRestart,
             "A persisted non-H.264 codec must project Room Quality as unavailable after restart");
    QVERIFY(explanation != nullptr);
    QVERIFY(explanationVisibleAtStartup);
    QVERIFY(explanationVisibleAfterRestart);
}

void TestMainWindow::testRoomQualityCodecSyncPreservesAlphaAndEncoder_data() {
    QTest::addColumn<QString>("codecValue");
    QTest::addColumn<bool>("alphaEnabled");

    QTest::newRow("vp9-alpha-true") << QStringLiteral("vp9") << true;
    QTest::newRow("vp9-alpha-false") << QStringLiteral("vp9") << false;
    QTest::newRow("h265-alpha-true") << QStringLiteral("h265") << true;
    QTest::newRow("h265-alpha-false") << QStringLiteral("h265") << false;
    QTest::newRow("av1-alpha-true") << QStringLiteral("av1") << true;
    QTest::newRow("av1-alpha-false") << QStringLiteral("av1") << false;
}

void TestMainWindow::testRoomQualityCodecSyncPreservesAlphaAndEncoder() {
    QFETCH(QString, codecValue);
    QFETCH(bool, alphaEnabled);

    auto *roomQuality = window_->findChild<QCheckBox *>("roomModeLqCheck");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    auto *alpha = window_->findChild<QCheckBox *>("alphaWorkflowCheck");
    auto *encoder = window_->findChild<QComboBox *>("encoderSelect");
    QVERIFY(roomQuality != nullptr);
    QVERIFY(codec != nullptr);
    QVERIFY(alpha != nullptr);
    QVERIFY(encoder != nullptr);

    encoder->setCurrentIndex(encoder->findData(QStringLiteral("software")));
    alpha->setChecked(alphaEnabled);
    QCoreApplication::processEvents();
    QCOMPARE(alpha->isChecked(), alphaEnabled);

    QSignalSpy roomQualityToggles(roomQuality, &QCheckBox::toggled);
    QSignalSpy alphaToggles(alpha, &QCheckBox::toggled);
    codec->setCurrentIndex(codec->findData(codecValue));
    QCoreApplication::processEvents();
    QCOMPARE(codec->currentData().toString(), codecValue);
    QCOMPARE(encoder->currentData().toString(), QStringLiteral("software"));
    QCOMPARE(alpha->isChecked(), alphaEnabled);
    QCOMPARE(alphaToggles.count(), 0);
    QCOMPARE(roomQualityToggles.count(), 0);
    QVERIFY(!roomQuality->signalsBlocked());
    QVERIFY(!alpha->signalsBlocked());

    versus::ui::MainWindowTestAccess::syncCodecUiState(*window_);
    versus::ui::MainWindowTestAccess::syncCodecUiState(*window_);
    QCoreApplication::processEvents();
    QCOMPARE(codec->currentData().toString(), codecValue);
    QCOMPARE(encoder->currentData().toString(), QStringLiteral("software"));
    QCOMPARE(alpha->isChecked(), alphaEnabled);
    QCOMPARE(alphaToggles.count(), 0);
    QCOMPARE(roomQualityToggles.count(), 0);
    const bool unavailableBeforeRestart =
        !roomQuality->isEnabled() && !roomQuality->isChecked();

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.sync();
    QCOMPARE(settings.value("video/codec").toString(), codecValue);
    QCOMPARE(settings.value("video/encoderMode").toString(), QStringLiteral("software"));
    QCOMPARE(settings.value("video/alphaWorkflow").toBool(), alphaEnabled);

    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);
    roomQuality = window_->findChild<QCheckBox *>("roomModeLqCheck");
    codec = window_->findChild<QComboBox *>("codecSelect");
    alpha = window_->findChild<QCheckBox *>("alphaWorkflowCheck");
    encoder = window_->findChild<QComboBox *>("encoderSelect");
    QVERIFY(roomQuality != nullptr);
    QVERIFY(codec != nullptr);
    QVERIFY(alpha != nullptr);
    QVERIFY(encoder != nullptr);
    QCOMPARE(codec->currentData().toString(), codecValue);
    QCOMPARE(encoder->currentData().toString(), QStringLiteral("software"));
    QCOMPARE(alpha->isChecked(), alphaEnabled);

    QSignalSpy restartRoomQualityToggles(roomQuality, &QCheckBox::toggled);
    QSignalSpy restartAlphaToggles(alpha, &QCheckBox::toggled);
    versus::ui::MainWindowTestAccess::syncCodecUiState(*window_);
    versus::ui::MainWindowTestAccess::syncCodecUiState(*window_);
    QCoreApplication::processEvents();
    QCOMPARE(codec->currentData().toString(), codecValue);
    QCOMPARE(encoder->currentData().toString(), QStringLiteral("software"));
    QCOMPARE(alpha->isChecked(), alphaEnabled);
    QCOMPARE(restartAlphaToggles.count(), 0);
    QCOMPARE(restartRoomQualityToggles.count(), 0);
    QVERIFY(!roomQuality->signalsBlocked());
    QVERIFY(!alpha->signalsBlocked());
    const bool unavailableAfterRestart =
        !roomQuality->isEnabled() && !roomQuality->isChecked();

    QVERIFY2(unavailableBeforeRestart,
             "Every selected non-H.264 codec must project Room Quality as unavailable");
    QVERIFY2(unavailableAfterRestart,
             "Every persisted non-H.264 codec must keep Room Quality unavailable after restart");
}

void TestMainWindow::testRoomQualityH265LatentAlphaEffectiveUi_data() {
    QTest::addColumn<QString>("backgroundValue");
    QTest::addColumn<bool>("expectedColorEnabled");
    QTest::addColumn<int>("expectedBackgroundMode");

    QTest::newRow("none")
        << QStringLiteral("none")
        << false
        << static_cast<int>(versus::video::AlphaBackgroundMode::None);
    QTest::newRow("chroma")
        << QStringLiteral("chroma")
        << true
        << static_cast<int>(versus::video::AlphaBackgroundMode::Chroma);
    QTest::newRow("opaque")
        << QStringLiteral("opaque")
        << true
        << static_cast<int>(versus::video::AlphaBackgroundMode::Opaque);
}

void TestMainWindow::testRoomQualityH265LatentAlphaEffectiveUi() {
    selectH264(window_);
    selectOffPacking(window_);
    QFETCH(QString, backgroundValue);
    QFETCH(bool, expectedColorEnabled);
    QFETCH(int, expectedBackgroundMode);

    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    auto *encoder = window_->findChild<QComboBox *>("encoderSelect");
    auto *alpha = window_->findChild<QCheckBox *>("alphaWorkflowCheck");
    auto *backgroundMode =
        window_->findChild<QComboBox *>("alphaBackgroundModeSelect");
    auto *backgroundColor =
        window_->findChild<QPushButton *>("alphaBackgroundColorButton");
    auto *ffmpegPath = window_->findChild<QLineEdit *>("ffmpegPathInput");
    auto *ffmpegOptions = window_->findChild<QLineEdit *>("ffmpegOptionsInput");
    auto *ffmpegStatus = window_->findChild<QLabel *>("ffmpegStatusLabel");
    auto *sourceMode = window_->findChild<QComboBox *>("sourceModeSelect");
    auto *windowList = window_->findChild<versus::ui::WindowListWidget *>();
    auto *preview = window_->findChild<QLabel *>("selectedPreview");
    QVERIFY(codec != nullptr);
    QVERIFY(encoder != nullptr);
    QVERIFY(alpha != nullptr);
    QVERIFY(backgroundMode != nullptr);
    QVERIFY(backgroundColor != nullptr);
    QVERIFY(ffmpegPath != nullptr);
    QVERIFY(ffmpegOptions != nullptr);
    QVERIFY(ffmpegStatus != nullptr);
    selectH264(window_);
    QVERIFY(sourceMode != nullptr);
    QVERIFY(windowList != nullptr);
    QVERIFY(preview != nullptr);

    const int backgroundIndex = backgroundMode->findData(backgroundValue);
    const int softwareIndex = encoder->findData(QStringLiteral("software"));
    const int h265Index = codec->findData(QStringLiteral("h265"));
    QVERIFY(backgroundIndex >= 0);
    QVERIFY(softwareIndex >= 0);
    QVERIFY(h265Index >= 0);
    backgroundMode->setCurrentIndex(backgroundIndex);
    encoder->setCurrentIndex(softwareIndex);
    alpha->setChecked(true);
    QCoreApplication::processEvents();

    QSignalSpy alphaToggles(alpha, &QCheckBox::toggled);
    codec->setCurrentIndex(h265Index);
    QCoreApplication::processEvents();
    QCOMPARE(codec->currentData().toString(), QStringLiteral("h265"));
    QCOMPARE(encoder->currentData().toString(), QStringLiteral("software"));
    QVERIFY(alpha->isChecked());
    QVERIFY(!alpha->isEnabled());
    QCOMPARE(alphaToggles.count(), 0);
    QVERIFY(!alpha->signalsBlocked());

    const versus::video::EncoderConfig config =
        versus::ui::MainWindowTestAccess::buildEncoderConfigFromUi(
            *window_, 1920, 1080, 60, 12000);
    QCOMPARE(static_cast<int>(config.codec),
             static_cast<int>(versus::video::VideoCodec::H265));
    QVERIFY(!config.enableAlpha);
    QCOMPARE(static_cast<int>(config.alphaBackgroundMode), expectedBackgroundMode);
    QCOMPARE(static_cast<int>(config.preferredHardware),
             static_cast<int>(versus::video::HardwareEncoder::None));
    QVERIFY(!config.forceFfmpegNvenc);

    const bool unlockedBackgroundEnabled = backgroundMode->isEnabled();
    const bool unlockedColorEnabled = backgroundColor->isEnabled();
    const QString unlockedBackgroundTooltip = backgroundMode->toolTip();
    const bool unlockedFfmpegPathEnabled = ffmpegPath->isEnabled();
    const bool unlockedFfmpegOptionsEnabled = ffmpegOptions->isEnabled();
    const QString unlockedFfmpegStatus = ffmpegStatus->text();

    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, false);
    const bool lockDisablesBackground = !backgroundMode->isEnabled();
    const bool lockDisablesColor = !backgroundColor->isEnabled();
    const bool lockDisablesFfmpegPath = !ffmpegPath->isEnabled();
    const bool lockDisablesFfmpegOptions = !ffmpegOptions->isEnabled();
    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    codec->setCurrentIndex(h265Index);
    versus::ui::MainWindowTestAccess::syncCodecUiState(*window_);
    QCoreApplication::processEvents();
    const bool lockedSyncKeepsBackgroundDisabled = !backgroundMode->isEnabled();
    const bool lockedSyncKeepsColorDisabled = !backgroundColor->isEnabled();
    const bool lockedSyncKeepsFfmpegPathDisabled = !ffmpegPath->isEnabled();
    const bool lockedSyncKeepsFfmpegOptionsDisabled = !ffmpegOptions->isEnabled();

    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, true);
    QCoreApplication::processEvents();
    const bool restoredBackgroundEnabled = backgroundMode->isEnabled();
    const bool restoredColorEnabled = backgroundColor->isEnabled();
    const QString restoredBackgroundTooltip = backgroundMode->toolTip();
    const bool restoredFfmpegPathEnabled = ffmpegPath->isEnabled();
    const bool restoredFfmpegOptionsEnabled = ffmpegOptions->isEnabled();

    const int spoutIndex = sourceMode->findData(QStringLiteral("spout"));
    QVERIFY(spoutIndex >= 0);
    sourceMode->setCurrentIndex(spoutIndex);
    std::vector<versus::video::WindowInfo> senders;
    versus::video::WindowInfo sender;
    sender.id = "H265LatentAlphaSpout";
    sender.name = "H265LatentAlphaSpout";
    sender.executableName = "Spout2 sender";
    sender.width = 1920;
    sender.height = 1080;
    senders.push_back(sender);
    windowList->setWindowList(senders);
    auto *listWidget = windowList->findChild<QListWidget *>();
    QVERIFY(listWidget != nullptr);
    QCOMPARE(listWidget->count(), 1);
    listWidget->setCurrentRow(0);
    QCoreApplication::processEvents();
    const QString previewText = preview->text();

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.sync();
    QCOMPARE(settings.value("video/codec").toString(), QStringLiteral("h265"));
    QCOMPARE(settings.value("video/encoderMode").toString(), QStringLiteral("software"));
    QCOMPARE(settings.value("video/alphaWorkflow").toBool(), true);
    QCOMPARE(settings.value("video/alphaBackgroundMode").toString(), backgroundValue);
    QCOMPARE(alphaToggles.count(), 0);
    QVERIFY(alpha->isChecked());
    QVERIFY(!alpha->isEnabled());
    QVERIFY(!alpha->signalsBlocked());

    QVERIFY2(unlockedBackgroundEnabled,
             "Latent H.265 alpha preference must not disable effective background compositing controls");
    QCOMPARE(unlockedColorEnabled, expectedColorEnabled);
    QVERIFY(unlockedBackgroundTooltip.contains("Composites transparent", Qt::CaseInsensitive));
    QVERIFY(!unlockedBackgroundTooltip.contains("Alpha-preserving encode is enabled", Qt::CaseInsensitive));
    QVERIFY(unlockedFfmpegPathEnabled);
    QVERIFY(unlockedFfmpegOptionsEnabled);
    QVERIFY(!unlockedFfmpegStatus.contains("libvpx", Qt::CaseInsensitive));
    QVERIFY(!unlockedFfmpegStatus.contains("VP9 alpha", Qt::CaseInsensitive));
    QVERIFY(!unlockedFfmpegStatus.contains("alpha mask", Qt::CaseInsensitive));

    QVERIFY(lockDisablesBackground);
    QVERIFY(lockDisablesColor);
    QVERIFY(lockDisablesFfmpegPath);
    QVERIFY(lockDisablesFfmpegOptions);
    QVERIFY(lockedSyncKeepsBackgroundDisabled);
    QVERIFY(lockedSyncKeepsColorDisabled);
    QVERIFY(lockedSyncKeepsFfmpegPathDisabled);
    QVERIFY(lockedSyncKeepsFfmpegOptionsDisabled);
    QVERIFY(restoredBackgroundEnabled);
    QCOMPARE(restoredColorEnabled, expectedColorEnabled);
    QVERIFY(restoredBackgroundTooltip.contains("Composites transparent", Qt::CaseInsensitive));
    QVERIFY(!restoredBackgroundTooltip.contains("Alpha-preserving encode is enabled", Qt::CaseInsensitive));
    QVERIFY(restoredFfmpegPathEnabled);
    QVERIFY(restoredFfmpegOptionsEnabled);
    QVERIFY(!previewText.contains("True alpha", Qt::CaseInsensitive));
    if (backgroundValue == QStringLiteral("chroma")) {
        QVERIFY(previewText.contains("Chroma output over #00FF00", Qt::CaseInsensitive));
    } else {
        QVERIFY(previewText.contains("For transparency: VP9 alpha or chroma background",
                                     Qt::CaseInsensitive));
    }
}

void TestMainWindow::testPasswordInputDefaults() {
    auto *passwordInput = window_->findChild<QLineEdit*>("passwordInput");
    QVERIFY(passwordInput != nullptr);
    QVERIFY(passwordInput->text().isEmpty());
    QVERIFY(passwordInput->placeholderText().contains("leave blank", Qt::CaseInsensitive));
    QVERIFY(passwordInput->placeholderText().contains("false", Qt::CaseInsensitive));
    QCOMPARE(passwordInput->echoMode(), QLineEdit::Password);

    auto *passwordReveal = window_->findChild<QPushButton*>("passwordRevealButton");
    QVERIFY(passwordReveal != nullptr);
    QVERIFY(passwordReveal->isEnabled());
    QCOMPARE(passwordReveal->text(), QString("Show"));

    passwordReveal->setChecked(true);
    QCOMPARE(passwordInput->echoMode(), QLineEdit::Normal);
    QCOMPARE(passwordReveal->text(), QString("Hide"));

    passwordReveal->setChecked(false);
    QCOMPARE(passwordInput->echoMode(), QLineEdit::Password);
    QCOMPARE(passwordReveal->text(), QString("Show"));

    auto *tokenInput = window_->findChild<QLineEdit*>("remoteControlTokenInput");
    auto *tokenReveal = window_->findChild<QPushButton*>("remoteControlTokenRevealButton");
    QVERIFY(tokenInput != nullptr);
    QVERIFY(tokenReveal != nullptr);
    QCOMPARE(tokenInput->echoMode(), QLineEdit::Password);
    QVERIFY(!tokenReveal->isEnabled());
}

void TestMainWindow::testClosedComboBoxesIgnoreWheel() {
    auto *iceModeCombo = window_->findChild<QComboBox*>("iceModeSelect");
    auto *focusAnchor = window_->findChild<QLineEdit *>("passwordInput");
    auto *advancedToggle = versus::ui::MainWindowTestAccess::advancedToggle(*window_);
    QVERIFY(iceModeCombo != nullptr);
    QVERIFY(focusAnchor != nullptr);
    QVERIFY(advancedToggle != nullptr);
    QVERIFY(iceModeCombo->count() > 1);

    versus::ui::MainWindowTestAccess::expandAllSections(*window_);
    window_->resize(window_->minimumSize());
    window_->show();
    QCoreApplication::processEvents();

    auto *scrollArea = window_->findChild<QScrollArea *>();
    QVERIFY(scrollArea != nullptr);
    auto *scrollBar = scrollArea->verticalScrollBar();
    QVERIFY(scrollBar != nullptr);
    QVERIFY2(scrollBar->maximum() > scrollBar->minimum(),
             "The advanced form must overflow so closed-combo wheel propagation is observable");

    iceModeCombo->setCurrentIndex(1);
    const int expectedIndex = iceModeCombo->currentIndex();
    QVERIFY(iceModeCombo->view() != nullptr);
    QVERIFY(!iceModeCombo->view()->isVisible());

    const int middleScrollPosition =
        scrollBar->minimum() + ((scrollBar->maximum() - scrollBar->minimum()) / 2);
    QVERIFY(middleScrollPosition > scrollBar->minimum());
    QVERIFY(middleScrollPosition < scrollBar->maximum());

    QStringList contractFailures;
    const auto observeDirection = [&](int angleDeltaY, const QString &direction) {
        iceModeCombo->setCurrentIndex(expectedIndex);
        iceModeCombo->clearFocus();
        focusAnchor->setFocus(Qt::MouseFocusReason);
        scrollArea->ensureWidgetVisible(iceModeCombo);
        QCoreApplication::processEvents();

        if (!focusAnchor->hasFocus() || iceModeCombo->hasFocus()) {
            contractFailures.append(
                QString("%1 setup could not place focus on the prior input").arg(direction));
        }

        for (int eventIndex = 0; eventIndex < 2; ++eventIndex) {
            const int previousScrollPosition = scrollBar->value();
            if (!sendWheelEvent(iceModeCombo, angleDeltaY)) {
                contractFailures.append(
                    QString("%1 event %2 could not be delivered")
                        .arg(direction)
                        .arg(eventIndex + 1));
                continue;
            }

            if (iceModeCombo->currentIndex() != expectedIndex) {
                contractFailures.append(
                    QString("%1 event %2 changed selection from %3 to %4")
                        .arg(direction)
                        .arg(eventIndex + 1)
                        .arg(expectedIndex)
                        .arg(iceModeCombo->currentIndex()));
            }
            if (!focusAnchor->hasFocus() || iceModeCombo->hasFocus()) {
                contractFailures.append(
                    QString("%1 event %2 stole prior input focus")
                        .arg(direction)
                        .arg(eventIndex + 1));
            }

            const bool pageMoved = angleDeltaY < 0
                ? scrollBar->value() > previousScrollPosition
                : scrollBar->value() < previousScrollPosition;
            if (!pageMoved) {
                contractFailures.append(
                    QString("%1 event %2 did not scroll the containing page")
                        .arg(direction)
                        .arg(eventIndex + 1));
            }
        }
    };

    observeDirection(-120, QStringLiteral("down-wheel"));
    observeDirection(120, QStringLiteral("up-wheel"));

    QVERIFY2(contractFailures.isEmpty(),
             qPrintable(QString("Closed ICE Mode combo wheel contract failures: %1")
                            .arg(contractFailures.join("; "))));
}

void TestMainWindow::testClosedSpinBoxesIgnoreWheel_data() {
    addSpinBoxWheelContractRows();
}

void TestMainWindow::testClosedSpinBoxesIgnoreWheel() {
    QFETCH(QString, objectName);
    QFETCH(int, initialValue);

    auto *advancedToggle = versus::ui::MainWindowTestAccess::advancedToggle(*window_);
    auto *focusAnchor = window_->findChild<QLineEdit *>("passwordInput");
    QVERIFY(advancedToggle != nullptr);
    QVERIFY(focusAnchor != nullptr);
    versus::ui::MainWindowTestAccess::expandAllSections(*window_);

    window_->resize(window_->minimumSize());
    window_->show();
    QCoreApplication::processEvents();

    auto *scrollArea = window_->findChild<QScrollArea *>();
    QVERIFY(scrollArea != nullptr);
    auto *scrollBar = scrollArea->verticalScrollBar();
    QVERIFY(scrollBar != nullptr);
    QVERIFY2(scrollBar->maximum() > scrollBar->minimum(),
             "The advanced form must overflow so wheel propagation is observable");

    auto *spin = versus::ui::MainWindowTestAccess::wheelContractSpinBox(
        *window_, objectName);
    QVERIFY2(spin != nullptr,
             qPrintable(QString("Missing spin box %1").arg(objectName)));

    // Custom Bitrate is disabled for a preset bitrate. Enable the control so
    // this exercises the same user-facing wheel path as the Custom preset.
    spin->setEnabled(true);

    QStringList contractFailures;
    const auto observeDirection = [&](int angleDeltaY, const QString &direction) {
        spin->setValue(initialValue);
        spin->clearFocus();
        focusAnchor->setFocus(Qt::MouseFocusReason);
        if (!positionWheelTarget(scrollArea, spin)) {
            contractFailures.append(
                QString("%1 setup could not position %2 under the wheel coordinate")
                    .arg(direction, objectName));
            return;
        }

        if (!focusAnchor->hasFocus() || spin->hasFocus()) {
            contractFailures.append(
                QString("%1 setup could not place focus on the prior input").arg(direction));
        }

        const int branchValueBefore = spin->value();
        const QWidget *branchFocusBefore = QApplication::focusWidget();
        bool branchEventAccepted = true;
        const bool branchEventDelivered = probeUnfocusedSpinWheelGuard(
            spin,
            angleDeltaY,
            &branchEventAccepted);
        const bool guardBranchObserved = branchEventDelivered &&
            !branchEventAccepted &&
            spin->value() == branchValueBefore &&
            QApplication::focusWidget() == branchFocusBefore &&
            focusAnchor->hasFocus() &&
            !spin->hasFocus();
        if (!guardBranchObserved) {
            contractFailures.append(
                QString("%1 unfocused SpinWheelGuard branch was not observed")
                    .arg(direction));
        }

        spin->setValue(initialValue);
        spin->clearFocus();
        focusAnchor->setFocus(Qt::MouseFocusReason);
        if (!positionWheelTarget(scrollArea, spin)) {
            contractFailures.append(
                QString("%1 setup could not restore %2 under the wheel coordinate")
                    .arg(direction, objectName));
            return;
        }

        for (int eventIndex = 0; eventIndex < 2; ++eventIndex) {
            const int previousScrollPosition = scrollBar->value();
            if (!sendWheelEvent(spin, angleDeltaY)) {
                contractFailures.append(
                    QString("%1 event %2 could not be delivered")
                        .arg(direction)
                        .arg(eventIndex + 1));
                continue;
            }

            if (spin->value() != initialValue) {
                contractFailures.append(
                    QString("%1 event %2 changed value from %3 to %4")
                        .arg(direction)
                        .arg(eventIndex + 1)
                        .arg(initialValue)
                        .arg(spin->value()));
            }
            if (!focusAnchor->hasFocus() || spin->hasFocus()) {
                contractFailures.append(
                    QString("%1 event %2 stole prior input focus")
                        .arg(direction)
                        .arg(eventIndex + 1));
            }

            const bool pageMoved = angleDeltaY < 0
                ? scrollBar->value() > previousScrollPosition
                : scrollBar->value() < previousScrollPosition;
            if (!pageMoved) {
                contractFailures.append(
                    QString("%1 event %2 did not scroll the containing page")
                        .arg(direction)
                        .arg(eventIndex + 1));
            }
        }
    };

    observeDirection(-120, QStringLiteral("down-wheel"));
    observeDirection(120, QStringLiteral("up-wheel"));

    QVERIFY2(contractFailures.isEmpty(),
             qPrintable(QString("Unfocused wheel contract failures for %1: %2")
                            .arg(objectName, contractFailures.join("; "))));
}

void TestMainWindow::testSpinBoxWheelTargetsHaveStableNames_data() {
    addSpinBoxWheelContractRows();
}

void TestMainWindow::testSpinBoxWheelTargetsHaveStableNames() {
    QFETCH(QString, objectName);
    QFETCH(int, initialValue);
    Q_UNUSED(initialValue);

    auto *spin = versus::ui::MainWindowTestAccess::wheelContractSpinBox(
        *window_, objectName);
    QVERIFY2(spin != nullptr,
             qPrintable(QString("Missing spin box %1").arg(objectName)));
    QCOMPARE(spin->objectName(), objectName);
}

void TestMainWindow::testFocusedSpinBoxesUseNativeWheel_data() {
    addSpinBoxWheelContractRows();
}

void TestMainWindow::testFocusedSpinBoxesUseNativeWheel() {
    QFETCH(QString, objectName);
    QFETCH(int, initialValue);

    versus::ui::MainWindowTestAccess::expandAllSections(*window_);

    window_->resize(window_->minimumSize());
    window_->show();
    QCoreApplication::processEvents();

    auto *scrollArea = window_->findChild<QScrollArea *>();
    QVERIFY(scrollArea != nullptr);
    auto *scrollBar = scrollArea->verticalScrollBar();
    QVERIFY(scrollBar != nullptr);
    QVERIFY2(scrollBar->maximum() > scrollBar->minimum(),
             "The advanced form must overflow so wheel ownership is observable");

    auto *spin = versus::ui::MainWindowTestAccess::wheelContractSpinBox(
        *window_, objectName);
    QVERIFY2(spin != nullptr,
             qPrintable(QString("Missing spin box %1").arg(objectName)));

    spin->setEnabled(true);
    spin->setValue(initialValue);
    spin->setFocus(Qt::MouseFocusReason);
    QCoreApplication::processEvents();
    QVERIFY2(spin->hasFocus(),
             qPrintable(QString("Could not deliberately focus %1").arg(objectName)));

    QVERIFY2(positionWheelTarget(scrollArea, spin),
             qPrintable(QString("Could not position focused %1 under the wheel coordinate")
                            .arg(objectName)));
    const int initialScrollPosition = scrollBar->value();
    QVERIFY(initialScrollPosition > scrollBar->minimum());
    QVERIFY(initialScrollPosition < scrollBar->maximum());

    QVERIFY(sendFocusedSpinWheelEvent(spin, 120));
    const int valueAfterUpWheel = spin->value();
    QVERIFY2(valueAfterUpWheel > initialValue,
             qPrintable(QString("Focused %1 did not preserve native up-wheel editing")
                            .arg(objectName)));
    QCOMPARE(scrollBar->value(), initialScrollPosition);

    QVERIFY(sendFocusedSpinWheelEvent(spin, -120));
    QVERIFY2(spin->value() < valueAfterUpWheel,
             qPrintable(QString("Focused %1 did not preserve native down-wheel editing")
                            .arg(objectName)));
    QCOMPARE(scrollBar->value(), initialScrollPosition);
}

void TestMainWindow::testDisabledSpinBoxesPassWheelToPage_data() {
    addSpinBoxWheelContractRows();
}

void TestMainWindow::testDisabledSpinBoxesPassWheelToPage() {
    QFETCH(QString, objectName);
    QFETCH(int, initialValue);

    versus::ui::MainWindowTestAccess::expandAllSections(*window_);

    window_->resize(window_->minimumSize());
    window_->show();
    QCoreApplication::processEvents();

    auto *scrollArea = window_->findChild<QScrollArea *>();
    QVERIFY(scrollArea != nullptr);
    auto *scrollBar = scrollArea->verticalScrollBar();
    QVERIFY(scrollBar != nullptr);
    QVERIFY2(scrollBar->maximum() > scrollBar->minimum(),
             "The advanced form must overflow so disabled-control propagation is observable");

    auto *spin = versus::ui::MainWindowTestAccess::wheelContractSpinBox(
        *window_, objectName);
    QVERIFY2(spin != nullptr,
             qPrintable(QString("Missing spin box %1").arg(objectName)));

    spin->setEnabled(true);
    spin->setValue(initialValue);
    QVERIFY2(positionWheelTarget(scrollArea, spin),
             qPrintable(QString("Could not position disabled %1 under the wheel coordinate")
                            .arg(objectName)));
    spin->clearFocus();
    spin->setEnabled(false);
    window_->setFocus();
    QVERIFY(!spin->isEnabled());

    const int middleScrollPosition = scrollBar->value();
    QVERIFY(middleScrollPosition > scrollBar->minimum());
    QVERIFY(middleScrollPosition < scrollBar->maximum());
    for (int eventIndex = 0; eventIndex < 2; ++eventIndex) {
        const int previousScrollPosition = scrollBar->value();
        QVERIFY(sendWheelEvent(spin, -120));
        QCOMPARE(spin->value(), initialValue);
        QVERIFY2(scrollBar->value() > previousScrollPosition,
                 qPrintable(QString("Down-wheel event %1 over disabled %2 did not scroll the containing page")
                                .arg(eventIndex + 1)
                                .arg(objectName)));
    }

    scrollBar->setValue(middleScrollPosition);
    for (int eventIndex = 0; eventIndex < 2; ++eventIndex) {
        const int previousScrollPosition = scrollBar->value();
        QVERIFY(sendWheelEvent(spin, 120));
        QCOMPARE(spin->value(), initialValue);
        QVERIFY2(scrollBar->value() < previousScrollPosition,
                 qPrintable(QString("Up-wheel event %1 over disabled %2 did not scroll the containing page")
                                .arg(eventIndex + 1)
                                .arg(objectName)));
    }
}

void TestMainWindow::testParseStreamTargetInput() {
    {
        const auto parsed = versus::ui::MainWindow::parseStreamTargetInput(
            "https://vdo.ninja/?push=alpha%2526&room=room%2Bname&password=a%26b%2Bc%2520");
        QVERIFY(parsed.valid);
        QCOMPARE(parsed.streamId, QString("alpha%26"));
        QCOMPARE(parsed.room, QString("room+name"));
        QCOMPARE(parsed.password, QString("a&b+c%20"));
    }
    {
        const auto parsed = versus::ui::MainWindow::parseStreamTargetInput(
            "https://vdo.ninja/?view=alpha%2Bbeta&password=a+b%2Bc");
        QCOMPARE(parsed.streamId, QString("alpha+beta"));
        QCOMPARE(parsed.password, QString("a b+c"));
        const auto alias = versus::ui::MainWindow::parseStreamTargetInput(
            "https://vdo.ninja/?streamid=alpha%25beta&password=false");
        QCOMPARE(alias.streamId, QString("alpha%beta"));
        QCOMPARE(alias.password, QString("false"));
    }
    {
        const auto parsed = versus::ui::MainWindow::parseStreamTargetInput("my_stream_123");
        QVERIFY(parsed.valid);
        QCOMPARE(parsed.streamId, QString("my_stream_123"));
        QVERIFY(parsed.room.isEmpty());
        QVERIFY(parsed.password.isEmpty());
        QVERIFY(!parsed.isUrl);
    }

    {
        const auto parsed = versus::ui::MainWindow::parseStreamTargetInput(
            "https://vdo.ninja/?push=abc123&room=room9&password=secret");
        QVERIFY(parsed.valid);
        QCOMPARE(parsed.streamId, QString("abc123"));
        QCOMPARE(parsed.room, QString("room9"));
        QCOMPARE(parsed.password, QString("secret"));
        QVERIFY(parsed.isUrl);
    }

    {
        const auto parsed = versus::ui::MainWindow::parseStreamTargetInput("https://vdo.ninja/?view=xyz456");
        QVERIFY(parsed.valid);
        QCOMPARE(parsed.streamId, QString("xyz456"));
        QVERIFY(parsed.isUrl);
    }

    {
        const auto parsed = versus::ui::MainWindow::parseStreamTargetInput("https://vdo.ninja/?room=no-stream");
        QVERIFY(!parsed.valid);
    }
}

void TestMainWindow::testSectionsExistAndPersist() {
    auto *room = window_->findChild<QToolButton*>("sectionToggleRoom");
    auto *audio = window_->findChild<QToolButton*>("sectionToggleAudio");
    auto *encoding = window_->findChild<QToolButton*>("sectionToggleEncoding");
    auto *advanced = window_->findChild<QToolButton*>("sectionToggleAdvanced");
    QVERIFY(room && audio && encoding && advanced);
    QVERIFY(room->isChecked());
    QVERIFY(!audio->isChecked());
    QVERIFY2(encoding->isChecked(), "Encoding is expanded on a fresh install");
    QVERIFY(!advanced->isChecked());

    advanced->setChecked(true);
    QVERIFY(advanced->isChecked());

    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);
    auto *reloaded = window_->findChild<QToolButton*>("sectionToggleAdvanced");
    QVERIFY(reloaded != nullptr);
    QVERIFY(reloaded->isChecked());
}

void TestMainWindow::testAdvancedToggleIsGone() {
    QVERIFY2(window_->findChild<QCheckBox*>("advancedToggle") == nullptr,
             "the single advanced toggle was replaced by Room/Audio/Encoding/Advanced sections");
    auto *viewerLimit = window_->findChild<QSpinBox*>("viewerLimitSpin");
    QVERIFY(viewerLimit != nullptr);
    QCOMPARE(viewerLimit->value(), 10);
}

void TestMainWindow::testRemoteControlControls() {
    auto *remoteCheck = window_->findChild<QCheckBox*>("remoteControlCheck");
    QVERIFY(remoteCheck != nullptr);
    QVERIFY(!remoteCheck->isChecked());

    auto *tokenInput = window_->findChild<QLineEdit*>("remoteControlTokenInput");
    QVERIFY(tokenInput != nullptr);
    QVERIFY(!tokenInput->isEnabled());

    auto *tokenReveal = window_->findChild<QPushButton*>("remoteControlTokenRevealButton");
    QVERIFY(tokenReveal != nullptr);
    QVERIFY(!tokenReveal->isEnabled());

    remoteCheck->setChecked(true);
    QVERIFY(tokenInput->isEnabled());
    QVERIFY(tokenReveal->isEnabled());

    tokenReveal->setChecked(true);
    QCOMPARE(tokenInput->echoMode(), QLineEdit::Normal);
}

void TestMainWindow::testCustomBitrateControl() {
    auto comboBoxes = window_->findChildren<QComboBox*>();
    QComboBox *bitrateCombo = nullptr;
    for (auto *combo : comboBoxes) {
        if (combo->findText("Custom", Qt::MatchContains) >= 0) {
            bitrateCombo = combo;
            break;
        }
    }
    QVERIFY(bitrateCombo != nullptr);

    auto *customBitrate = window_->findChild<QSpinBox*>("customBitrateSpin");
    QVERIFY(customBitrate != nullptr);

    // Custom bitrate control should be disabled for default preset.
    QVERIFY(!customBitrate->isEnabled());

    const int customIndex = bitrateCombo->findText("Custom", Qt::MatchContains);
    QVERIFY(customIndex >= 0);
    bitrateCombo->setCurrentIndex(customIndex);

    QVERIFY(customBitrate->isEnabled());
    QVERIFY(customBitrate->value() >= 500);
}

void TestMainWindow::testAudioMeterExists() {
    auto *meter = window_->findChild<QProgressBar*>("audioMeter");
    QVERIFY(meter != nullptr);
    QCOMPARE(meter->minimum(), 0);
    QCOMPARE(meter->maximum(), 100);
}

void TestMainWindow::testAudioSourceMetersExist() {
    auto *primarySource = window_->findChild<QLabel*>("primaryAudioSourceLabel");
    auto *primaryMeter = window_->findChild<QProgressBar*>("primaryAudioMeter");
    auto *primaryLevel = window_->findChild<QLabel*>("primaryAudioLevelLabel");
    auto *micSource = window_->findChild<QLabel*>("microphoneAudioSourceLabel");
    auto *micMeter = window_->findChild<QProgressBar*>("microphoneAudioMeter");
    auto *micLevel = window_->findChild<QLabel*>("microphoneAudioLevelLabel");

    QVERIFY(primarySource != nullptr);
    QVERIFY(primaryMeter != nullptr);
    QVERIFY(primaryLevel != nullptr);
    QVERIFY(micSource != nullptr);
    QVERIFY(micMeter != nullptr);
    QVERIFY(micLevel != nullptr);
    QCOMPARE(primaryMeter->minimum(), 0);
    QCOMPARE(primaryMeter->maximum(), 100);
    QCOMPARE(micMeter->minimum(), 0);
    QCOMPARE(micMeter->maximum(), 100);
    QVERIFY(primarySource->text().contains("Primary"));
    QVERIFY(micSource->text().contains("Mic/input"));
}

void TestMainWindow::testConnectionHealthPanelExists() {
    auto *healthLabel = window_->findChild<QLabel*>("connectionHealthLabel");
    auto *mediaLabel = window_->findChild<QLabel*>("connectionMediaLabel");
    auto *systemLabel = window_->findChild<QLabel*>("systemResourceLabel");
    auto *issueLabel = window_->findChild<QLabel*>("connectionIssueLabel");

    QVERIFY(healthLabel != nullptr);
    QVERIFY(mediaLabel != nullptr);
    QVERIFY(systemLabel != nullptr);
    QVERIFY(issueLabel != nullptr);
    QVERIFY(healthLabel->text().contains("ICE"));
    QVERIFY(healthLabel->text().contains("Selected path"));
    QVERIFY(mediaLabel->text().contains("Codec"));
    QVERIFY(systemLabel->text().contains("System"));
    QVERIFY(systemLabel->text().contains("CPU"));
    QVERIFY(systemLabel->text().contains("RAM"));
    QVERIFY(issueLabel->text().contains("Drops/encode/video/audio send"));
}

void TestMainWindow::testEncoderStatusLabelExists() {
    auto *label = window_->findChild<QLabel*>("encoderStatusLabel");
    QVERIFY(label != nullptr);
    QVERIFY(label->text().contains("Active Encoder"));
}

void TestMainWindow::testShareLinkButtonsExist() {
    auto *copyButton = window_->findChild<QPushButton*>("shareCopyButton");
    auto *openButton = window_->findChild<QPushButton*>("shareOpenButton");
    QVERIFY(copyButton != nullptr);
    QVERIFY(openButton != nullptr);
    QVERIFY2(!copyButton->isEnabled(), "Copy needs a derivable link");
    QVERIFY2(openButton->isEnabled(), "Open works from the clipboard at any time");
    QVERIFY(window_->findChild<QLabel*>("shareStaleWarning") != nullptr);
    QVERIFY(window_->findChild<QLabel*>("shareLinkNotice") != nullptr);
}

void TestMainWindow::testFfmpegAdvancedControls() {
    auto *pathInput = window_->findChild<QLineEdit*>("ffmpegPathInput");
    auto *optionsInput = window_->findChild<QLineEdit*>("ffmpegOptionsInput");
    QVERIFY(pathInput != nullptr);
    QVERIFY(optionsInput != nullptr);
    selectH264(window_);
    QVERIFY(!pathInput->isEnabled());
    QVERIFY(!optionsInput->isEnabled());

    auto combos = window_->findChildren<QComboBox*>();
    QComboBox *encoderCombo = nullptr;
    int ffmpegIndex = -1;
    for (auto *combo : combos) {
        for (int i = 0; i < combo->count(); ++i) {
            if (combo->itemData(i).toString() == "ffmpeg_nvenc") {
                encoderCombo = combo;
                ffmpegIndex = i;
                break;
            }
        }
        if (encoderCombo) {
            break;
        }
    }

    QVERIFY(encoderCombo != nullptr);
    QVERIFY(ffmpegIndex >= 0);
    encoderCombo->setCurrentIndex(ffmpegIndex);
    QVERIFY(pathInput->isEnabled());
    QVERIFY(optionsInput->isEnabled());
}

void TestMainWindow::testCodecControls() {
    selectH264(window_);
    selectOffPacking(window_);
    auto *codecCombo = window_->findChild<QComboBox*>("codecSelect");
    auto *encoderCombo = window_->findChild<QComboBox*>("encoderSelect");
    auto *ffmpegPathInput = window_->findChild<QLineEdit*>("ffmpegPathInput");
    QVERIFY(codecCombo != nullptr);
    QVERIFY(encoderCombo != nullptr);
    QVERIFY(ffmpegPathInput != nullptr);
    QVERIFY(codecCombo->count() >= 4);
    QCOMPARE(codecCombo->currentData().toString(), QString("h264"));

    auto *alphaCheck = window_->findChild<QCheckBox*>("alphaWorkflowCheck");
    QVERIFY(alphaCheck != nullptr);
    QVERIFY(alphaCheck->isEnabled());
    QVERIFY(alphaCheck->text().contains("H.264"));

    const int qsvIndex = encoderCombo->findData("qsv");
    QVERIFY(qsvIndex >= 0);
    encoderCombo->setCurrentIndex(qsvIndex);
    // H.264 Quick Sync also needs the external encoder and a usable path field.
    QVERIFY(ffmpegPathInput->isEnabled());

    const int av1Index = codecCombo->findData("av1");
    QVERIFY(av1Index >= 0);
    codecCombo->setCurrentIndex(av1Index);
    QCOMPARE(encoderCombo->currentData().toString(), QString("qsv"));
    QVERIFY(ffmpegPathInput->isEnabled());
    QVERIFY(alphaCheck->isEnabled());
}

void TestMainWindow::testAlphaBackgroundControls() {
    selectH264(window_);
    selectOffPacking(window_);
    auto *codecCombo = window_->findChild<QComboBox*>("codecSelect");
    auto *alphaCheck = window_->findChild<QCheckBox*>("alphaWorkflowCheck");
    auto *modeCombo = window_->findChild<QComboBox*>("alphaBackgroundModeSelect");
    auto *colorButton = window_->findChild<QPushButton*>("alphaBackgroundColorButton");
    QVERIFY(codecCombo != nullptr);
    QVERIFY(alphaCheck != nullptr);
    QVERIFY(modeCombo != nullptr);
    QVERIFY(colorButton != nullptr);
    selectH264(window_);

    QVERIFY(modeCombo->findData("none") >= 0);
    QVERIFY(modeCombo->findData("chroma") >= 0);
    QVERIFY(modeCombo->findData("opaque") >= 0);
    QCOMPARE(modeCombo->currentData().toString(), QString("none"));
    QVERIFY(!colorButton->isEnabled());

    const int chromaIndex = modeCombo->findData("chroma");
    QVERIFY(chromaIndex >= 0);
    modeCombo->setCurrentIndex(chromaIndex);
    QVERIFY(colorButton->isEnabled());
    QVERIFY(colorButton->text().contains("#00FF00"));

    const int vp9Index = codecCombo->findData("vp9");
    QVERIFY(vp9Index >= 0);
    codecCombo->setCurrentIndex(vp9Index);
    alphaCheck->setChecked(true);
    QVERIFY(!modeCombo->isEnabled());
}

void TestMainWindow::testFfmpegAlphaStatusMessaging() {
    selectH264(window_);
    selectOffPacking(window_);
    auto *codecCombo = window_->findChild<QComboBox*>("codecSelect");
    auto *alphaCheck = window_->findChild<QCheckBox*>("alphaWorkflowCheck");
    auto *statusLabel = window_->findChild<QLabel*>("ffmpegStatusLabel");
    QVERIFY(codecCombo != nullptr);
    QVERIFY(alphaCheck != nullptr);
    QVERIFY(statusLabel != nullptr);
    selectH264(window_);

    const int vp9Index = codecCombo->findData("vp9");
    QVERIFY(vp9Index >= 0);
    codecCombo->setCurrentIndex(vp9Index);
    alphaCheck->setChecked(true);

    QTRY_VERIFY_WITH_TIMEOUT(!statusLabel->text().startsWith("Checking"), 8000);
    QVERIFY(statusLabel->text().contains("ffmpeg.exe", Qt::CaseInsensitive));
    QVERIFY(statusLabel->text().contains("VP9 alpha", Qt::CaseInsensitive) ||
            statusLabel->text().contains("alpha mask", Qt::CaseInsensitive));
    QVERIFY(statusLabel->text().contains("FFmpeg/libvpx", Qt::CaseInsensitive) ||
            statusLabel->text().contains("using", Qt::CaseInsensitive));

    auto *output = window_->findChild<QComboBox *>("outputSelect");
    QVERIFY(output != nullptr);
    output->setCurrentIndex(output->findData("udp"));
    QTRY_VERIFY_WITH_TIMEOUT(!statusLabel->text().startsWith("Checking"), 8000);
    QVERIFY(!statusLabel->text().contains("libvpx-vp9", Qt::CaseInsensitive));
    QVERIFY(!statusLabel->text().contains("alpha mask", Qt::CaseInsensitive));
    output->setCurrentIndex(output->findData("vdo"));

    const int h264Index = codecCombo->findData("h264");
    QVERIFY(h264Index >= 0);
    codecCombo->setCurrentIndex(h264Index);
    alphaCheck->setChecked(true);
    QTRY_VERIFY_WITH_TIMEOUT(!statusLabel->text().startsWith("Checking"), 8000);

    QVERIFY(!statusLabel->text().contains("Only needed", Qt::CaseInsensitive));
    QVERIFY(statusLabel->text().contains("VP9 alpha", Qt::CaseInsensitive) ||
            statusLabel->text().contains("libvpx-vp9", Qt::CaseInsensitive) ||
            statusLabel->text().contains("alpha mask", Qt::CaseInsensitive));

    const int av1Index = codecCombo->findData("av1");
    QVERIFY(av1Index >= 0);
    codecCombo->setCurrentIndex(av1Index);
    alphaCheck->setChecked(true);
    QTRY_VERIFY_WITH_TIMEOUT(!statusLabel->text().startsWith("Checking"), 8000);
    QVERIFY(!statusLabel->text().contains("libvpx-vp9", Qt::CaseInsensitive));
    QVERIFY(!statusLabel->text().contains("alpha mask", Qt::CaseInsensitive));
}

void TestMainWindow::testAlphaWorkflowMessaging() {
    selectH264(window_);
    selectOffPacking(window_);
    auto *codecCombo = window_->findChild<QComboBox*>("codecSelect");
    auto *alphaCheck = window_->findChild<QCheckBox*>("alphaWorkflowCheck");
    QVERIFY(codecCombo != nullptr);
    QVERIFY(alphaCheck != nullptr);

    const int vp9Index = codecCombo->findData("vp9");
    QVERIFY(vp9Index >= 0);
    QVERIFY(codecCombo->itemText(vp9Index).contains("legacy"));

    codecCombo->setCurrentIndex(vp9Index);
    QVERIFY(alphaCheck->isEnabled());
    QVERIFY(alphaCheck->text().contains("OBS alpha"));
    QVERIFY(alphaCheck->toolTip().contains("VDO.Ninja OBS plugin"));
    QVERIFY(alphaCheck->toolTip().contains("Native Receiver"));
    QVERIFY(alphaCheck->toolTip().contains("Browser viewers", Qt::CaseInsensitive));
    QVERIFY(codecCombo->toolTip().contains("transparency", Qt::CaseInsensitive));

    const int h264Index = codecCombo->findData("h264");
    QVERIFY(h264Index >= 0);
    codecCombo->setCurrentIndex(h264Index);
    QVERIFY(alphaCheck->isEnabled());
    QVERIFY(alphaCheck->text().contains("H.264"));
    QVERIFY(alphaCheck->toolTip().contains("VP9 alpha mask"));

    const int av1Index = codecCombo->findData("av1");
    QVERIFY(av1Index >= 0);
    codecCombo->setCurrentIndex(av1Index);
    QVERIFY(alphaCheck->text().contains("alpha-preserving"));
    QVERIFY(alphaCheck->toolTip().contains("use VP9"));
}

void TestMainWindow::testAlphaPackingDefaultsSbsAndRoundTrips() {
    selectSpoutSource(window_);
    auto *packingCombo = versus::ui::MainWindowTestAccess::alphaPackingSelect(*window_);
    QVERIFY(packingCombo != nullptr);

    QCOMPARE(packingCombo->count(), 2);
    QCOMPARE(packingCombo->itemText(0), QString("Off"));
    QCOMPARE(packingCombo->itemData(0).toString(), QString("none"));
    QCOMPARE(packingCombo->itemText(1),
             QString("Side-by-side horizontal (2x width, unpack at receiver)"));
    QCOMPARE(packingCombo->itemData(1).toString(), QString("side-by-side-horizontal"));
    QCOMPARE(packingCombo->currentIndex(), 1);
    QCOMPARE(packingCombo->currentData().toString(), QString("side-by-side-horizontal"));

    versus::video::EncoderConfig config =
        versus::ui::MainWindowTestAccess::buildEncoderConfigFromUi(*window_, 1920, 1080, 60, 12000);
    QCOMPARE(config.alphaPacking, versus::video::AlphaPacking::SideBySideHorizontal);

    packingCombo->setCurrentIndex(1);
    config = versus::ui::MainWindowTestAccess::buildEncoderConfigFromUi(*window_, 1920, 1080, 60, 12000);
    QCOMPARE(config.alphaPacking, versus::video::AlphaPacking::SideBySideHorizontal);

    const QString tooltip = packingCombo->toolTip();
    QVERIFY2(tooltip.contains("double width", Qt::CaseInsensitive),
             qPrintable(QString("The packing tooltip must state the doubled frame width: %1").arg(tooltip)));
    QVERIFY2(tooltip.contains("every viewer", Qt::CaseInsensitive),
             qPrintable(QString("The packing tooltip must state that every viewer sees the packed image: %1")
                            .arg(tooltip)));

    auto *alphaCheck = window_->findChild<QCheckBox*>("alphaWorkflowCheck");
    auto *alphaModeCombo = window_->findChild<QComboBox*>("alphaBackgroundModeSelect");
    auto *autoScaleCheck = versus::ui::MainWindowTestAccess::packedBitrateAutoScaleCheck(*window_);
    QVERIFY(alphaCheck != nullptr);
    QVERIFY(alphaModeCombo != nullptr);
    QVERIFY(autoScaleCheck != nullptr);

    packingCombo->setCurrentIndex(0);
    // The auto-scale toggle ships off, and is only reachable while packing is
    // on: overshooting a capped uplink degrades the whole link, so scaling must
    // never be implicit.
    QVERIFY(!autoScaleCheck->isChecked());
    QVERIFY(!autoScaleCheck->isEnabled());

    packingCombo->setCurrentIndex(1);
    QVERIFY(autoScaleCheck->isEnabled());
    QVERIFY(!alphaCheck->isEnabled());
    QVERIFY(!alphaModeCombo->isEnabled());

    // Packing and the dual-track alpha workflow are mutually exclusive. The
    // builder must clear enableAlpha, otherwise a redundant VP9 alpha track is
    // initialised alongside the packed primary.
    alphaCheck->setChecked(true);
    config = versus::ui::MainWindowTestAccess::buildEncoderConfigFromUi(*window_, 1920, 1080, 60, 12000);
    QCOMPARE(config.alphaPacking, versus::video::AlphaPacking::SideBySideHorizontal);
    QVERIFY(!config.enableAlpha);

    packingCombo->setCurrentIndex(0);
    QVERIFY(alphaCheck->isEnabled());
    QVERIFY(!autoScaleCheck->isEnabled());
}

void TestMainWindow::testPackedBitrateAutoScaleAppliesAndClamps() {
    selectSpoutSource(window_);
    auto *packingCombo = versus::ui::MainWindowTestAccess::alphaPackingSelect(*window_);
    auto *autoScaleCheck = versus::ui::MainWindowTestAccess::packedBitrateAutoScaleCheck(*window_);
    auto *bitrateCombo = window_->findChild<QComboBox*>("bitrateSelect");
    auto *customBitrate = versus::ui::MainWindowTestAccess::wheelContractSpinBox(
        *window_, QStringLiteral("customBitrateSpin"));
    QVERIFY(packingCombo != nullptr);
    QVERIFY(autoScaleCheck != nullptr);
    QVERIFY(bitrateCombo != nullptr);
    QVERIFY(customBitrate != nullptr);

    // The toggle is what scales the bitrate, and it ships off: with packing on
    // but the toggle clear, the selected preset reaches the encoder unchanged.
    QCOMPARE(versus::ui::MainWindowTestAccess::selectedBitrateKbps(*window_), 12000);
    packingCombo->setCurrentIndex(1);
    QCOMPARE(versus::ui::MainWindowTestAccess::selectedBitrateKbps(*window_), 12000);

    autoScaleCheck->setChecked(true);
    QCOMPARE(versus::ui::MainWindowTestAccess::selectedBitrateKbps(*window_), 18000);

    // The custom bitrate field stays authoritative as the pre-scale value, and
    // the scaled result is clamped to the range that field accepts instead of
    // silently exceeding the uplink the user configured.
    const int customIndex = bitrateCombo->findData(-1);
    QVERIFY(customIndex >= 0);
    bitrateCombo->setCurrentIndex(customIndex);
    customBitrate->setValue(40000);
    QCOMPARE(customBitrate->value(), 40000);
    QCOMPARE(versus::ui::MainWindowTestAccess::selectedBitrateKbps(*window_),
             customBitrate->maximum());
    QCOMPARE(customBitrate->value(), 40000);
}

void TestMainWindow::testPackedAlphaShoulderClampControl() {
    using Access = versus::ui::MainWindowTestAccess;
    selectSpoutSource(window_);
    auto *clamp = window_->findChild<QCheckBox *>(QStringLiteral("packedAlphaShoulderClampCheck"));
    QVERIFY2(clamp != nullptr, "The Mask Shoulder control needs a stable object name");
    auto *packing = Access::alphaPackingSelect(*window_);
    QVERIFY(packing != nullptr);

    // Opt-in: the repair is off on a fresh install, and packing is on by
    // default, so the box is offered rather than greyed out.
    QVERIFY2(!clamp->isChecked(), "The mask shoulder repair ships off");
    QCOMPARE(packing->currentData().toString(), QStringLiteral("side-by-side-horizontal"));
    QVERIFY2(clamp->isEnabled(), "Packing is on by default, so the live clamp must be reachable");

    // The tooltip must not promise more than one particle layer, and must name
    // the global lift that brightens legitimate translucent alpha.
    const QString tooltip = clamp->toolTip();
    QVERIFY2(tooltip.contains(QStringLiteral("one"), Qt::CaseInsensitive),
             qPrintable(QStringLiteral("The tooltip must say single-layer: %1").arg(tooltip)));
    QVERIFY2(tooltip.contains(QStringLiteral("stacked"), Qt::CaseInsensitive),
             qPrintable(QStringLiteral("The tooltip must say stacked layers still erode: %1")
                            .arg(tooltip)));
    QVERIFY2(tooltip.contains(QStringLiteral("188")),
             qPrintable(QStringLiteral("The tooltip must name the alpha ceiling: %1").arg(tooltip)));

    // The control follows packing: it only changes the packed mask.
    packing->setCurrentIndex(packing->findData(QStringLiteral("none")));
    QVERIFY2(!clamp->isEnabled(), "Without packing there is no packed mask to repair");
    packing->setCurrentIndex(packing->findData(QStringLiteral("side-by-side-horizontal")));
    QVERIFY(clamp->isEnabled());

    // The choice reaches the persisted key, and a relaunch restores it.
    QSettings settings = presets::uiSettings();
    clamp->setChecked(true);
    QCoreApplication::processEvents();
    settings.sync();
    QCOMPARE(settings.value(QStringLiteral("video/packedAlphaShoulderClamp")).toBool(), true);

    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);
    clamp = window_->findChild<QCheckBox *>(QStringLiteral("packedAlphaShoulderClampCheck"));
    QVERIFY(clamp != nullptr);
    QVERIFY2(clamp->isChecked(), "A saved mask shoulder choice must survive a relaunch");

    // Reset returns the control and the saved key to the opt-in default.
    QVERIFY(Access::resetPersistedSettingsToDefaults(*window_));
    QVERIFY2(!clamp->isChecked(), "Reset must clear the mask shoulder repair");
    settings.sync();
    QCOMPARE(settings.value(QStringLiteral("video/packedAlphaShoulderClamp")).toBool(), false);
}

void TestMainWindow::testAlphaPackingForcesNoBackgroundCompositing() {
    selectSpoutSource(window_);
    auto *packingCombo = versus::ui::MainWindowTestAccess::alphaPackingSelect(*window_);
    auto *backgroundCombo = window_->findChild<QComboBox*>("alphaBackgroundModeSelect");
    auto *alphaCheck = window_->findChild<QCheckBox*>("alphaWorkflowCheck");
    QVERIFY(packingCombo != nullptr);
    QVERIFY(backgroundCombo != nullptr);
    QVERIFY(alphaCheck != nullptr);

    const int chromaIndex = backgroundCombo->findData(QStringLiteral("chroma"));
    QVERIFY(chromaIndex >= 0);

    // The reachable defect state: a background fill was chosen for the
    // dual-track workflow, the alpha checkbox is clear, and packing is on (or
    // the app was relaunched with both persisted). Turning packing on only
    // *disables* the background combo, so its persisted value is still chroma.
    alphaCheck->setChecked(false);
    backgroundCombo->setCurrentIndex(chromaIndex);
    packingCombo->setCurrentIndex(0);
    QCoreApplication::processEvents();

    // Packing off: the user's background choice must reach the config
    // unchanged, because with packing off nothing neutralises compositing.
    versus::video::EncoderConfig config =
        versus::ui::MainWindowTestAccess::buildEncoderConfigFromUi(*window_, 1920, 1080, 60, 12000);
    QVERIFY(!config.enableAlpha);
    QCOMPARE(config.alphaPacking, versus::video::AlphaPacking::None);
    QCOMPARE(config.alphaBackgroundMode, versus::video::AlphaBackgroundMode::Chroma);

    // Packing on: the built config must not claim a background mode. The
    // compositor runs exactly when alphaBackgroundMode != None && !enableAlpha,
    // which is the state packing forces, and it writes pixel[3] = 255 on every
    // pixel - so leaving chroma here ships a fully opaque packed stream and
    // destroys the transparency packing exists to carry.
    packingCombo->setCurrentIndex(1);
    QCoreApplication::processEvents();
    config = versus::ui::MainWindowTestAccess::buildEncoderConfigFromUi(
        *window_, 1920, 1080, 60, 12000);
    QCOMPARE(config.alphaPacking, versus::video::AlphaPacking::SideBySideHorizontal);
    QVERIFY(!config.enableAlpha);
    QCOMPARE(config.alphaBackgroundMode, versus::video::AlphaBackgroundMode::None);

    // The clamp is confined to the built config: the persisted choice stays put
    // so it applies again the moment packing is switched off.
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.sync();
    QCOMPARE(settings.value("video/alphaBackgroundMode").toString(), QStringLiteral("chroma"));

    packingCombo->setCurrentIndex(0);
    QCoreApplication::processEvents();
    config = versus::ui::MainWindowTestAccess::buildEncoderConfigFromUi(
        *window_, 1920, 1080, 60, 12000);
    QCOMPARE(config.alphaBackgroundMode, versus::video::AlphaBackgroundMode::Chroma);
}

void TestMainWindow::testSendPacingCheckboxExistsAndDefaultsOff() {
    auto *sendPacing = window_->findChild<QCheckBox *>("sendPacingCheck");
    QVERIFY2(sendPacing != nullptr, "The operator needs a reachable send-pacing toggle");
    QVERIFY2(!sendPacing->isChecked(),
             "Send pacing ships off: it trades a little extra latency for smoother bursts");
    QVERIFY2(sendPacing->isEnabled(),
             "A fresh H.264 window must offer the send-pacing toggle");

    const QString tooltip = sendPacing->toolTip();
    QVERIFY2(tooltip.contains("bitrate", Qt::CaseInsensitive),
             qPrintable(QString("The tooltip must state that pacing does not reduce the bitrate: %1")
                            .arg(tooltip)));
    QVERIFY2(tooltip.contains("audio", Qt::CaseInsensitive),
             qPrintable(QString("The tooltip must state that audio is unaffected: %1").arg(tooltip)));
}

void TestMainWindow::testSendPacingQueueBoundControlExistsAndDefaultsToTodaysValue() {
    auto *bound = window_->findChild<QSpinBox *>("sendPacingQueueSpin");
    QVERIFY2(bound != nullptr, "The operator needs a reachable latency-bound control beside the toggle");
    QVERIFY(bound->isEnabled());

    // The default must be today's behaviour, read from the policy rather than
    // written out again: an operator who never touches this must pace exactly as
    // every session did before the control existed.
    const int expected = static_cast<int>(versus::webrtc::kSendPacingMaxQueueSeconds * 1000.0);
    QCOMPARE(bound->value(), expected);

    // Same placement rule as the toggle it belongs to: the trade is only settable
    // during a stream if it lives outside the collapsed advanced panel.
    QWidget *advancedPanel = versus::ui::MainWindowTestAccess::advancedPanel(*window_);
    QVERIFY(advancedPanel != nullptr);
    QVERIFY2(!advancedPanel->isAncestorOf(bound),
             "The latency bound must not live in the collapsible advanced panel");

    // A non-default value survives a restart, and an out-of-range stored value is
    // clamped on the way in rather than silently kept on disk.
    bound->setValue(expected * 2);
    QCoreApplication::processEvents();
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.sync();
    QCOMPARE(settings.value("video/sendPacingQueueMs").toInt(), expected * 2);

    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);
    bound = window_->findChild<QSpinBox *>("sendPacingQueueSpin");
    QVERIFY(bound != nullptr);
    QCOMPARE(bound->value(), expected * 2);
}

void TestMainWindow::testSendPacingQueueBoundControlFollowsCodecSupport() {
    auto *bound = window_->findChild<QSpinBox *>("sendPacingQueueSpin");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    QVERIFY(bound != nullptr);
    QVERIFY(codec != nullptr);

    // The bound is a parameter of the pacer, so a codec with no pacer has nothing
    // for it to bound. Disabled-with-a-reason, not a silently inert control.
    const int vp9Index = codec->findData(QStringLiteral("vp9"));
    QVERIFY2(vp9Index >= 0, "The codec selector no longer offers VP9");
    codec->setCurrentIndex(vp9Index);
    QCoreApplication::processEvents();
    QVERIFY2(!bound->isEnabled(), "VP9 is never paced, so the bound control must be disabled");
    QVERIFY2(bound->toolTip().contains("VP9"),
             qPrintable(QString("The disabled control must say why: %1").arg(bound->toolTip())));

    const int h264Index = codec->findData(QStringLiteral("h264"));
    QVERIFY(h264Index >= 0);
    codec->setCurrentIndex(h264Index);
    QCoreApplication::processEvents();
    QVERIFY2(bound->isEnabled(), "A paceable codec must offer the latency bound");
}

void TestMainWindow::testSendPacingQueueBoundControlReachesTheEngine() {
    // Every other case in this file builds the window with a null core, so the
    // spin box's own `connect` is the one link nothing has ever exercised: the
    // control would save the new bound and the engine would never hear it, and
    // no assertion would fail. So this one builds a real core and reads the
    // bound back off the app.
    versus::app::VersusApp core;

    // 150 ms is neither the default nor the spin box's minimum, so a wiring bug
    // that pushed a constant would not land on it by accident.
    const int requested = 150;
    QVERIFY(requested != static_cast<int>(versus::webrtc::kSendPacingMaxQueueSeconds * 1000.0));

    auto *window = new versus::ui::MainWindow(&core);
    auto *bound = window->findChild<QSpinBox *>("sendPacingQueueSpin");
    QVERIFY(bound != nullptr);

    bound->setValue(requested);
    QCoreApplication::processEvents();
    QCOMPARE(core.sendPacingMaxQueueMs(), requested);

    // And the reverse direction cannot be a stub that always returns the
    // request: a second, different value has to arrive too.
    bound->setValue(requested + 25);
    QCoreApplication::processEvents();
    QCOMPARE(core.sendPacingMaxQueueMs(), requested + 25);

    delete window;
}

void TestMainWindow::testSendPacingCheckboxPersistsAcrossRestart() {
    auto *sendPacing = window_->findChild<QCheckBox *>("sendPacingCheck");
    QVERIFY(sendPacing != nullptr);
    QVERIFY(!sendPacing->isChecked());

    sendPacing->setChecked(true);
    QCoreApplication::processEvents();
    QVERIFY(sendPacing->isChecked());

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.sync();
    QCOMPARE(settings.value("video/sendPacing").toBool(), true);

    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);

    sendPacing = window_->findChild<QCheckBox *>("sendPacingCheck");
    QVERIFY(sendPacing != nullptr);
    QVERIFY2(sendPacing->isChecked(), "A saved on must come back on after a restart");
    QVERIFY(sendPacing->isEnabled());
}

void TestMainWindow::testSendPacingIsExemptFromTheConfigControlsGate() {
    auto *sendPacing = window_->findChild<QCheckBox *>("sendPacingCheck");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    QVERIFY(sendPacing != nullptr);
    QVERIFY(codec != nullptr);

    // Placement is part of reachability. The advanced panel is collapsed by
    // default (ui/advancedVisible defaults false) and its expand control is
    // disabled for the whole live session, so a toggle parked inside it could
    // not be reached during a stream -- exactly when an operator needs to turn
    // pacing on. Pin it outside the panel, and pin that it stays visible while
    // the panel is collapsed, so the move cannot silently regress.
    QWidget *advancedPanel = versus::ui::MainWindowTestAccess::advancedPanel(*window_);
    QVERIFY(advancedPanel != nullptr);
    QVERIFY2(!advancedPanel->isAncestorOf(sendPacing),
             "The send-pacing toggle must not live in the collapsible advanced panel");

    auto *advancedToggle = versus::ui::MainWindowTestAccess::advancedToggle(*window_);
    QVERIFY(advancedToggle != nullptr);
    advancedToggle->setChecked(false);
    QCoreApplication::processEvents();
    QVERIFY2(!advancedPanel->isVisibleTo(window_),
             "Advanced settings must be collapsed for this visibility check to mean anything");
    QVERIFY2(sendPacing->isVisibleTo(window_),
             "With advanced settings collapsed the toggle must stay visible: the main form "
             "holding GO LIVE cannot be collapsed or disabled");

    // The exact state onGoLiveClicked() leaves behind: setConfigControlsEnabled(
    // false) on the "Starting..." path and again once isLive_ is set. Codec and
    // resolution controls lock for the whole live session because changing them
    // mid-stream is disruptive; pacing is live-settable by design (Task 4
    // installs a pacer into the running chain), so an operator must be able to
    // turn it on while streaming. Inheriting the config lock here - the rule
    // this case replaces - made the feature's headline use case unreachable.
    versus::ui::MainWindowTestAccess::setLive(*window_, true);
    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, false);

    for (const QString &codecValue :
         {QStringLiteral("h264"), QStringLiteral("h265"), QStringLiteral("av1")}) {
        const int index = codec->findData(codecValue);
        QVERIFY(index >= 0);
        codec->setCurrentIndex(index);
        QCoreApplication::processEvents();
        QCOMPARE(codec->currentData().toString(), codecValue);
        QVERIFY2(sendPacing->isEnabled(),
                 qPrintable(QString("%1 is paced by WebRtcClient, so the toggle must stay "
                                    "clickable while live with the config controls locked")
                                .arg(codecValue)));
    }

    // Enabled-looking is not enough: the click must reach the handler while the
    // session is live and the config controls are locked.
    const bool wasChecked = sendPacing->isChecked();
    sendPacing->click();
    QCoreApplication::processEvents();
    QVERIFY2(sendPacing->isChecked() != wasChecked,
             "Clicking the toggle mid-stream must flip it, not silently no-op");
    sendPacing->click();
    QCoreApplication::processEvents();
    QCOMPARE(sendPacing->isChecked(), wasChecked);

    // The exemption is about the config lock alone and must not weaken the VP9
    // rule: VP9 has no packetizer chain to attach a pacer to, so the toggle
    // stays disabled for it even with the config controls unlocked.
    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, true);
    const int vp9Index = codec->findData(QStringLiteral("vp9"));
    QVERIFY(vp9Index >= 0);
    codec->setCurrentIndex(vp9Index);
    QCoreApplication::processEvents();
    QCOMPARE(codec->currentData().toString(), QStringLiteral("vp9"));
    QVERIFY2(!sendPacing->isEnabled(),
             "VP9 is never paced, so no exemption from the config lock can enable this toggle");

    // And back on a paceable codec with the controls locked again - the live,
    // locked state - it is clickable once more.
    const int h264Index = codec->findData(QStringLiteral("h264"));
    QVERIFY(h264Index >= 0);
    codec->setCurrentIndex(h264Index);
    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, false);
    QCoreApplication::processEvents();
    QVERIFY2(sendPacing->isEnabled(),
             "Returning to H.264 mid-stream must offer the toggle again");

    versus::ui::MainWindowTestAccess::setLive(*window_, false);
    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, true);
}

void TestMainWindow::testTogglingSendPacingWithoutACoreDoesNotCrash() {
    // Every window in this suite is built over a null core, and onStatsTimer
    // short-circuits on !core_, so this pins the toggle's own guard rather than
    // a stats path that never runs here.
    auto *sendPacing = window_->findChild<QCheckBox *>("sendPacingCheck");
    QVERIFY(sendPacing != nullptr);

    sendPacing->setChecked(true);
    QCoreApplication::processEvents();
    QVERIFY2(sendPacing->isChecked(), "Toggling with no core must not crash or bounce back");
    QVERIFY(sendPacing->isEnabled());

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.sync();
    QCOMPARE(settings.value("video/sendPacing").toBool(), true);

    sendPacing->setChecked(false);
    QCoreApplication::processEvents();
    QVERIFY2(!sendPacing->isChecked(), "Toggling back with no core must stick as well");
    settings.sync();
    QCOMPARE(settings.value("video/sendPacing").toBool(), false);
}

void TestMainWindow::testOperatorLabelMentionsThePacerOnlyWhenPacingIsInEffect() {
    auto *issueLabel = window_->findChild<QLabel *>("connectionIssueLabel");
    QVERIFY(issueLabel != nullptr);

    versus::app::ConnectionHealth quiet;
    versus::ui::MainWindowTestAccess::updateHealth(*window_, quiet);
    QVERIFY2(!issueLabel->text().contains(QStringLiteral("Pacer:")),
             qPrintable(QString("Pacing off must not grow the health line: %1").arg(issueLabel->text())));

    versus::app::ConnectionHealth paced;
    paced.sendPacingEnabled = true;
    paced.sendPacingActive = true;
    paced.pacerQueuedBytes = 4096;
    paced.pacerOverflowPackets = 3;
    versus::ui::MainWindowTestAccess::updateHealth(*window_, paced);
    const QString pacedText = issueLabel->text();
    QVERIFY2(pacedText.contains(QStringLiteral("Pacer:")),
             qPrintable(QString("A genuinely paced session must show its queue: %1").arg(pacedText)));
    QVERIFY2(pacedText.contains(QStringLiteral("4096 B queued")),
             qPrintable(QString("The queue depth must be the real one: %1").arg(pacedText)));
    QVERIFY2(pacedText.contains(QStringLiteral("3 unpaced")),
             qPrintable(QString("The overflow count must be the real one: %1").arg(pacedText)));
    // A non-zero unpaced count with a queue still backing up means the pacer is
    // releasing packets unpaced right now - a real degradation, so the line must
    // not stay dim.
    QVERIFY2(issueLabel->styleSheet().contains(QStringLiteral("#f0b84d")),
             qPrintable(QString("A pacer holding a backlog while releasing unpaced must take the "
                                "failure colour, not stay dim: %1")
                            .arg(issueLabel->styleSheet())));

    // The healthy active pacer, for contrast: nothing queued, so no yellow.
    versus::app::ConnectionHealth pacedHealthy;
    pacedHealthy.sendPacingEnabled = true;
    pacedHealthy.sendPacingActive = true;
    pacedHealthy.pacerQueuedBytes = 0;
    pacedHealthy.pacerOverflowPackets = 0;
    versus::ui::MainWindowTestAccess::updateHealth(*window_, pacedHealthy);
    QVERIFY2(issueLabel->text().contains(QStringLiteral("Pacer:")),
             "An active pacer with nothing queued still reports its queue");
    QVERIFY2(issueLabel->styleSheet().contains(QStringLiteral("#89a2ba")),
             qPrintable(QString("A pacer that never gave up must not colour the line like a failure: %1")
                            .arg(issueLabel->styleSheet())));
}

// The overflow count is cumulative for the life of a pacer, which belongs to a
// transport generation. Colouring on it would therefore latch the health line
// yellow for the rest of the generation after a single keyframe burst -- and the
// plan is explicit that overflow is a diagnosability signal, not a loss signal.
// So this pins the negative: draining the backlog returns the line to its dim
// colour even though the overflow count is unchanged.
void TestMainWindow::testOperatorLabelColourDoesNotLatchOnCumulativeOverflow() {
    auto *issueLabel = window_->findChild<QLabel *>("connectionIssueLabel");
    QVERIFY(issueLabel != nullptr);

    // A burst has been released unpaced and the queue is still draining.
    versus::app::ConnectionHealth bursting;
    bursting.sendPacingEnabled = true;
    bursting.sendPacingActive = true;
    bursting.pacerQueuedBytes = 4096;
    bursting.pacerOverflowPackets = 3;
    versus::ui::MainWindowTestAccess::updateHealth(*window_, bursting);
    QVERIFY2(issueLabel->styleSheet().contains(QStringLiteral("#f0b84d")),
             "A pacer currently holding a backlog is worth the failure colour");

    // The same generation, later: the queue has drained, but overflowPackets is
    // cumulative and is still 3. Colouring on it would keep this yellow forever.
    versus::app::ConnectionHealth drained = bursting;
    drained.pacerQueuedBytes = 0;
    versus::ui::MainWindowTestAccess::updateHealth(*window_, drained);
    QCOMPARE(drained.pacerOverflowPackets, bursting.pacerOverflowPackets);
    QVERIFY2(issueLabel->text().contains(QStringLiteral("3 unpaced")),
             qPrintable(QString("The cumulative count is still reported as history: %1")
                            .arg(issueLabel->text())));
    QVERIFY2(issueLabel->styleSheet().contains(QStringLiteral("#89a2ba")),
             qPrintable(QString("A drained queue must clear the colour: the overflow count is "
                                "cumulative, so a colour that latched on it would stay yellow for "
                                "the whole transport generation. Got: %1")
                            .arg(issueLabel->styleSheet())));
}

// pacerSendFailures is the only transport-failure count the pacer observes, and
// with pacing on it is the counter that moves where videoSendFailures does not:
// a failed release inside drain has no app-level caller at all. It is therefore
// reported and coloured on its own rather than being left implicit.
void TestMainWindow::testOperatorLabelReportsPacerSendFailures() {
    auto *issueLabel = window_->findChild<QLabel *>("connectionIssueLabel");
    QVERIFY(issueLabel != nullptr);

    // The healthy case stays compact: no failures, so no failures clause.
    versus::app::ConnectionHealth quietPacer;
    quietPacer.sendPacingEnabled = true;
    quietPacer.sendPacingActive = true;
    quietPacer.pacerQueuedBytes = 0;
    versus::ui::MainWindowTestAccess::updateHealth(*window_, quietPacer);
    QVERIFY2(!issueLabel->text().contains(QStringLiteral("send failures")),
             qPrintable(QString("A healthy pacer must not print a send-failure clause: %1")
                            .arg(issueLabel->text())));
    QVERIFY2(issueLabel->styleSheet().contains(QStringLiteral("#89a2ba")),
             "No failure, no colour");

    // A failed send is a real failure whenever it happened, so it colours the line
    // even with the queue empty.
    versus::app::ConnectionHealth failingPacer = quietPacer;
    failingPacer.pacerSendFailures = 2;
    versus::ui::MainWindowTestAccess::updateHealth(*window_, failingPacer);
    QVERIFY2(issueLabel->text().contains(QStringLiteral("2 send failures")),
             qPrintable(QString("The pacer's own failure count must be visible: %1")
                            .arg(issueLabel->text())));
    QVERIFY2(issueLabel->styleSheet().contains(QStringLiteral("#f0b84d")),
             qPrintable(QString("A failed send must take the failure colour: %1")
                            .arg(issueLabel->styleSheet())));

    // Still gated on the effect flag: a stale count from an inactive pacer is not
    // a failure of anything running.
    versus::app::ConnectionHealth inactiveWithFailures = failingPacer;
    inactiveWithFailures.sendPacingActive = false;
    versus::ui::MainWindowTestAccess::updateHealth(*window_, inactiveWithFailures);
    QVERIFY2(!issueLabel->text().contains(QStringLiteral("send failures")),
             qPrintable(QString("No pacer is running, so its counters are not reported: %1")
                            .arg(issueLabel->text())));
    QVERIFY2(issueLabel->styleSheet().contains(QStringLiteral("#89a2ba")),
             qPrintable(QString("An inactive pacer must not colour the line: %1")
                            .arg(issueLabel->styleSheet())));
}

void TestMainWindow::testSendPacingDisabledForVp9WithAStatedReason() {
    auto *sendPacing = window_->findChild<QCheckBox *>("sendPacingCheck");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    QVERIFY(sendPacing != nullptr);
    QVERIFY(codec != nullptr);

    const int vp9Index = codec->findData(QStringLiteral("vp9"));
    QVERIFY(vp9Index >= 0);
    codec->setCurrentIndex(vp9Index);
    QCoreApplication::processEvents();
    QCOMPARE(codec->currentData().toString(), QStringLiteral("vp9"));
    QVERIFY2(!sendPacing->isEnabled(),
             "VP9 has no packetizer chain to attach a pacer to, so it can never be paced");
    const QString vp9Tooltip = sendPacing->toolTip();
    QVERIFY2(vp9Tooltip.contains(QStringLiteral("VP9")),
             qPrintable(QString("The disabled toggle must say why: %1").arg(vp9Tooltip)));
    QVERIFY2(vp9Tooltip.contains("paced", Qt::CaseInsensitive),
             qPrintable(QString("...and that VP9 is never paced: %1").arg(vp9Tooltip)));

    // WebRtcClient's one codec gate declines VP9 and nothing else, so the UI
    // must not invent a narrower rule: H.265 and AV1 chains both get a pacer,
    // and disabling the toggle for them would be a second, divergent gate.
    for (const QString &codecValue : {QStringLiteral("h265"), QStringLiteral("av1")}) {
        const int index = codec->findData(codecValue);
        QVERIFY(index >= 0);
        codec->setCurrentIndex(index);
        QCoreApplication::processEvents();
        QCOMPARE(codec->currentData().toString(), codecValue);
        QVERIFY2(sendPacing->isEnabled(),
                 qPrintable(QString("%1 is paced by WebRtcClient, so the toggle must stay enabled")
                                .arg(codecValue)));
    }

    const int h264Index = codec->findData(QStringLiteral("h264"));
    QVERIFY(h264Index >= 0);
    codec->setCurrentIndex(h264Index);
    QCoreApplication::processEvents();
    QVERIFY2(sendPacing->isEnabled(), "H.264 must offer pacing again");
    QVERIFY(!sendPacing->toolTip().contains(QStringLiteral("VP9")));
}

void TestMainWindow::testSendPacingPersistedOnSurvivesTheVp9Detour() {
    auto *sendPacing = window_->findChild<QCheckBox *>("sendPacingCheck");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    QVERIFY(sendPacing != nullptr);
    QVERIFY(codec != nullptr);

    sendPacing->setChecked(true);
    QCoreApplication::processEvents();
    QVERIFY(sendPacing->isChecked());

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    settings.sync();
    QCOMPARE(settings.value("video/sendPacing").toBool(), true);

    // The operator now switches to VP9, which refuses pacing. A disabled-but-
    // checked toggle would claim pacing is on while nothing is paced - the
    // silent no-op this plan exists to remove.
    const int vp9Index = codec->findData(QStringLiteral("vp9"));
    QVERIFY(vp9Index >= 0);
    codec->setCurrentIndex(vp9Index);
    QCoreApplication::processEvents();
    QCOMPARE(codec->currentData().toString(), QStringLiteral("vp9"));
    QVERIFY2(!sendPacing->isChecked(),
             "A disabled toggle must not still read as on: VP9 refuses pacing outright");
    QVERIFY(!sendPacing->isEnabled());
    QVERIFY2(sendPacing->toolTip().contains("takes effect", Qt::CaseInsensitive),
             qPrintable(QString("The tooltip must promise the saved choice takes effect later: %1")
                            .arg(sendPacing->toolTip())));

    // The stored value must survive the detour rather than being clobbered by
    // the codec switch.
    settings.sync();
    QCOMPARE(settings.value("video/sendPacing").toBool(), true);

    // ...and switching back restores it with no re-ticking by hand.
    const int h264Index = codec->findData(QStringLiteral("h264"));
    QVERIFY(h264Index >= 0);
    codec->setCurrentIndex(h264Index);
    QCoreApplication::processEvents();
    QVERIFY2(sendPacing->isChecked(),
             "Returning to a paced codec must restore the persisted on-state");
    QVERIFY(sendPacing->isEnabled());
}

void TestMainWindow::testOperatorLabelOmitsPacerStatsWhenRequestedButNotInEffect() {
    // Pacing requested but not in effect (a VP9 transport): reporting the
    // pacer's counters here would print "Pacer: 0 B queued, 0 unpaced", which
    // reads as pacing on and healthy when nothing is paced at all.
    auto *issueLabel = window_->findChild<QLabel *>("connectionIssueLabel");
    QVERIFY(issueLabel != nullptr);

    versus::app::ConnectionHealth requestedOnly;
    requestedOnly.sendPacingEnabled = true;
    requestedOnly.sendPacingActive = false;
    versus::ui::MainWindowTestAccess::updateHealth(*window_, requestedOnly);
    QVERIFY2(!issueLabel->text().contains(QStringLiteral("Pacer:")),
             qPrintable(QString("Requested but inactive pacing must print no pacer line: %1")
                            .arg(issueLabel->text())));
    QVERIFY2(!issueLabel->text().contains(QStringLiteral("0 B queued")),
             qPrintable(QString("A zeroed pacer line reads as healthy pacing: %1")
                            .arg(issueLabel->text())));

    // The gate is the effect flag, not the counters: even a non-zero queue is
    // not reported when no pacer is running.
    versus::app::ConnectionHealth requestedOnlyWithCounters;
    requestedOnlyWithCounters.sendPacingEnabled = true;
    requestedOnlyWithCounters.sendPacingActive = false;
    requestedOnlyWithCounters.pacerQueuedBytes = 4096;
    requestedOnlyWithCounters.pacerOverflowPackets = 7;
    versus::ui::MainWindowTestAccess::updateHealth(*window_, requestedOnlyWithCounters);
    QVERIFY2(!issueLabel->text().contains(QStringLiteral("Pacer:")),
             qPrintable(QString("No pacer is running, so no pacer line belongs here: %1")
                            .arg(issueLabel->text())));
    QVERIFY(!issueLabel->text().contains(QStringLiteral("4096")));
}

void TestMainWindow::testConnectionPresetBarDefaultsToSixSlots()
{
    int visible = 0;
    for (auto *button : window_->findChildren<QPushButton *>()) {
        if (!button->objectName().startsWith(QStringLiteral("connectionPresetSlot"))) continue;
        if (button->isHidden()) continue;
        ++visible;
        QCOMPARE(button->text(), QStringLiteral("Empty"));
    }
    QCOMPARE(visible, presets::kDefaultConnectionSlots);

    auto *add = window_->findChild<QPushButton *>(QStringLiteral("connectionPresetAddSlots"));
    QVERIFY(add != nullptr);
    QVERIFY(add->isHidden());
}

void TestMainWindow::testConnectionPresetSaveAndApplyRestoresFields()
{
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    auto *room = window_->findChild<QLineEdit *>(QStringLiteral("roomInput"));
    auto *password = window_->findChild<QLineEdit *>(QStringLiteral("passwordInput"));
    auto *label = window_->findChild<QLineEdit *>(QStringLiteral("streamLabelInput"));
    auto *audio = window_->findChild<QComboBox *>(QStringLiteral("audioSourceSelect"));
    auto *mic = window_->findChild<QCheckBox *>(QStringLiteral("includeMicrophoneCheck"));
    QVERIFY(stream && room && password && label && audio && mic);

    stream->setText(QStringLiteral("NINJATEST2"));
    room->setText(QStringLiteral("PixiMeatTest1"));
    password->setText(QStringLiteral("p+1 secret"));
    label->setText(QStringLiteral("Collab"));
    const int noneIndex = audio->findData(QStringLiteral("none"));
    QVERIFY(noneIndex >= 0);
    audio->setCurrentIndex(noneIndex);
    mic->setChecked(true);

    versus::ui::MainWindowTestAccess::saveConnectionPresetAs(*window_, 0, QStringLiteral("Alice"));
    QCOMPARE(versus::ui::MainWindowTestAccess::activeConnectionSlot(*window_), 0);

    stream->setText(QStringLiteral("other"));
    room->setText(QStringLiteral("other"));
    password->setText(QString());
    label->clear();
    audio->setCurrentIndex(0);
    mic->setChecked(false);

    versus::ui::MainWindowTestAccess::applyConnectionPreset(*window_, 0);
    QCOMPARE(stream->text(), QStringLiteral("NINJATEST2"));
    QCOMPARE(room->text(), QStringLiteral("PixiMeatTest1"));
    QCOMPARE(password->text(), QStringLiteral("p+1 secret"));
    QCOMPARE(label->text(), QStringLiteral("Collab"));
    QCOMPARE(audio->currentData().toString(), QStringLiteral("none"));
    QVERIFY(mic->isChecked());
}

void TestMainWindow::testConnectionPresetApplyResetsPasswordReveal()
{
    auto *password = window_->findChild<QLineEdit *>(QStringLiteral("passwordInput"));
    auto *reveal = window_->findChild<QPushButton *>(QStringLiteral("passwordRevealButton"));
    QVERIFY(password && reveal);

    password->setText(QStringLiteral("secret"));
    versus::ui::MainWindowTestAccess::saveConnectionPresetAs(*window_, 0, QStringLiteral("Alice"));

    reveal->setChecked(true);
    QCOMPARE(password->echoMode(), QLineEdit::Normal);

    versus::ui::MainWindowTestAccess::applyConnectionPreset(*window_, 0);
    QCOMPARE(password->echoMode(), QLineEdit::Password);
    QVERIFY(!reveal->isChecked());
}

void TestMainWindow::testConnectionPresetLongNameElided()
{
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    auto *password = window_->findChild<QLineEdit *>(QStringLiteral("passwordInput"));
    QVERIFY(stream && password);
    stream->setText(QStringLiteral("abc"));
    password->setText(QStringLiteral("pw"));

    const QString longName(40, QLatin1Char('A'));
    versus::ui::MainWindowTestAccess::saveConnectionPresetAs(*window_, 0, longName);

    auto *slot = window_->findChild<QPushButton *>(QStringLiteral("connectionPresetSlot0"));
    QVERIFY(slot != nullptr);
    QVERIFY(slot->text().size() <= 18);
    QVERIFY(slot->text().endsWith(QChar(0x2026)));
    QVERIFY(slot->toolTip().contains(longName));
    QVERIFY(slot->toolTip().contains(QString(QChar(0x2022)).repeated(3)));
}

void TestMainWindow::testConnectionPresetBarRendersPersistedSlotCount()
{
    QSettings settings = presets::uiSettings();
    presets::setSlotCount(settings, presets::StoreKind::Connection, 12);

    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    QVERIFY(stream != nullptr);
    for (int i = 0; i < 4; ++i) {
        stream->setText(QStringLiteral("stream%1").arg(i));
        versus::ui::MainWindowTestAccess::saveConnectionPresetAs(*window_, i, QStringLiteral("Preset %1").arg(i));
    }

    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);

    int visible = 0;
    for (auto *button : window_->findChildren<QPushButton *>()) {
        if (!button->objectName().startsWith(QStringLiteral("connectionPresetSlot"))) continue;
        if (button->isHidden()) continue;
        ++visible;
    }
    QCOMPARE(visible, 12);

    QSettings check = presets::uiSettings();
    QCOMPARE(presets::slotCount(check, presets::StoreKind::Connection), 12);
    auto *add = window_->findChild<QPushButton *>(QStringLiteral("connectionPresetAddSlots"));
    QVERIFY(add && add->isHidden());
}

void TestMainWindow::testConnectionPresetBarDisabledWhileLive()
{
    versus::ui::MainWindowTestAccess::setLive(*window_, true);
    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, false);

    auto *slot = window_->findChild<QPushButton *>(QStringLiteral("connectionPresetSlot0"));
    QVERIFY(slot != nullptr);
    QVERIFY(!slot->isEnabled());
}

void TestMainWindow::testConnectionPresetGrowsWhenAllFilled()
{
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    QVERIFY(stream != nullptr);
    for (int i = 0; i < presets::kDefaultConnectionSlots; ++i) {
        stream->setText(QStringLiteral("stream%1").arg(i));
        versus::ui::MainWindowTestAccess::saveConnectionPresetAs(*window_, i, QStringLiteral("P%1").arg(i));
    }

    auto *add = window_->findChild<QPushButton *>(QStringLiteral("connectionPresetAddSlots"));
    QVERIFY(add != nullptr);
    QVERIFY(!add->isHidden());
    add->click();

    int visible = 0;
    for (auto *button : window_->findChildren<QPushButton *>()) {
        if (!button->objectName().startsWith(QStringLiteral("connectionPresetSlot"))) continue;
        if (button->isHidden()) continue;
        ++visible;
    }
    QCOMPARE(visible, 12);
}

void TestMainWindow::testConnectionPresetRemoveEmptyTrailingSlots()
{
    QSettings settings = presets::uiSettings();
    presets::setSlotCount(settings, presets::StoreKind::Connection, 12);

    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    QVERIFY(stream != nullptr);
    stream->setText(QStringLiteral("abc"));
    versus::ui::MainWindowTestAccess::saveConnectionPresetAs(*window_, 0, QStringLiteral("P"));

    versus::ui::MainWindowTestAccess::removeEmptyTrailingSlots(*window_);

    QSettings check = presets::uiSettings();
    QCOMPARE(presets::slotCount(check, presets::StoreKind::Connection), 6);

    int visible = 0;
    for (auto *button : window_->findChildren<QPushButton *>()) {
        if (!button->objectName().startsWith(QStringLiteral("connectionPresetSlot"))) continue;
        if (button->isHidden()) continue;
        ++visible;
    }
    QCOMPARE(visible, 6);
}

void TestMainWindow::testQualityChipsExist()
{
    QWidget *encoding = window_->findChild<QWidget *>(QStringLiteral("sectionContentEncoding"));
    QVERIFY(encoding != nullptr);
    for (int i = 0; i < presets::kQualitySlots; ++i) {
        auto *chip = encoding->findChild<QPushButton *>(
            QStringLiteral("qualityPresetChip%1").arg(i));
        QVERIFY2(chip != nullptr, "each quality slot needs a chip in the Encoding section");
    }
    QVERIFY(encoding->findChild<QPushButton *>(QStringLiteral("qualityPresetSave")) != nullptr);
    QVERIFY(encoding->findChild<QPushButton *>(QStringLiteral("qualityPresetReset")) != nullptr);
    auto *addSlots = window_->findChild<QPushButton *>(QStringLiteral("qualityPresetAddSlots"));
    QVERIFY(addSlots != nullptr);
    // The three shipped quality defaults fill every visible slot, so growth is offered
    // from the start.
    QVERIFY(!addSlots->isHidden());

    int visible = 0;
    for (auto *button : window_->findChildren<QPushButton *>()) {
        if (!button->objectName().startsWith(QStringLiteral("qualityPresetChip"))) continue;
        if (!button->isHidden()) ++visible;
    }
    QCOMPARE(visible, presets::kQualitySlots);
}

void TestMainWindow::testQualityApplyIsSticky()
{
    auto *resolution = window_->findChild<QComboBox *>(QStringLiteral("resolutionSelect"));
    auto *fps = window_->findChild<QComboBox *>(QStringLiteral("fpsSelect"));
    auto *bitrate = window_->findChild<QComboBox *>(QStringLiteral("bitrateSelect"));
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    QVERIFY(resolution && fps && bitrate && stream);

    resolution->setCurrentIndex(resolution->findData(QStringLiteral("1920x1080")));
    fps->setCurrentIndex(fps->findData(60));
    bitrate->setCurrentIndex(bitrate->findData(12000));
    stream->setText(QStringLiteral("abc"));
    versus::ui::MainWindowTestAccess::saveConnectionPresetAs(*window_, 0, QStringLiteral("Alice"));

    auto *chip = window_->findChild<QPushButton *>(QStringLiteral("qualityPresetChip1"));
    QVERIFY(chip != nullptr);
    chip->click();

    QCOMPARE(resolution->currentText(), QStringLiteral("1280x720"));
    QCOMPARE(fps->currentData().toInt(), 30);
    QCOMPARE(versus::ui::MainWindowTestAccess::activeConnectionSlot(*window_), 0);

    auto *slot = window_->findChild<QPushButton *>(QStringLiteral("connectionPresetSlot0"));
    QVERIFY(slot != nullptr);
    QVERIFY2(!slot->text().endsWith(QLatin1Char('*')),
             "a deliberate quality override must not dirty the connection chip");
}

void TestMainWindow::testQualityResetReturnsToPreset()
{
    auto *resolution = window_->findChild<QComboBox *>(QStringLiteral("resolutionSelect"));
    auto *fps = window_->findChild<QComboBox *>(QStringLiteral("fpsSelect"));
    auto *bitrate = window_->findChild<QComboBox *>(QStringLiteral("bitrateSelect"));
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    QVERIFY(resolution && fps && bitrate && stream);

    resolution->setCurrentIndex(resolution->findData(QStringLiteral("1920x1080")));
    fps->setCurrentIndex(fps->findData(60));
    bitrate->setCurrentIndex(bitrate->findData(12000));
    stream->setText(QStringLiteral("abc"));
    versus::ui::MainWindowTestAccess::saveConnectionPresetAs(*window_, 0, QStringLiteral("Alice"));

    window_->findChild<QPushButton *>(QStringLiteral("qualityPresetChip1"))->click();
    versus::ui::MainWindowTestAccess::resetQualityToPreset(*window_);

    QCOMPARE(resolution->currentText(), QStringLiteral("1920x1080"));
    QCOMPARE(fps->currentData().toInt(), 60);
    QCOMPARE(bitrate->currentData().toInt(), 12000);
}

void TestMainWindow::testGoingLiveLabelShowsPair()
{
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    QVERIFY(stream != nullptr);
    stream->setText(QStringLiteral("abc"));
    versus::ui::MainWindowTestAccess::saveConnectionPresetAs(*window_, 0, QStringLiteral("Alice"));
    window_->findChild<QPushButton *>(QStringLiteral("qualityPresetChip1"))->click();

    const QString text = versus::ui::MainWindowTestAccess::goingLiveText(*window_);
    QVERIFY2(text.startsWith(QStringLiteral("Going live as Alice")), qPrintable(text));
    QVERIFY2(text.contains(QStringLiteral("Avatar overlay")), qPrintable(text));
}

void TestMainWindow::testQualityEncoderFallsBackToAuto()
{
    presets::QualityPreset legacy;
    legacy.name = QStringLiteral("Legacy");
    legacy.quality.encoderMode = QStringLiteral("obsolete");
    QSettings settings = presets::uiSettings();
    presets::saveQuality(settings, 2, legacy);

    versus::ui::MainWindowTestAccess::applyQualityPreset(*window_, 2);

    auto *encoder = window_->findChild<QComboBox *>(QStringLiteral("encoderSelect"));
    QVERIFY(encoder != nullptr);
    QCOMPARE(encoder->currentData().toString(), QStringLiteral("auto"));

    auto *chip = window_->findChild<QPushButton *>(QStringLiteral("qualityPresetChip2"));
    QVERIFY(chip != nullptr);
    QVERIFY2(chip->text().endsWith(QLatin1Char('*')),
             "an unavailable encoder mode must mark the chip, not pass silently");
}

void TestMainWindow::testLiveDisablesQualityChips()
{
    versus::ui::MainWindowTestAccess::setLive(*window_, true);
    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, false);

    for (int i = 0; i < presets::kQualitySlots; ++i) {
        auto *chip = window_->findChild<QPushButton *>(
            QStringLiteral("qualityPresetChip%1").arg(i));
        QVERIFY(chip != nullptr);
        QVERIFY(!chip->isEnabled());
    }
    auto *save = window_->findChild<QPushButton *>(QStringLiteral("qualityPresetSave"));
    QVERIFY(save != nullptr);
    QVERIFY(!save->isEnabled());
}

void TestMainWindow::testCodecOrderIsAv1First()
{
    auto *codec = window_->findChild<QComboBox *>(QStringLiteral("codecSelect"));
    QVERIFY(codec != nullptr);
    QVERIFY(codec->count() >= 4);
    QCOMPARE(codec->itemData(0).toString(), QStringLiteral("av1"));
    QCOMPARE(codec->itemData(1).toString(), QStringLiteral("h264"));
    QCOMPARE(codec->itemData(2).toString(), QStringLiteral("vp9"));
    QCOMPARE(codec->itemData(3).toString(), QStringLiteral("h265"));
    QCOMPARE(codec->currentData().toString(), QStringLiteral("av1"));
    QVERIFY(codec->itemText(2).contains(QStringLiteral("legacy")));
    // HEVC's limitation is the receiver, not this build: it encodes, and the app
    // falls back to H.264 when the viewer's WebRTC stack has no H.265. The label
    // must state that requirement instead of resetting to "non-functional".
    QVERIFY(codec->itemText(3).contains(QStringLiteral("H.265")));
    QVERIFY(!codec->itemText(3).contains(QStringLiteral("non-functional")));
}

void TestMainWindow::testFreshInstallDefaultsSbsPacking()
{
    auto *packing = versus::ui::MainWindowTestAccess::alphaPackingSelect(*window_);
    QVERIFY(packing != nullptr);
    // Window capture starts locked to Off; Spout2 defaults to SBS packing.
    QVERIFY(!packing->isEnabled());
    QCOMPARE(packing->currentData().toString(), QStringLiteral("none"));
    selectSpoutSource(window_);
    QVERIFY(packing->isEnabled());
    QCOMPARE(packing->currentData().toString(), QStringLiteral("side-by-side-horizontal"));
}

void TestMainWindow::testSavedCodecIsPreserved()
{
    QSettings settings = presets::uiSettings();
    settings.setValue(QStringLiteral("video/codec"), QStringLiteral("h264"));
    settings.sync();

    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);

    auto *codec = window_->findChild<QComboBox *>(QStringLiteral("codecSelect"));
    QVERIFY(codec != nullptr);
    QCOMPARE(codec->currentData().toString(), QStringLiteral("h264"));
}

void TestMainWindow::testHevcCodecWarnsAboutObs33()
{
    auto *codec = window_->findChild<QComboBox *>(QStringLiteral("codecSelect"));
    QVERIFY(codec != nullptr);
    auto *note = window_->findChild<QLabel *>(QStringLiteral("codecNote"));
    QVERIFY2(note != nullptr, "H.265 needs an inline OBS version warning next to the codec selector");
    QVERIFY2(note->isHidden(),
             "The OBS 33 warning must be explicitly hidden for a non-HEVC codec so its layout row collapses");

    const int hevcIndex = codec->findData(QStringLiteral("h265"));
    QVERIFY(hevcIndex >= 0);
    codec->setCurrentIndex(hevcIndex);
    QVERIFY2(!note->isHidden(), "Selecting HEVC must show the OBS 33 warning");
    QVERIFY2(note->text().contains(QStringLiteral("OBS 33.0")),
             qPrintable(note->text()));
    QVERIFY2(note->text().contains(QStringLiteral("H.264")),
             "The warning must say what happens instead (H.264 fallback)");

    codec->setCurrentIndex(codec->findData(QStringLiteral("av1")));
    QVERIFY(note->isHidden());

    // H.265 is not the effective codec for a non-VDO output protocol, so the
    // warning must not claim a codec that will not be used.
    codec->setCurrentIndex(hevcIndex);
    auto *output = window_->findChild<QComboBox *>(QStringLiteral("outputSelect"));
    QVERIFY(output != nullptr);
    const int srtIndex = output->findData(QStringLiteral("srt"));
    QVERIFY(srtIndex >= 0);
    output->setCurrentIndex(srtIndex);
    QVERIFY2(note->isHidden(),
             "A muxed external output forces H.264, so the H.265 warning must stay hidden");
}

void TestMainWindow::testSavedHevcCodecShowsObs33Warning()
{
    QSettings settings = presets::uiSettings();
    settings.setValue(QStringLiteral("video/codec"), QStringLiteral("h265"));
    settings.sync();

    delete window_;
    window_ = new versus::ui::MainWindow(nullptr);

    auto *codec = window_->findChild<QComboBox *>(QStringLiteral("codecSelect"));
    auto *note = window_->findChild<QLabel *>(QStringLiteral("codecNote"));
    QVERIFY(codec != nullptr);
    QVERIFY(note != nullptr);
    QCOMPARE(codec->currentData().toString(), QStringLiteral("h265"));
    QVERIFY2(!note->isHidden(), "A saved HEVC selection must show the OBS 33 warning on load");
    QVERIFY(note->text().contains(QStringLiteral("OBS 33.0")));
}

void TestMainWindow::testAv1CodecTooltipMentionsAmdVcnFloor()
{
    auto *codec = window_->findChild<QComboBox *>(QStringLiteral("codecSelect"));
    auto *encoder = window_->findChild<QComboBox *>(QStringLiteral("encoderSelect"));
    auto *ffmpegStatus = window_->findChild<QLabel *>(QStringLiteral("ffmpegStatusLabel"));
    QVERIFY(codec != nullptr);
    QVERIFY(encoder != nullptr);
    QVERIFY(ffmpegStatus != nullptr);

    const int av1Index = codec->findData(QStringLiteral("av1"));
    QVERIFY(av1Index >= 0);
    codec->setCurrentIndex(av1Index);
    QCoreApplication::processEvents();
    const QString tooltip = codec->toolTip();
    QVERIFY2(tooltip.contains(QStringLiteral("VCN 4.0")), qPrintable(tooltip));
    QVERIFY2(tooltip.contains(QStringLiteral("RX 7000")), qPrintable(tooltip));
    QVERIFY2(tooltip.contains(QStringLiteral("RX 6000")), qPrintable(tooltip));

    // Explicit AMD H.264 takes the FFmpeg AMF child route, so FFmpeg must be probed upfront.
    const int h264Index = codec->findData(QStringLiteral("h264"));
    const int amfIndex = encoder->findData(QStringLiteral("amf"));
    QVERIFY(h264Index >= 0);
    QVERIFY(amfIndex >= 0);
    codec->setCurrentIndex(h264Index);
    encoder->setCurrentIndex(amfIndex);
    QCoreApplication::processEvents();
    const QString statusText = ffmpegStatus->text();
    QVERIFY2(statusText.contains(QStringLiteral("Checking ffmpeg.exe")), qPrintable(statusText));
}

void TestMainWindow::testShareCopyEnabledBeforeLive()
{
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    auto *room = window_->findChild<QLineEdit *>(QStringLiteral("roomInput"));
    auto *copy = window_->findChild<QPushButton *>(QStringLiteral("shareCopyButton"));
    QVERIFY(stream && room && copy);
    QVERIFY(!copy->isEnabled());

    stream->setText(QStringLiteral("abc"));
    room->setText(QStringLiteral("room1"));
    QCoreApplication::processEvents();
    QVERIFY(copy->isEnabled());

    copy->click();
    const QString copied = QGuiApplication::clipboard()->text();
    QVERIFY2(copied.startsWith(QStringLiteral("https://vdo.ninja/?view=abc")), qPrintable(copied));
    QVERIFY2(copied.contains(QStringLiteral("&room=room1&solo")), qPrintable(copied));
}

void TestMainWindow::testShareCopyWarnsWhenLinkChanges()
{
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    auto *room = window_->findChild<QLineEdit *>(QStringLiteral("roomInput"));
    auto *copy = window_->findChild<QPushButton *>(QStringLiteral("shareCopyButton"));
    auto *warning = window_->findChild<QLabel *>(QStringLiteral("shareStaleWarning"));
    QVERIFY(stream && room && copy && warning);

    stream->setText(QStringLiteral("abc"));
    room->setText(QStringLiteral("room1"));
    QCoreApplication::processEvents();
    copy->click();
    QVERIFY(warning->isHidden());

    room->setText(QStringLiteral("room2"));
    QCoreApplication::processEvents();
    QVERIFY(!warning->isHidden());
    QVERIFY(warning->text().contains(QStringLiteral("changed")));

    copy->click();
    QVERIFY(warning->isHidden());
}

void TestMainWindow::testInvalidClipboardShowsNotice()
{
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    auto *open = window_->findChild<QPushButton *>(QStringLiteral("shareOpenButton"));
    auto *notice = window_->findChild<QLabel *>(QStringLiteral("shareLinkNotice"));
    QVERIFY(stream && open && notice);

    stream->setText(QStringLiteral("keepme"));
    QGuiApplication::clipboard()->setText(QStringLiteral("not a vdo link"));
    open->click();

    QVERIFY(!notice->isHidden());
    QVERIFY(notice->text().contains(QStringLiteral("no VDO.Ninja link")));
    QCOMPARE(stream->text(), QStringLiteral("keepme"));
}

void TestMainWindow::testSavePrefersEmptySlot()
{
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    QVERIFY(stream != nullptr);
    stream->setText(QStringLiteral("abc"));
    versus::ui::MainWindowTestAccess::saveConnectionPresetAs(*window_, 0, QStringLiteral("Alice"));

    QCOMPARE(versus::ui::MainWindowTestAccess::chooseSaveSlot(*window_,
                                                               presets::StoreKind::Connection),
             1);
}

void TestMainWindow::testSaveGrowsWhenAllConnectionSlotsFilled()
{
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    QVERIFY(stream != nullptr);
    for (int i = 0; i < presets::kDefaultConnectionSlots; ++i) {
        stream->setText(QStringLiteral("s%1").arg(i));
        versus::ui::MainWindowTestAccess::saveConnectionPresetAs(*window_, i,
                                                                 QStringLiteral("P%1").arg(i));
    }

    QCOMPARE(versus::ui::MainWindowTestAccess::chooseSaveSlot(*window_,
                                                               presets::StoreKind::Connection),
             presets::kDefaultConnectionSlots);
    QSettings settings = presets::uiSettings();
    QCOMPARE(presets::slotCount(settings, presets::StoreKind::Connection),
             presets::kDefaultConnectionSlots + presets::kSlotGrowth);
}

void TestMainWindow::testQualitySlotsGrow()
{
    for (int i = 0; i < presets::kQualitySlots; ++i) {
        versus::ui::MainWindowTestAccess::saveQualityPresetAs(
            *window_, i, QStringLiteral("Q%1").arg(i));
    }

    auto *addSlots = window_->findChild<QPushButton *>(QStringLiteral("qualityPresetAddSlots"));
    QVERIFY(addSlots != nullptr);
    QVERIFY(!addSlots->isHidden());
    addSlots->click();

    int visible = 0;
    for (auto *button : window_->findChildren<QPushButton *>()) {
        if (!button->objectName().startsWith(QStringLiteral("qualityPresetChip"))) continue;
        if (!button->isHidden()) ++visible;
    }
    QCOMPARE(visible, presets::kQualitySlots + presets::kQualitySlotGrowth);
}

void TestMainWindow::testLinkStatusAboveAudioMetersAndLinksInline()
{
    auto *audio = window_->findChild<QWidget *>(QStringLiteral("audioSourcesSection"));
    auto *goLive = window_->findChild<QWidget *>(QStringLiteral("goLiveSection"));
    auto *share = window_->findChild<QWidget *>(QStringLiteral("shareLinkSection"));
    auto *status = window_->findChild<QLabel *>(QStringLiteral("statusLabel"));
    auto *health = window_->findChild<QLabel *>(QStringLiteral("connectionHealthLabel"));
    auto *copyButton = window_->findChild<QPushButton *>(QStringLiteral("shareCopyButton"));
    auto *openButton = window_->findChild<QPushButton *>(QStringLiteral("shareOpenButton"));
    QVERIFY(audio && goLive && share && status && health && copyButton && openButton);

    auto *contentLayout = audio->parentWidget()->layout();
    QVERIFY(contentLayout != nullptr);
    const int audioIndex = contentLayout->indexOf(audio);
    const int goLiveIndex = contentLayout->indexOf(goLive);
    const int shareIndex = contentLayout->indexOf(share);
    const int statusIndex = contentLayout->indexOf(status);
    QVERIFY(audioIndex >= 0 && goLiveIndex >= 0 && shareIndex >= 0 && statusIndex >= 0);

    int healthIndex = -1;
    for (int i = 0; i < contentLayout->count(); ++i) {
        QLayoutItem *item = contentLayout->itemAt(i);
        if (item && item->layout() && item->layout()->indexOf(health) >= 0) {
            healthIndex = i;
            break;
        }
    }
    QVERIFY(healthIndex >= 0);

    QVERIFY2(goLiveIndex < shareIndex, "The share link must sit below GO LIVE");
    QVERIFY2(shareIndex < statusIndex, "The status must sit below the share link");
    QVERIFY2(statusIndex < audioIndex, "Audio Sources must sit below the link and status");
    QVERIFY2(audioIndex < healthIndex, "Connection Health must sit below the audio meters");
    QVERIFY2(goLive->isAncestorOf(copyButton) && goLive->isAncestorOf(openButton),
             "Copy/Open must sit inline with GO LIVE");
}

void TestMainWindow::testShareLinksHiddenWhileLive()
{
    auto *share = window_->findChild<QWidget *>(QStringLiteral("shareLinkSection"));
    auto *hint = window_->findChild<QLabel *>(QStringLiteral("shareLiveHint"));
    QVERIFY(share && hint);
    QVERIFY(!share->isHidden());
    QVERIFY2(hint->isHidden(), "The live hint is only for live sessions");

    versus::ui::MainWindowTestAccess::setLive(*window_, true);
    versus::ui::MainWindowTestAccess::refreshShareLinkState(*window_);
    QVERIFY2(share->isHidden(), "Live windows must not display the stream URL");
    QVERIFY2(!hint->isHidden(), "Live sessions must point at the File menu");
    QVERIFY(hint->text().contains(QStringLiteral("File menu"), Qt::CaseInsensitive));

    versus::ui::MainWindowTestAccess::setLive(*window_, false);
    versus::ui::MainWindowTestAccess::refreshShareLinkState(*window_);
    QVERIFY(!share->isHidden());
    QVERIFY(hint->isHidden());
}

void TestMainWindow::testMicPrimarySourceDecision()
{
    using Access = versus::ui::MainWindowTestAccess;
    QVERIFY(Access::micFeedsPrimarySource(QStringLiteral("default-microphone"), false));
    QVERIFY(Access::micFeedsPrimarySource(QStringLiteral("none"), true));
    QVERIFY(!Access::micFeedsPrimarySource(QStringLiteral("none"), false));
    QVERIFY(!Access::micFeedsPrimarySource(QStringLiteral("selected-window"), true));
}

void TestMainWindow::testSourceAndPresetsHeaders() {
    auto *source = window_->findChild<QLabel *>("sourceSectionTitle");
    auto *presets = window_->findChild<QLabel *>("presetsTitle");
    auto *hint = window_->findChild<QLabel *>("presetsHint");
    QVERIFY(source && presets && hint);
    QCOMPARE(source->text(), QString("Source"));
    QCOMPARE(presets->text(), QString("Presets"));
    QVERIFY(hint->text().contains("Right click"));
}

void TestMainWindow::testEncodingSectionOpenByDefault() {
    auto *toggle = window_->findChild<QToolButton *>("sectionToggleEncoding");
    QVERIFY(toggle != nullptr);
    QVERIFY2(toggle->isChecked(), "Encoding must be expanded on a fresh install");
}

void TestMainWindow::testCustomBitrateRowVisibility() {
    auto *bitrate = window_->findChild<QComboBox *>("bitrateSelect");
    auto *custom = window_->findChild<QSpinBox *>("customBitrateSpin");
    QVERIFY(bitrate && custom);
    QVERIFY2(custom->isHidden(), "Custom kbps is hidden for a preset bitrate");
    bitrate->setCurrentIndex(bitrate->findData(-1));
    QCoreApplication::processEvents();
    QVERIFY2(!custom->isHidden(), "Custom kbps is shown when Custom is selected");
    bitrate->setCurrentIndex(bitrate->findData(12000));
    QCoreApplication::processEvents();
    QVERIFY2(custom->isHidden(), "Custom kbps is hidden again for a preset bitrate");
}

void TestMainWindow::testLiveTweaksSectionHoldsLiveControls() {
    auto *content = window_->findChild<QWidget *>("sectionContentLiveTweaks");
    QVERIFY(content != nullptr);
    QVERIFY(content->findChild<QCheckBox *>("sendPacingCheck") != nullptr);
    QVERIFY(content->findChild<QCheckBox *>("packedAlphaShoulderClampCheck") != nullptr);
    auto *liveBitrate = content->findChild<QSpinBox *>("liveBitrateSpin");
    auto *current = content->findChild<QLabel *>("liveBitrateCurrentLabel");
    auto *apply = content->findChild<QPushButton *>("liveBitrateApplyButton");
    QVERIFY(liveBitrate && current && apply);
    QVERIFY2(liveBitrate->maximumWidth() <= 120, "the bitrate input must not fill the row");
    QVERIFY(current->text().contains("12000"));
    QVERIFY(!apply->isEnabled());
    QVERIFY(!liveBitrate->isEnabled());
    auto *toggle = window_->findChild<QToolButton *>("sectionToggleLiveTweaks");
    QVERIFY(toggle != nullptr);
    QVERIFY(toggle->isChecked());
}

void TestMainWindow::testLiveBitrateApplyUpdatesCurrent() {
    auto *current = window_->findChild<QLabel *>("liveBitrateCurrentLabel");
    auto *spin = window_->findChild<QSpinBox *>("liveBitrateSpin");
    auto *apply = window_->findChild<QPushButton *>("liveBitrateApplyButton");
    QVERIFY(current && spin && apply);
    QVERIFY2(spin->maximumWidth() <= 120, "the bitrate input must not fill the row");
    QVERIFY(!apply->isEnabled());

    versus::ui::MainWindowTestAccess::setLive(*window_, true);
    QVERIFY(apply->isEnabled());
    QVERIFY(spin->isEnabled());
    QVERIFY2(current->text().contains("12000"), "the current bitrate starts at the configured value");
    spin->setValue(8000);
    apply->click();
    QVERIFY2(current->text().contains("8000"),
             "the current display must follow the applied bitrate");
    versus::ui::MainWindowTestAccess::setLive(*window_, false);
}

void TestMainWindow::testMuteButtonsAreLiveOnly() {
    auto *primary = window_->findChild<QPushButton *>("primaryMuteButton");
    auto *mic = window_->findChild<QPushButton *>("microphoneMuteButton");
    QVERIFY(primary && mic);
    QVERIFY(primary->isHidden());
    QVERIFY(mic->isHidden());

    versus::ui::MainWindowTestAccess::setLive(*window_, true);
    // Default primary source is the selected window; no microphone is configured.
    QVERIFY(!primary->isHidden());
    QVERIFY(primary->isEnabled());
    QVERIFY2(primary->styleSheet().contains("#00c2ff"), "live mute is blue");
    QCOMPARE(primary->text(), QString("Mute"));
    primary->click();
    QVERIFY(primary->isChecked());
    QVERIFY2(primary->styleSheet().contains("#ff4d5a"), "muted mute is red");
    QCOMPARE(primary->text(), QString("Unmute"));
    QVERIFY(mic->isHidden());

    versus::ui::MainWindowTestAccess::setLive(*window_, false);
    QVERIFY(primary->isHidden());
}

namespace {

QString fakeReceiverWorkerPath()
{
    return QDir(QCoreApplication::applicationDirPath())
        .filePath(QStringLiteral("fake_receiver_worker.exe"));
}


}  // namespace

void TestMainWindow::testCloseToTrayKeepsReceiveStreamsRunning()
{
    // A close that only minimises must not kill the receive streams. Force the fallback path so the
    // test is deterministic on machines that do and do not have a system tray.
    versus::ui::MainWindow window(nullptr);
    window.show();
    QCoreApplication::processEvents();
    versus::ui::MainWindowTestAccess::setMinimizeToTrayOnClose(window, true);
    versus::ui::MainWindowTestAccess::setTrayUnavailableForTesting(window, true);

    versus::receiver::ReceiverSupervisor supervisor(fakeReceiverWorkerPath(),
                                                    {QStringLiteral("--mode=live")});
    auto *tab = versus::ui::MainWindowTestAccess::receiveTab(window);
    QVERIFY(tab != nullptr);
    tab->setSupervisorForTesting(&supervisor);

    versus::receiver::ReceiveCardSettings settings;
    settings.streamId = "https://vdo.ninja/?view=probe123";
    tab->card(0)->applySettings(settings);
    QVERIFY(tab->activateCard(0));
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(0), versus::receiver::ReceiveCardState::Live, 8000);

    QVERIFY2(!window.close(),
             "a close that cannot be minimised to the tray must be ignored, not accepted");
    QCoreApplication::processEvents();
    QVERIFY2(window.isVisible(), "the main window must stay visible when the tray is unavailable");
    auto *notice = window.findChild<QMessageBox *>(QStringLiteral("trayUnavailableNotice"));
    QVERIFY2(notice != nullptr, "the user must be told why the window stayed open");
    QVERIFY(notice->isVisible());
    notice->close();

    // Give an erroneous async teardown time to start; a close-to-tray must not stop the worker.
    QTest::qWait(150);
    QVERIFY2(supervisor.workerRunning(0),
             "a close that only minimises must not stop the receive worker");
    QCOMPARE(supervisor.state(0), versus::receiver::ReceiveCardState::Live);

    // The explicit teardown does stop it, through the supervisor.
    versus::ui::MainWindowTestAccess::stopReceiveWorkers(window);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(0), versus::receiver::ReceiveCardState::Stopped, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(0), 15000);
}

void TestMainWindow::testStopReceiveWorkersTearsStreamsDownThroughTheSupervisor()
{
    // requestQuit never reaches closeEvent; it calls stopReceiveWorkers() directly, so that helper is
    // the seam this slot pins.
    versus::ui::MainWindow window(nullptr);
    versus::receiver::ReceiverSupervisor supervisor(fakeReceiverWorkerPath(),
                                                    {QStringLiteral("--mode=live")});
    auto *tab = versus::ui::MainWindowTestAccess::receiveTab(window);
    QVERIFY(tab != nullptr);
    tab->setSupervisorForTesting(&supervisor);
    tab->setCardCount(1);
    versus::receiver::ReceiveCardSettings settings;
    settings.streamId = "https://vdo.ninja/?view=probe123";
    tab->card(0)->applySettings(settings);
    QVERIFY(tab->activateCard(0));
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(0), versus::receiver::ReceiveCardState::Live, 8000);

    versus::ui::MainWindowTestAccess::stopReceiveWorkers(window);
    QTRY_COMPARE_WITH_TIMEOUT(supervisor.state(0), versus::receiver::ReceiveCardState::Stopped, 15000);
    // The state can arrive a tick before the process handle closes; wait for the exit itself.
    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(0), 15000);
}

void TestMainWindow::testTemporarySettingsIgnorePersistedReceiveCards()
{
    // Review 04#7: --temporary-settings must not read, start or overwrite the saved receive cards.
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
    const QByteArray originalCardCount = settings.value("receive/cardCount").toByteArray();
    const QByteArray originalCard0 = settings.value("receive/card/0").toByteArray();
    settings.setValue("receive/cardCount", 1);
    settings.setValue("receive/card/0", QByteArray("seeded-blob"));
    settings.sync();

    {
        versus::ui::MainWindow::RuntimeOptions options;
        options.persistedSettingsEnabled = false;
        options.systemIntegrationsEnabled = false;
        versus::ui::MainWindow window(nullptr, options);
        auto *tab = versus::ui::MainWindowTestAccess::receiveTab(window);
        QVERIFY(tab != nullptr);
        // The seeded card is not loaded: no link, and nothing auto-started.
        QCOMPARE(tab->card(0)->link(), QString());
        QVERIFY(!tab->card(0)->isAutoStartEnabled());

        // An edit and an explicit save must leave the stored values untouched.
        auto *url = tab->card(0)->findChild<QLineEdit *>(QStringLiteral("receiveCard0Url"));
        QVERIFY(url != nullptr);
        url->setText(QStringLiteral("https://vdo.ninja/?view=edited"));
        versus::ui::MainWindowTestAccess::saveReceiveSettings(window);
        QCOMPARE(settings.value("receive/card/0").toByteArray(), QByteArray("seeded-blob"));
        QCOMPARE(settings.value("receive/cardCount").toInt(), 1);
    }

    // Restore whatever the profile had.
    if (originalCardCount.isNull()) {
        settings.remove("receive/cardCount");
    } else {
        settings.setValue("receive/cardCount", originalCardCount);
    }
    if (originalCard0.isNull()) {
        settings.remove("receive/card/0");
    } else {
        settings.setValue("receive/card/0", originalCard0);
    }
    settings.sync();
}

void TestMainWindow::testTemporarySettingsStillGateTheResolutionPresets()
{
    // Review 04#7b: the gate used to be wired only inside connectPersistedSettingSignals, so with
    // persistence off H.264 + SBS never greyed 1440p/4K.
    versus::ui::MainWindow::RuntimeOptions options;
    options.persistedSettingsEnabled = false;
    options.systemIntegrationsEnabled = false;
    versus::ui::MainWindow window(nullptr, options);
    selectSpoutSource(&window);

    auto *codec = window.findChild<QComboBox *>(QStringLiteral("codecSelect"));
    auto *packing = window.findChild<QComboBox *>(QStringLiteral("alphaPackingSelect"));
    auto *resolution = window.findChild<QComboBox *>(QStringLiteral("resolutionSelect"));
    auto *label = window.findChild<QLabel *>(QStringLiteral("resolutionGatingLabel"));
    QVERIFY(codec && packing && resolution && label);

    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    packing->setCurrentIndex(packing->findData(QStringLiteral("side-by-side-horizontal")));
    QCoreApplication::processEvents();

    auto *model = qobject_cast<QStandardItemModel *>(resolution->model());
    QVERIFY(model != nullptr);
    const int index = resolution->findData(QStringLiteral("2560x1440"));
    QVERIFY(index >= 0);
    QVERIFY2(!model->item(index)->isEnabled(),
             "H.264 + SBS must still grey out 1440p when persistence is off");
    QVERIFY2(!label->isHidden(), "the warning label must show with persistence off");
}
namespace {


QString cardLink(const versus::ui::MainWindow &window, int index)
{
    if (auto *tab = versus::ui::MainWindowTestAccess::receiveTab(
            const_cast<versus::ui::MainWindow &>(window))) {
        if (auto *card = tab->card(index)) {
            return card->link();
        }
    }
    return {};
}

}  // namespace

void TestMainWindow::resetRefusedWhileSendLiveKeepsTheReceiveCards()
{
    // Review 04#15. The wipe used to live in onResetToDefaults(), before the guard, so a Reset refused
    // while Send was live still cleared the cards on screen. onResetToDefaults() now delegates every
    // state change to resetPersistedSettingsToDefaults(), and this drives that function directly: the
    // dialog it hangs off is Qt's, not the contract's.
    versus::receiver::ReceiveSettings seeded;
    versus::receiver::ReceiveCardSettings card;
    card.streamId = "https://vdo.ninja/?view=keepme";
    seeded.setCard(0, card);
    seeded.setCardCount(1);
    seeded.setGlobalBufferMs(88);

    versus::ui::MainWindow window(nullptr);
    QCOMPARE(cardLink(window, 0), QStringLiteral("https://vdo.ninja/?view=keepme"));

    versus::ui::MainWindowTestAccess::setLive(window, true);
    QVERIFY2(!versus::ui::MainWindowTestAccess::resetPersistedSettingsToDefaults(window),
             "a reset while Send is live must be refused");

    QCOMPARE(cardLink(window, 0), QStringLiteral("https://vdo.ninja/?view=keepme"));
    QCOMPARE(versus::receiver::ReceiveSettings().card(0).streamId,
             std::string("https://vdo.ninja/?view=keepme"));
    QCOMPARE(versus::receiver::ReceiveSettings().globalBufferMs(), 88);
}

void TestMainWindow::resetStopsActiveReceiveCardsAndClearsTheStore()
{
    // The other half of 04#15, and the mutation-red one: a reset that does happen must stop the receive
    // workers and clear the store. Before this change the function touched neither.
    versus::ui::MainWindow window(nullptr);
    versus::receiver::ReceiverSupervisor supervisor(
        QDir(QCoreApplication::applicationDirPath())
            .filePath(QStringLiteral("fake_receiver_worker.exe")),
        {QStringLiteral("--mode=live")});
    auto *tab = versus::ui::MainWindowTestAccess::receiveTab(window);
    QVERIFY(tab != nullptr);
    tab->setSupervisorForTesting(&supervisor);
    tab->setCardCount(1);
    versus::receiver::ReceiveCardSettings settings;
    settings.streamId = "https://vdo.ninja/?view=resetme";
    tab->card(0)->applySettings(settings);
    QVERIFY(tab->activateCard(0));
    QTRY_VERIFY_WITH_TIMEOUT(supervisor.workerRunning(0), 15000);

    versus::receiver::ReceiveSettings seeded;
    seeded.setCard(0, settings);
    seeded.setGlobalBufferMs(88);

    QVERIFY2(versus::ui::MainWindowTestAccess::resetPersistedSettingsToDefaults(window),
             "a reset with Send idle must succeed");

    QTRY_VERIFY_WITH_TIMEOUT(!supervisor.workerRunning(0), 15000);
    QCOMPARE(supervisor.state(0), versus::receiver::ReceiveCardState::Stopped);
    QVERIFY2(versus::receiver::ReceiveSettings().card(0).streamId.empty(),
             "the reset must clear the saved receive cards");
    QCOMPARE(versus::receiver::ReceiveSettings().globalBufferMs(),
             versus::receiver::ReceiveSettings::kDefaultGlobalBufferMs);
}

void TestMainWindow::resetClearsExtraSenderSlotSettings()
{
    versus::ui::SendTab *extra = window_->addSenderTab(-1, /*switchToNew=*/false);
    QVERIFY(extra != nullptr);
    QCOMPARE(extra->slot(), 1);
    auto *stream = extra->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    auto *password = extra->findChild<QLineEdit *>(QStringLiteral("passwordInput"));
    auto *label = extra->findChild<QLineEdit *>(QStringLiteral("streamLabelInput"));
    QVERIFY(stream && password && label);
    stream->setText(QStringLiteral("https://vdo.ninja/?view=old_secret"));
    password->setText(QStringLiteral("old-password"));
    label->setText(QStringLiteral("Old Sender"));
    extra->savePersistedSettings();

    {
        QSettings settings = presets::uiSettings();
        QVERIFY(settings.contains(QStringLiteral("senders/1/stream/target")));
        QVERIFY(settings.contains(QStringLiteral("senders/1/stream/password")));
    }

    QVERIFY(versus::ui::MainWindowTestAccess::resetPersistedSettingsToDefaults(*window_));
    QCOMPARE(window_->senderTabCount(), 1);

    {
        QSettings settings = presets::uiSettings();
        QVERIFY2(!settings.contains(QStringLiteral("senders/1/stream/target")),
                 "Reset must not be undone by closeSenderTab re-saving the closed slot");
        QVERIFY(!settings.contains(QStringLiteral("senders/1/stream/password")));
        QVERIFY(!settings.contains(QStringLiteral("senders/1/stream/label")));
    }

    versus::ui::SendTab *reopened = window_->addSenderTab(-1, /*switchToNew=*/false);
    QVERIFY(reopened != nullptr);
    QCOMPARE(reopened->slot(), 1);
    auto *reopenedStream = reopened->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    auto *reopenedPassword = reopened->findChild<QLineEdit *>(QStringLiteral("passwordInput"));
    auto *reopenedLabel = reopened->findChild<QLineEdit *>(QStringLiteral("streamLabelInput"));
    QVERIFY(reopenedStream && reopenedPassword && reopenedLabel);
    QCOMPARE(reopenedStream->text(), QString());
    QCOMPARE(reopenedPassword->text(), QString());
    QCOMPARE(reopenedLabel->text(), QString());
}

void TestMainWindow::resetUnavailableWithTemporarySettings()
{
    versus::ui::MainWindow::RuntimeOptions options;
    options.persistedSettingsEnabled = false;
    options.systemIntegrationsEnabled = false;
    versus::ui::MainWindow window(nullptr, options);
    auto *action = window.findChild<QAction *>(QStringLiteral("resetDefaultsAction"));
    QVERIFY(action != nullptr);
    QVERIFY2(!action->isEnabled(), "Reset must be disabled while persistent settings are off");
    QVERIFY2(!versus::ui::MainWindowTestAccess::resetPersistedSettingsToDefaults(window),
             "Reset must refuse instead of reporting success with persistence off");
}

void TestMainWindow::qualityResetStaysEnabledAfterConfigGate()
{
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    QVERIFY(stream != nullptr);
    stream->setText(QStringLiteral("quality-reset"));
    versus::ui::MainWindowTestAccess::saveConnectionPresetAs(
        *window_, 0, QStringLiteral("Quality reset test"));
    auto *chip = window_->findChild<QPushButton *>(QStringLiteral("qualityPresetChip1"));
    QVERIFY(chip != nullptr);
    chip->click();
    auto *reset = window_->findChild<QPushButton *>(QStringLiteral("qualityPresetReset"));
    QVERIFY(reset != nullptr);
    QVERIFY2(reset->isEnabled(), "test setup: a quality override must enable reset");

    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, false);
    QVERIFY2(!reset->isEnabled(), "the live config gate must disable quality reset");
    versus::ui::MainWindowTestAccess::setConfigControlsEnabled(*window_, true);
    QVERIFY2(reset->isEnabled(),
             "quality reset must re-enable once the live config gate is lifted");
}

void TestMainWindow::receiveSettingsSaveIsCoalesced()
{
    versus::ui::MainWindow::RuntimeOptions options;
    options.persistedSettingsEnabled = true;
    options.systemIntegrationsEnabled = false;
    versus::ui::MainWindow window(nullptr, options);
    versus::ui::ReceiveTab *tab = versus::ui::MainWindowTestAccess::receiveTab(window);
    QVERIFY(tab != nullptr);
    tab->setCardCount(1);
    versus::ui::ReceiveCard *card = tab->card(0);
    QVERIFY(card != nullptr);
    auto *volume = card->findChild<QSlider *>(QStringLiteral("receiveCard0Volume"));
    QVERIFY(volume != nullptr);
    QCOMPARE(versus::receiver::ReceiveSettings().card(0).volume, 100);

    volume->setValue(42);
    QCoreApplication::processEvents();
    QCOMPARE(versus::receiver::ReceiveSettings().card(0).volume, 100);
    QTRY_COMPARE_WITH_TIMEOUT(versus::receiver::ReceiveSettings().card(0).volume, 42, 2000);
}

void TestMainWindow::autoStartReceivesCachedCodecAllowlist()
{
    versus::diag::CodecCompatibilityReport report;
    report.fingerprint = "ui-test-fingerprint";
    versus::diag::CodecProbeEntry h264;
    h264.codec = "H264";
    h264.hwDecode = true;
    h264.decodeBackend = "test";
    report.entries.push_back(h264);
    {
        QSettings settings = presets::uiSettings();
        settings.setValue(QStringLiteral("diagnostics/codecCompatibilityFingerprint"),
                          QString::fromStdString(report.fingerprint));
        settings.setValue(QStringLiteral("diagnostics/codecCompatibilityJson"),
                          QString::fromStdString(
                              versus::diag::encodeCodecCompatibilityReportJson(report)));
        settings.sync();
    }
    {
        versus::receiver::ReceiveSettings settings;
        settings.setCardCount(1);
        versus::receiver::ReceiveCardSettings card;
        card.streamId = "https://vdo.ninja/?view=auto_codec";
        card.autoStart = true;
        settings.setCard(0, card);
    }

    versus::ui::MainWindow::RuntimeOptions options;
    options.persistedSettingsEnabled = true;
    options.systemIntegrationsEnabled = true;
    options.receiverWorkerExecutable =
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("fake_receiver_worker.exe"));
    versus::ui::MainWindow window(nullptr, options);
    versus::ui::ReceiveTab *tab = versus::ui::MainWindowTestAccess::receiveTab(window);
    QVERIFY(tab != nullptr);
    QVERIFY(tab->supervisor() != nullptr);
    QTRY_COMPARE_WITH_TIMEOUT(tab->card(0)->state(), versus::ui::ReceiveCardUiState::Live, 8000);

    const versus::receiver::ReceiveCardConfig config = tab->supervisor()->cardConfig(0);
    QVERIFY2(config.allowedVideoCodecs.size() == 1 &&
                 config.allowedVideoCodecs[0] == "H264",
             "the cached compatibility allowlist must be on the card before auto-start builds Start");

    tab->deactivateAll();
    QTRY_COMPARE_WITH_TIMEOUT(tab->supervisor()->state(0),
                              versus::receiver::ReceiveCardState::Stopped, 15000);
}

void TestMainWindow::sceneSetupSkipConfirmPersistsThroughMainWindow()
{
    versus::ui::ReceiveTab *receiveTab = versus::ui::MainWindowTestAccess::receiveTab(*window_);
    QVERIFY(receiveTab != nullptr);
    versus::receiver::SceneSetupConfig config;
    config.backend = versus::receiver::SceneSetupBackend::Obs;
    config.skipConfirm = true;
    emit receiveTab->sceneSetupConfigChanged(config);

    auto *settingsTab = window_->findChild<versus::ui::SettingsTab *>();
    QVERIFY(settingsTab != nullptr);
    QVERIFY2(settingsTab->config().skipConfirm,
             "MainWindow must not drop the dialog's skip-confirm bit while applying it to SettingsTab");
    QSettings settings = presets::uiSettings();
    QVERIFY2(settings.value(QStringLiteral("sceneSetup/skipConfirm"), false).toBool(),
             "the skip-confirm flag must be persisted through MainWindow");

    // A later Settings-tab edit must carry the same flag back into the saved config.
    versus::receiver::SceneSetupConfig changed = settingsTab->config();
    changed.sceneName = "Changed Scene";
    settingsTab->applyConfig(changed);
    emit settingsTab->settingsChanged(changed);
    QSettings afterEdit = presets::uiSettings();
    QVERIFY2(afterEdit.value(QStringLiteral("sceneSetup/skipConfirm"), false).toBool(),
             "a Settings-tab edit must not clear skipConfirm");
}

void TestMainWindow::hiddenSendTabDoesNotAutoRefreshWindowList()
{
    versus::ui::SourceEnumerator sources;
    versus::ui::SendTab::Dependencies deps;
    deps.persistedSettingsEnabled = false;
    deps.systemIntegrationsEnabled = false;
    deps.sources = &sources;
    versus::ui::SendTab tab(deps);
    auto *sourceMode = tab.findChild<QComboBox *>(QStringLiteral("sourceModeSelect"));
    auto *status = tab.findChild<QLabel *>(QStringLiteral("statusLabel"));
    auto *windowList = tab.findChild<versus::ui::WindowListWidget *>();
    QVERIFY(sourceMode && status && windowList);
    sourceMode->setCurrentIndex(sourceMode->findData(QStringLiteral("spout")));
    QCoreApplication::processEvents();
    status->setText(QStringLiteral("hidden-sentinel"));
    emit windowList->autoRefreshRequested();
    QCOMPARE(status->text(), QStringLiteral("hidden-sentinel"));
}

void TestMainWindow::hiddenSendTabDoesNotRefreshPreviewOnTimer()
{
    versus::ui::SendTab::Dependencies deps;
    deps.persistedSettingsEnabled = false;
    deps.systemIntegrationsEnabled = false;
    versus::ui::SendTab tab(deps);
    auto *windowList = tab.findChild<versus::ui::WindowListWidget *>();
    QVERIFY(windowList != nullptr);
    std::vector<versus::video::WindowInfo> windows(1);
    windows[0].id = "hidden_preview_window";
    windows[0].name = "Hidden preview window";
    windowList->setWindowList(windows);
    auto *list = windowList->findChild<QListWidget *>();
    QVERIFY(list != nullptr);
    list->setCurrentRow(0);
    QCoreApplication::processEvents();
    auto *preview = tab.findChild<QLabel *>(QStringLiteral("selectedPreview"));
    QVERIFY(preview != nullptr);
    preview->setText(QStringLiteral("preview-hidden-sentinel"));
    versus::ui::MainWindowTestAccess::setSendTabPreviewTimerInterval(&tab, 10);
    QTest::qWait(60);
    QCOMPARE(preview->text(), QStringLiteral("preview-hidden-sentinel"));
}

void TestMainWindow::externalOutputForcesH264Gating()
{
    // Review 04#16: the gate read codecSelect_ directly, so HEVC + SBS kept 2560x1440 (packed 5120)
    // selectable while an SRT output was encoding H.264, whose limit is 4096.
    versus::ui::MainWindow window(nullptr);
    selectSpoutSource(&window);
    auto *packing = versus::ui::MainWindowTestAccess::alphaPackingSelect(window);
    auto *codec = window.findChild<QComboBox *>(QStringLiteral("codecSelect"));
    auto *resolution = window.findChild<QComboBox *>(QStringLiteral("resolutionSelect"));
    QVERIFY(packing && codec && resolution);

    codec->setCurrentIndex(codec->findData(QStringLiteral("h265")));
    packing->setCurrentIndex(packing->findData(QStringLiteral("side-by-side-horizontal")));
    resolution->setCurrentIndex(resolution->findData(QStringLiteral("2560x1440")));
    QCoreApplication::processEvents();
    QVERIFY2(versus::ui::MainWindowTestAccess::resolutionPresetEnabled(window, QStringLiteral("2560x1440")),
             "HEVC allows a 5120-wide packed frame, so 1440p must be selectable");

    versus::ui::MainWindowTestAccess::selectOutputProtocol(window, QStringLiteral("srt"));
    QCoreApplication::processEvents();
    QVERIFY2(!versus::ui::MainWindowTestAccess::resolutionPresetEnabled(window, QStringLiteral("2560x1440")),
             "SRT forces H.264, whose 4096 limit cannot take a 5120-wide packed frame");
    QVERIFY2(resolution->currentData().toString() != QStringLiteral("2560x1440"),
             "the now-impossible preset must not stay selected");

    // Back to VDO.Ninja: the HEVC limit applies again and the preset returns.
    versus::ui::MainWindowTestAccess::selectOutputProtocol(window, QStringLiteral("vdo"));
    QCoreApplication::processEvents();
    QVERIFY(versus::ui::MainWindowTestAccess::resolutionPresetEnabled(window, QStringLiteral("2560x1440")));
}

void TestMainWindow::testHelpMenuRecordDiagnosticsJsonWritesToLogFolderSessionOnly() {
    QTemporaryDir logDir;
    QVERIFY(logDir.isValid());

    // Capture the app's log lines for this slot: a closing snapshot that fails is only visible as the
    // spdlog warning "[Diagnostics] Failed to record diagnostics JSON", and that failure is what this
    // slot exists to catch. The capture is installed before the core exists, so no live thread can see
    // the default logger being swapped.
    QTemporaryDir captureDir;
    QVERIFY(captureDir.isValid());
    const QString capturePath = captureDir.filePath(QStringLiteral("diagnostics-toggle.log"));
    LogCaptureScope restoreDefaultLogger{spdlog::default_logger()};
    auto captureSink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(
        versus::diagnostics::spdlogFilename(capturePath.toStdString()), /*truncate=*/false);
    auto capture = std::make_shared<spdlog::logger>("main-window-diagnostics-capture", captureSink);
    spdlog::set_default_logger(capture);

    versus::app::VersusApp core;
    versus::ui::MainWindow::RuntimeOptions opts;
    opts.persistedSettingsEnabled = true;
    opts.systemIntegrationsEnabled = false;
    opts.diagnosticsLogFolderOverride = logDir.path();

    auto listJsonFiles = [&]() {
        return QDir(logDir.path())
            .entryList(QStringList{QStringLiteral("spout-put-diagnostics-*.json")},
                       QDir::Files, QDir::Name);
    };
    // Each read opens and closes its own handle. The toggle's closing snapshot replaces this file in
    // place, and an open QFile here is what made Windows reject that replacement.
    auto readSnapshot = [](const QString &path) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            return QJsonObject{};
        }
        return QJsonDocument::fromJson(file.readAll()).object();
    };

    {
        versus::ui::MainWindow win(&core, opts);
        auto *action = win.findChild<QAction *>(QStringLiteral("recordDiagnosticsJsonAction"));
        QVERIFY(action != nullptr);
        QVERIFY(action->isCheckable());
        QVERIFY2(!action->isChecked(), "recording is off until the operator asks for it");
        QCOMPARE(listJsonFiles().size(), 0);

        // Reachability: the toggle belongs to the Help menu, not to some other menu or a dead parent.
        QMenu *helpMenu = nullptr;
        for (QAction *menuAction : win.menuBar()->actions()) {
            if (menuAction->menu() != nullptr &&
                menuAction->text() == QStringLiteral("&Help")) {
                helpMenu = menuAction->menu();
            }
        }
        QVERIFY(helpMenu != nullptr);
        QVERIFY2(helpMenu->actions().contains(action), "the toggle must live in the Help menu");

        // Toggling ON writes an initial diagnostics JSON into the log folder.
        action->setChecked(true);
        QCoreApplication::processEvents();

        const QStringList afterEnable = listJsonFiles();
        QCOMPARE(afterEnable.size(), 1);
        const QString firstPath = QDir(logDir.path()).filePath(afterEnable.first());
        QCOMPARE(versus::ui::MainWindowTestAccess::activeDiagnosticsJsonPath(win), firstPath);

        const QJsonObject enableSnapshot = readSnapshot(firstPath);
        QVERIFY2(!enableSnapshot.isEmpty(), "the menu-enabled snapshot must be readable JSON");
        QCOMPARE(enableSnapshot.value(QStringLiteral("schema")).toString(),
                 QStringLiteral("spout-put-diagnostics-v1"));
        const qint64 enableSteadyMs =
            static_cast<qint64>(enableSnapshot.value(QStringLiteral("generated_steady_ms")).toDouble());

        // Session-only: toggling it on must not write the flag into the settings store.
        {
            QSettings settings = presets::uiSettings();
            settings.sync();
            QVERIFY2(!settings.contains(QStringLiteral("diagnostics/recordJsonToLogFolder")),
                     "the toggle is session-only and must never be persisted");
        }

        // While live + checked, toggling OFF stops the timer, writes the closing snapshot into the
        // same file and clears the active path. That snapshot is the assertion the earlier version
        // silently skipped: its file handle was still open, so the write failed and nothing noticed.
        versus::ui::MainWindowTestAccess::setLive(win, true);
        // generated_steady_ms is millisecond granularity, so the enable and closing snapshots must not
        // be allowed to land in the same millisecond: a strict > on equal values is a false fail.
        QTest::qWait(2);
        action->setChecked(false);
        QCoreApplication::processEvents();
        QVERIFY(!versus::ui::MainWindowTestAccess::diagnosticsTimerActive(win));
        QVERIFY(versus::ui::MainWindowTestAccess::activeDiagnosticsJsonPath(win).isEmpty());

        QVERIFY2(QFileInfo::exists(firstPath), qPrintable(firstPath));
        QCOMPARE(listJsonFiles().size(), 1);
        const QJsonObject closingSnapshot = readSnapshot(firstPath);
        QVERIFY2(!closingSnapshot.isEmpty(),
                 "the menu-disabled closing snapshot must be readable JSON");
        QCOMPARE(closingSnapshot.value(QStringLiteral("schema")).toString(),
                 QStringLiteral("spout-put-diagnostics-v1"));
        const qint64 closingSteadyMs =
            static_cast<qint64>(closingSnapshot.value(QStringLiteral("generated_steady_ms")).toDouble());
        QVERIFY2(closingSteadyMs > enableSteadyMs,
                 "the closing snapshot must have rewritten the file, not left the enable snapshot in place");

        // Toggling ON again starts a new file and the timer; the two files are distinct snapshots.
        QTest::qWait(5);
        action->setChecked(true);
        QCoreApplication::processEvents();
        QVERIFY(versus::ui::MainWindowTestAccess::diagnosticsTimerActive(win));
        const QStringList afterReenable = listJsonFiles();
        QCOMPARE(afterReenable.size(), 2);
        QVERIFY(afterReenable.at(0) != afterReenable.at(1));
        for (const QString &name : afterReenable) {
            const QJsonObject snapshot = readSnapshot(QDir(logDir.path()).filePath(name));
            QVERIFY2(!snapshot.isEmpty(), qPrintable(name));
            QCOMPARE(snapshot.value(QStringLiteral("schema")).toString(),
                     QStringLiteral("spout-put-diagnostics-v1"));
        }
        versus::ui::MainWindowTestAccess::setLive(win, false);
    }

    // The closing snapshot succeeded: the app logged it, and no write refused the open-handle path.
    capture->flush();
    QFile capturedFile(capturePath);
    QVERIFY(capturedFile.open(QIODevice::ReadOnly));
    const QString capturedLog = QString::fromUtf8(capturedFile.readAll());
    QVERIFY2(capturedLog.contains(QStringLiteral("reason=menu-disabled")),
             qPrintable(capturedLog));
    QVERIFY2(!capturedLog.contains(QStringLiteral("Failed to record diagnostics JSON")),
             qPrintable(capturedLog));

    // A flag a 0.2.x build may have left in the store is ignored: a fresh window starts OFF and writes
    // nothing, and the stale value is not consumed.
    {
        QSettings settings = presets::uiSettings();
        settings.setValue("diagnostics/recordJsonToLogFolder", true);
        settings.sync();
    }
    const int filesBeforeRestart = listJsonFiles().size();
    {
        versus::ui::MainWindow win(&core, opts);
        auto *action = win.findChild<QAction *>(QStringLiteral("recordDiagnosticsJsonAction"));
        QVERIFY(action != nullptr);
        QVERIFY2(!action->isChecked(), "recording is per session: the toggle must come up off");
        QCOMPARE(listJsonFiles().size(), filesBeforeRestart);
        QVERIFY(versus::ui::MainWindowTestAccess::resetPersistedSettingsToDefaults(win));
        QVERIFY(!action->isChecked());
    }
}

void TestMainWindow::qualityWithAnUnsupportedResolutionFallsBackToTheDefaultPreset()
{
    // Review 04#21: a saved quality can name a size the preset combo cannot represent. Applying it
    // used to leave whatever the combo already showed, so the UI disagreed with the applied quality;
    // it now falls back to 1920x1080, the same fallback the load path persists.
    presets::QualitySettings quality;
    // Start somewhere only the fallback can leave: the previous value must not survive.
    quality.resolution = QStringLiteral("1280x720");
    versus::ui::MainWindowTestAccess::applyQualityToUi(*window_, quality);
    QCOMPARE(versus::ui::MainWindowTestAccess::selectedResolutionPreset(*window_),
             QStringLiteral("1280x720"));

    quality.resolution = QStringLiteral("3440x1440");
    versus::ui::MainWindowTestAccess::applyQualityToUi(*window_, quality);
    QCOMPARE(versus::ui::MainWindowTestAccess::selectedResolutionPreset(*window_),
             QStringLiteral("1920x1080"));
}
void TestMainWindow::testStreamIdFieldSanitizesPlainInputAndPreservesUrls() {
    auto *stream = window_->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    auto *copy = window_->findChild<QPushButton *>(QStringLiteral("shareCopyButton"));
    QVERIFY(stream && copy);

    // Pre-live viewer URL sanitizes plain input immediately as the user types.
    stream->setText(QStringLiteral("cam.test"));
    QCoreApplication::processEvents();
    copy->click();
    QVERIFY2(QGuiApplication::clipboard()->text().startsWith(
                 QStringLiteral("https://vdo.ninja/?view=cam_test&")),
             qPrintable(QGuiApplication::clipboard()->text()));

    // Finishing edits normalizes the text field itself and persists the sanitized ID.
    emit stream->editingFinished();
    QCoreApplication::processEvents();
    QCOMPARE(stream->text(), QStringLiteral("cam_test"));
    {
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
        QCOMPARE(settings.value("stream/target").toString(), QStringLiteral("cam_test"));
    }

    // Full VDO.Ninja URLs stay intact in the field while the viewer URL sanitizes streamID.
    const QString vdoUrl = QStringLiteral("https://vdo.ninja/?push=rasta.face&room=r1");
    stream->setText(vdoUrl);
    emit stream->editingFinished();
    QCoreApplication::processEvents();
    QCOMPARE(stream->text(), vdoUrl);
    copy->click();
    QVERIFY2(QGuiApplication::clipboard()->text().startsWith(
                 QStringLiteral("https://vdo.ninja/?view=rasta_face&room=r1&solo")),
             qPrintable(QGuiApplication::clipboard()->text()));

    // Legacy persisted values with punctuation sanitize when MainWindow loads settings.
    {
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Spout Put", "Spout Put");
        settings.setValue("stream/target", QStringLiteral("rasta.face"));
        settings.sync();
    }
    versus::ui::MainWindow reloaded(nullptr);
    auto *reloadedStream = reloaded.findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    QVERIFY(reloadedStream != nullptr);
    QCOMPARE(reloadedStream->text(), QStringLiteral("rasta_face"));
}

void TestMainWindow::testExternalOutputsPreserveVdoAlphaSettings() {
    selectOffPacking(window_);
    auto *output = window_->findChild<QComboBox *>("outputSelect");
    auto *codec = window_->findChild<QComboBox *>("codecSelect");
    auto *alpha = window_->findChild<QCheckBox *>("alphaWorkflowCheck");
    auto *background = window_->findChild<QComboBox *>("alphaBackgroundModeSelect");
    QVERIFY(output && codec && alpha && background);

    output->setCurrentIndex(output->findData("vdo"));
    codec->setCurrentIndex(codec->findData("vp9"));
    alpha->setChecked(false);
    background->setCurrentIndex(background->findData("chroma"));
    auto config = versus::ui::MainWindowTestAccess::buildEncoderConfigFromUi(*window_, 1280, 720, 60, 4000);
    QCOMPARE(config.alphaBackgroundMode, versus::video::AlphaBackgroundMode::Chroma);

    alpha->setChecked(true);
    using Mode = versus::video::AlphaBackgroundMode;
    const std::pair<const char *, Mode> modes[] = {
        {"chroma", Mode::Chroma}, {"opaque", Mode::Opaque}, {"none", Mode::None}
    };
    for (const auto *destination : {"whip", "srt", "rtmp", "rtsp", "rtsp-udp", "udp", "rist"}) {
        output->setCurrentIndex(output->findData(destination));
        QCOMPARE(output->currentData().toString(), QString::fromLatin1(destination));
        QVERIFY(background->isEnabled());
        for (const auto &[mode, expected] : modes) {
            background->setCurrentIndex(background->findData(mode));
            config = versus::ui::MainWindowTestAccess::buildEncoderConfigFromUi(*window_, 1280, 720, 60, 4000);
            QCOMPARE(config.codec, versus::video::VideoCodec::H264);
            QVERIFY(!config.enableAlpha);
            QCOMPARE(config.alphaBackgroundMode, expected);
        }
    }

    background->setCurrentIndex(background->findData("chroma"));
    output->setCurrentIndex(output->findData("vdo"));
    config = versus::ui::MainWindowTestAccess::buildEncoderConfigFromUi(*window_, 1280, 720, 60, 4000);
    QCOMPARE(config.codec, versus::video::VideoCodec::VP9);
    QVERIFY(config.enableAlpha);
    QCOMPARE(config.alphaBackgroundMode, versus::video::AlphaBackgroundMode::None);
    QVERIFY(!background->isEnabled());
    QCOMPARE(background->currentData().toString(), QStringLiteral("chroma"));
}

void TestMainWindow::testCameraModeDecouplesCaptureAndCapsEncodeFps() {
    auto *sourceCombo = window_->findChild<QComboBox *>(QStringLiteral("sourceModeSelect"));
    auto *cameraRes = window_->findChild<QComboBox *>(QStringLiteral("cameraResolutionSelect"));
    auto *cameraFps = window_->findChild<QComboBox *>(QStringLiteral("cameraFpsSelect"));
    auto *encodeRes = window_->findChild<QComboBox *>(QStringLiteral("resolutionSelect"));
    auto *encodeFps = window_->findChild<QComboBox *>(QStringLiteral("fpsSelect"));
    QVERIFY(sourceCombo && cameraRes && cameraFps && encodeRes && encodeFps);

    sourceCombo->setCurrentIndex(sourceCombo->findData(QStringLiteral("camera")));
    cameraRes->setCurrentIndex(cameraRes->findData(QStringLiteral("1920x1080")));
    cameraFps->setCurrentIndex(cameraFps->findData(30));
    encodeRes->setCurrentIndex(encodeRes->findData(QStringLiteral("720x1280")));
    encodeFps->setCurrentIndex(encodeFps->findData(60));

    auto cfg = versus::ui::MainWindowTestAccess::buildStartConfigFromUi(*window_);
    QCOMPARE(cfg.videoSourceMode, versus::app::VideoSourceMode::Camera);
    QCOMPARE(cfg.cameraCaptureWidth, 1920);
    QCOMPARE(cfg.cameraCaptureHeight, 1080);
    QCOMPARE(cfg.cameraCaptureFps, 30);
    QCOMPARE(cfg.encoderConfig.width, 720);
    QCOMPARE(cfg.encoderConfig.height, 1280);
    QCOMPARE(cfg.encoderConfig.frameRate, 30);

    // Selecting 60 fps camera with 30 fps output preserves 30 fps output.
    cameraFps->setCurrentIndex(cameraFps->findData(60));
    encodeFps->setCurrentIndex(encodeFps->findData(30));
    cfg = versus::ui::MainWindowTestAccess::buildStartConfigFromUi(*window_);
    QCOMPARE(cfg.cameraCaptureFps, 60);
    QCOMPARE(cfg.encoderConfig.frameRate, 30);

    // Selecting 60 fps camera with 60 fps output preserves 60 fps output.
    encodeFps->setCurrentIndex(encodeFps->findData(60));
    cfg = versus::ui::MainWindowTestAccess::buildStartConfigFromUi(*window_);
    QCOMPARE(cfg.encoderConfig.frameRate, 60);
}

void TestMainWindow::testOutputProtocolHidesVdoOnlyControls() {
    auto *output = window_->findChild<QComboBox *>(QStringLiteral("outputSelect"));
    auto *roomInput = window_->findChild<QLineEdit *>(QStringLiteral("roomInput"));
    auto *iceMode = window_->findChild<QComboBox *>(QStringLiteral("iceModeSelect"));
    auto *codec = window_->findChild<QComboBox *>(QStringLiteral("codecSelect"));
    auto *fallback = window_->findChild<QCheckBox *>(QStringLiteral("autoCodecFallbackCheck"));
    auto *alpha = window_->findChild<QCheckBox *>(QStringLiteral("alphaWorkflowCheck"));
    QVERIFY(output && roomInput && iceMode && codec && fallback && alpha);

    output->setCurrentIndex(output->findData(QStringLiteral("srt")));
    QVERIFY(roomInput->isHidden());
    QVERIFY(iceMode->isHidden());
    QVERIFY(codec->isHidden());
    QVERIFY(fallback->isHidden());
    QVERIFY(alpha->isHidden());

    output->setCurrentIndex(output->findData(QStringLiteral("whip")));
    QVERIFY(roomInput->isHidden());
    QVERIFY(!iceMode->isHidden());
    QVERIFY(codec->isHidden());
    QVERIFY(fallback->isHidden());
    QVERIFY(alpha->isHidden());

    output->setCurrentIndex(output->findData(QStringLiteral("vdo")));
    QVERIFY(!roomInput->isHidden());
    QVERIFY(!iceMode->isHidden());
    QVERIFY(!codec->isHidden());
    QVERIFY(!fallback->isHidden());
    QVERIFY(!alpha->isHidden());
}

void TestMainWindow::testMinimizedWindowStatusAndRestoredLive() {
    auto *tab = window_->primarySendTab();
    QVERIFY(tab != nullptr);

    versus::sender::SenderWorkerStats liveStats;
    liveStats.health.width = 1920;
    liveStats.health.height = 1080;
    liveStats.health.frameRate = 60.0;
    liveStats.health.codec = "AV1";
    liveStats.metrics.width = 1920;
    liveStats.metrics.height = 1080;
    liveStats.metrics.frameRate = 60.0;
    liveStats.metrics.codec = "AV1";

    tab->syncWithSupervisorState(versus::sender::SenderSlotState::Live, QString());
    QCOMPARE(tab->currentStatusClass(), QStringLiteral("live"));
    QCOMPARE(tab->currentStatusText(), QStringLiteral("LIVE"));

    // Minimizing transitions status & top pill to warning without dropping Live state.
    liveStats.sourceHealth.mode = versus::app::VideoSourceMode::Window;
    liveStats.sourceHealth.windowMinimized = true;
    tab->applySupervisorStats(liveStats);
    QCoreApplication::processEvents();
    QVERIFY(tab->isLive());
    QCOMPARE(tab->currentStatusClass(), QStringLiteral("connecting"));
    QCOMPARE(tab->currentStatusText(),
             QStringLiteral("Window minimized — holding last frame. Re-open window to resume."));
    QVERIFY(tab->oneLineStatusSummary().contains(QStringLiteral("MINIMIZED")));

    auto *chip0 = window_->findChild<QPushButton *>(QStringLiteral("senderStatusChip_0"));
    QVERIFY(chip0 != nullptr);
    QVERIFY(chip0->styleSheet().contains(QStringLiteral("#f0b84d")));

    // Restoring returns status & chip to normal LIVE state.
    liveStats.sourceHealth.windowMinimized = false;
    tab->applySupervisorStats(liveStats);
    QCoreApplication::processEvents();
    QCOMPARE(tab->currentStatusClass(), QStringLiteral("live"));
    QCOMPARE(tab->currentStatusText(), QStringLiteral("LIVE"));
    QVERIFY(tab->oneLineStatusSummary().contains(QStringLiteral("LIVE (1920x1080 @ 60 fps AV1)")));
}

void TestMainWindow::testEmptyStreamIdGeneratesAndRetainsSpoutputPrefix() {
    QTemporaryDir logDir;
    QVERIFY(logDir.isValid());
    const QString fakeWorker =
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("fake_sender_worker.exe"));
    versus::sender::SenderSupervisor sup(fakeWorker, {QStringLiteral("--mode=live")});
    sup.setLogDirectory(logDir.path());

    versus::ui::SendTab::Dependencies deps;
    deps.slot = 0;
    deps.persistedSettingsEnabled = true;
    deps.systemIntegrationsEnabled = false;
    deps.supervisor = &sup;

    versus::ui::SendTab tab(deps);
    QObject::connect(&sup, &versus::sender::SenderSupervisor::slotStateChanged,
                     &tab, [&tab](int, versus::sender::SenderSlotState st, const QString &detail) {
                         tab.syncWithSupervisorState(st, detail);
                     });
    auto *streamInput = tab.findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
    QVERIFY(streamInput != nullptr);
    streamInput->clear();
    tab.savePersistedSettings();

    tab.triggerGoLiveOrStop();
    const QString generatedId = streamInput->text();
    QVERIFY2(generatedId.startsWith(QStringLiteral("spoutput_")), qUtf8Printable(generatedId));
    QCOMPARE(generatedId.size(), 21);  // "spoutput_" (9) + 12 digits
    QCOMPARE(versus::ui::presets::uiSettings().value(QStringLiteral("stream/target")).toString(),
             generatedId);

    QTRY_COMPARE_WITH_TIMEOUT(sup.state(0), versus::sender::SenderSlotState::Live, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(tab.isLive(), 5000);
    sup.stop(0);
    QTRY_COMPARE_WITH_TIMEOUT(sup.state(0), versus::sender::SenderSlotState::Stopped, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!tab.isLive(), 5000);

    // Stopping and going live again retains the same tab stream ID instead of randomizing a new one.
    QCOMPARE(streamInput->text(), generatedId);
    tab.triggerGoLiveOrStop();
    QCOMPARE(streamInput->text(), generatedId);
    QTRY_COMPARE_WITH_TIMEOUT(sup.state(0), versus::sender::SenderSlotState::Live, 10000);
    sup.stopAll();
}

void TestMainWindow::testAlphaPackingLockedOutForWindowAndCamera() {
    using Access = versus::ui::MainWindowTestAccess;
    auto *source = window_->findChild<QComboBox *>(QStringLiteral("sourceModeSelect"));
    auto *codec = window_->findChild<QComboBox *>(QStringLiteral("codecSelect"));
    auto *packing = Access::alphaPackingSelect(*window_);
    auto *autoScale = Access::packedBitrateAutoScaleCheck(*window_);
    auto *clamp = window_->findChild<QCheckBox *>(QStringLiteral("packedAlphaShoulderClampCheck"));
    auto *resolution = window_->findChild<QComboBox *>(QStringLiteral("resolutionSelect"));
    QVERIFY(source && codec && packing && autoScale && clamp && resolution);

    // Default Window capture locks out SBS packing and allows H.264 1440p/4K.
    source->setCurrentIndex(source->findData(QStringLiteral("window")));
    codec->setCurrentIndex(codec->findData(QStringLiteral("h264")));
    QCoreApplication::processEvents();
    QVERIFY(!packing->isEnabled());
    QCOMPARE(packing->currentData().toString(), QStringLiteral("none"));
    QVERIFY(!autoScale->isEnabled());
    QVERIFY(!clamp->isEnabled());
    QCOMPARE(Access::buildEncoderConfigFromUi(*window_, 1920, 1080, 60, 12000).alphaPacking,
             versus::video::AlphaPacking::None);
    QVERIFY(Access::resolutionPresetEnabled(*window_, QStringLiteral("2560x1440")));
    QVERIFY(Access::resolutionPresetEnabled(*window_, QStringLiteral("3840x2160")));

    // Camera capture also locks out SBS packing.
    source->setCurrentIndex(source->findData(QStringLiteral("camera")));
    QCoreApplication::processEvents();
    QVERIFY(!packing->isEnabled());
    QCOMPARE(packing->currentData().toString(), QStringLiteral("none"));
    QCOMPARE(Access::buildEncoderConfigFromUi(*window_, 1920, 1080, 60, 12000).alphaPacking,
             versus::video::AlphaPacking::None);

    // Switching to Spout2 unlocks SBS packing and restores the saved Spout preference.
    source->setCurrentIndex(source->findData(QStringLiteral("spout")));
    QCoreApplication::processEvents();
    QVERIFY(packing->isEnabled());
    QCOMPARE(packing->currentData().toString(), QStringLiteral("side-by-side-horizontal"));
    QCOMPARE(Access::buildEncoderConfigFromUi(*window_, 1920, 1080, 60, 12000).alphaPacking,
             versus::video::AlphaPacking::SideBySideHorizontal);

    // Explicit Spout preference ("none") survives round-trips through Window capture.
    packing->setCurrentIndex(packing->findData(QStringLiteral("none")));
    QCoreApplication::processEvents();
    source->setCurrentIndex(source->findData(QStringLiteral("window")));
    QCoreApplication::processEvents();
    source->setCurrentIndex(source->findData(QStringLiteral("spout")));
    QCoreApplication::processEvents();
    QCOMPARE(packing->currentData().toString(), QStringLiteral("none"));

    packing->setCurrentIndex(packing->findData(QStringLiteral("side-by-side-horizontal")));
    QCoreApplication::processEvents();
    source->setCurrentIndex(source->findData(QStringLiteral("window")));
    QCoreApplication::processEvents();
    source->setCurrentIndex(source->findData(QStringLiteral("spout")));
    QCoreApplication::processEvents();
    QCOMPARE(packing->currentData().toString(), QStringLiteral("side-by-side-horizontal"));
}

QTEST_MAIN(TestMainWindow)
#include "test_main_window.moc"

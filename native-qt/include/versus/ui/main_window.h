#pragma once

#include <QMainWindow>
#include <QLabel>
#include <QPushButton>
#include <QLineEdit>
#include <QComboBox>
#include <QSpinBox>
#include <QProgressBar>
#include <QCheckBox>
#include <QSystemTrayIcon>
#include <QMenu>
#include <QTimer>
#include <QCloseEvent>
#include <QFuture>
#include <QFutureWatcher>
#include <QIcon>
#include <QColor>
#include <QFormLayout>
#include <QHash>
#include <QVector>

#include "versus/app/versus_app.h"
#include "versus/receiver/receive_settings.h"
#include "versus/receiver/scene_setup_settings.h"
#include "versus/ui/preset_store.h"
#include "versus/ui/window_list_widget.h"
#include "versus/ui/stats_panel.h"

class QVBoxLayout;

namespace versus::ui {

class MainWindowTestAccess;
class CollapsibleSection;
class ReceiveTab;
class SettingsTab;

class MainWindow : public QMainWindow {
    Q_OBJECT

  public:
    struct RuntimeOptions {
        bool persistedSettingsEnabled = true;
        bool systemIntegrationsEnabled = true;
        // Redirects the diagnostics JSON snapshots (and "Open Log Folder") at a test-owned folder.
        QString diagnosticsLogFolderOverride;
    };

    struct ParsedStreamTarget {
        QString streamId;
        QString room;
        QString password;
        bool valid = false;
        bool isUrl = false;
    };

    explicit MainWindow(versus::app::VersusApp *core, QWidget *parent = nullptr);
    MainWindow(
        versus::app::VersusApp *core,
        const RuntimeOptions &runtimeOptions,
        QWidget *parent = nullptr);
    ~MainWindow() override;
    static ParsedStreamTarget parseStreamTargetInput(const QString &input);
    // The id a Stream/URL field should show: a pasted VDO.Ninja URL is kept whole, everything else is
    // the sanitized stream id the wire uses.
    static QString sanitizeStreamTargetForUi(const QString &input);
    static versus::webrtc::IceMode iceModeFromUiValue(const QString &value);

  public slots:
    void updateStats(const StreamStats &stats);
    void requestStop();
    void requestQuit();

  private slots:
    void onWindowSelected(const QString &windowId);
    void onRefreshWindows();
    void onAutoRefreshWindows();
    void onGoLiveClicked();
    void onTrayIconActivated(QSystemTrayIcon::ActivationReason reason);
    void onStatsTimer();
    void onBitratePresetChanged(int index);
    void onResetToDefaults();

  private:
    friend class MainWindowTestAccess;

    void setupUI();
    void setupMenuBar();
    void setupTrayIcon();
    void applyDarkTheme();
    void updateStatus(const QString &text, const QString &statusClass);
    void updateGoLiveButton();
    void refreshWindowList();
    void refreshMicrophoneDevices(const QString &preferredDeviceId = QString());
    void refreshSelectedWindowPreview();
    void refreshPublisherCameraPreview();
    bool alphaWorkflowEffectiveForSelectedCodec() const;
    void syncCodecUiState();
    void syncRoomModeLqUiState();
    void updateAlphaBackgroundColorButton();
    // Greys out the presets the selected codec cannot encode once the packed geometry is applied,
    // force-selects a compatible preset when the current one became invalid, and shows the warning
    // label only while something is blocked.
    void updateResolutionGating();
    void chooseAlphaBackgroundColor();
    void refreshFfmpegStatus();
    void startFfmpegStatusProbe();
    void showFfmpegStatus(const versus::video::FfmpegProbeInfo &info);
    bool hasPendingAsyncOperation() const;
    void loadPersistedSettings();
    bool resetPersistedSettingsToDefaults();
    void showFirewallWarningIfNeeded();
    QString diagnosticsLogFolderPath() const;
    QString startDiagnosticsJsonSessionPath();
    bool writeDiagnosticsJsonSnapshot(const char *reason, bool startNewSession = false);
    void onRecordDiagnosticsJsonToggled(bool checked);
    void maybeQuitAfterPendingOperations();
    void savePersistedSettings();
    void connectPersistedSettingSignals();
    int selectedBitrateKbps() const;
    int requestedBitrateKbps() const;
    bool alphaPackingSelected() const;
    bool packedBitrateAutoScaleActive() const;
    versus::video::EncoderConfig buildEncoderConfigFromUi(
        int width,
        int height,
        int fps,
        int bitrate) const;
    versus::app::StartOptions buildStartOptionsFromUi() const;
    QString audioSourceSummaryText() const;
    QString microphoneSourceSummaryText() const;
    void resetOperatorHealthUi();
    void updateOperatorHealthUi(const versus::app::ConnectionHealth &health);
    void updateAudioMeter(QProgressBar *meter, QLabel *label, float rms, float peak);
    void updateTrayLiveIndicator(bool live);
    void setConfigControlsEnabled(bool enabled);
    void buildConnectionPresetBar(QVBoxLayout *layout);
    void refreshConnectionPresetBar();
    void applyConnectionPreset(int slot);
    void saveConnectionPresetAs(int slot, const QString &name);
    void saveConnectionPreset(int slot);
    void clearConnectionPreset(int slot);
    void removeEmptyTrailingSlots();
    presets::IdentitySettings currentIdentity() const;
    presets::QualitySettings currentQuality() const;
    void applyIdentityToUi(const presets::IdentitySettings &identity);
    void applyQualityToUi(const presets::QualitySettings &quality);
    void persistActivePresetSlots();
    void normalizeStreamIdInput();
    void refreshQualityPresetChips();
    void applyQualityPreset(int slot);
    void saveQualityPreset(int slot);
    void saveQualityPresetAs(int slot, const QString &name);
    void clearQualityPreset(int slot);
    void resetQualityToPreset();
    void ensureQualityDefaults();
    void updatePresetProvenance();
    void buildQualityChipRow(QWidget *parent, QFormLayout *form);
    QString candidateShareLink() const;
    void updateShareLinkState();
    bool confirmShareWhileLive();
    static bool micFeedsPrimarySource(const QString &audioSourceMode, bool includeMicrophone);
    int chooseSaveSlot(presets::StoreKind kind);
    void openClipboardCollabLink();
    void closeEvent(QCloseEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

    versus::app::VersusApp *core_ = nullptr;
    RuntimeOptions runtimeOptions_;

    // UI Components
    WindowListWidget *windowListWidget_ = nullptr;
    QLineEdit *streamIdInput_ = nullptr;
    QLineEdit *roomInput_ = nullptr;
    QLineEdit *passwordInput_ = nullptr;
    QPushButton *passwordRevealButton_ = nullptr;
    QLineEdit *labelInput_ = nullptr;
    QComboBox *sourceModeSelect_ = nullptr;
    QWidget *cameraOptionsPanel_ = nullptr;
    QComboBox *cameraResolutionSelect_ = nullptr;
    QComboBox *cameraFpsSelect_ = nullptr;
    CollapsibleSection *roomSection_ = nullptr;
    CollapsibleSection *audioSection_ = nullptr;
    CollapsibleSection *encodingSection_ = nullptr;
    CollapsibleSection *advancedSection_ = nullptr;
    QFormLayout *roomForm_ = nullptr;
    QFormLayout *audioForm_ = nullptr;
    QFormLayout *encodingForm_ = nullptr;
    // Connection preset bar: 24 buttons exist up front (6 shown by default); the slot
    // count decides visibility, so growing the bar never rebuilds the widget tree.
    QWidget *connectionPresetBar_ = nullptr;
    QVector<QPushButton *> connectionPresetSlots_;
    QPushButton *connectionPresetAddSlots_ = nullptr;
    QPushButton *connectionPresetSave_ = nullptr;
    int activeConnectionSlot_ = -1;
    int activeQualityOverride_ = -1;
    QVector<QPushButton *> qualityPresetChips_;
    QPushButton *qualityPresetSave_ = nullptr;
    QPushButton *qualityPresetReset_ = nullptr;
    QPushButton *qualityPresetAddSlots_ = nullptr;
    QLabel *goingLiveAsLabel_ = nullptr;
    QComboBox *resolutionSelect_ = nullptr;
    // The one-line warning above the resolution combo while H.264 packing rules a preset out.
    QLabel *resolutionGatingLabel_ = nullptr;
    QComboBox *fpsSelect_ = nullptr;
    QComboBox *bitrateSelect_ = nullptr;
    QSpinBox *customBitrateSpin_ = nullptr;
    QSpinBox *viewerLimitSpin_ = nullptr;
    QCheckBox *roomModeLqCheck_ = nullptr;
    QLabel *roomModeLqAvailabilityLabel_ = nullptr;
    QComboBox *iceModeSelect_ = nullptr;
    QCheckBox *remoteControlCheck_ = nullptr;
    QLineEdit *remoteControlTokenInput_ = nullptr;
    QPushButton *remoteControlTokenRevealButton_ = nullptr;
    QComboBox *encoderSelect_ = nullptr;
    QComboBox *codecSelect_ = nullptr;
    QCheckBox *alphaWorkflowCheck_ = nullptr;
    QComboBox *alphaPackingSelect_ = nullptr;
    QCheckBox *packedBitrateAutoScaleCheck_ = nullptr;
    QCheckBox *packedAlphaShoulderClampCheck_ = nullptr;
    QCheckBox *sendPacingCheck_ = nullptr;
    QSpinBox *liveBitrateSpin_ = nullptr;
    QPushButton *liveBitrateApplyButton_ = nullptr;
    QLabel *liveBitrateCurrentLabel_ = nullptr;
    CollapsibleSection *liveTweaksSection_ = nullptr;
    QFormLayout *liveTweaksForm_ = nullptr;
    // The latency bound, in milliseconds, for the queue the pacing toggle above
    // controls: the operator's trade of added delay for smoothness.
    QSpinBox *sendPacingQueueSpin_ = nullptr;
    QComboBox *alphaBackgroundModeSelect_ = nullptr;
    QPushButton *alphaBackgroundColorButton_ = nullptr;
    QLabel *ffmpegStatusLabel_ = nullptr;
    QComboBox *audioSourceSelect_ = nullptr;
    QSpinBox *audioBitrateSpin_ = nullptr;
    QCheckBox *audioEncodingToggle_ = nullptr;
    QWidget *audioEncodingPanel_ = nullptr;
    QComboBox *audioCodecSelect_ = nullptr;
    QCheckBox *audioRedCheck_ = nullptr;
    QLabel *audioEncodingNote_ = nullptr;
    // Shown under the codec row while H.265 is the effective codec: OBS's
    // Browser Source only accepts H.265 from OBS 33.0 (CEF 150), so older OBS
    // rejects the offer and the app falls back to H.264. Measured, not assumed.
    QLabel *codecNote_ = nullptr;
    void updateAudioEncodingControls();
    void refreshMuteButtons();
    void refreshLiveTweaks();
    void applyLiveBitrate(int kbps);
    output::Config outputConfigFromUi() const;
    void switchOutputProtocol();
    void updateOutputControls();
    QComboBox *outputSelect_ = nullptr;
    QWidget *outputPanel_ = nullptr;
    QFormLayout *outputForm_ = nullptr;
    QFormLayout *advancedForm_ = nullptr;
    QFormLayout *audioEncodingForm_ = nullptr;
    QWidget *vdoTargetPanel_ = nullptr;
    QLabel *heroSubtitle_ = nullptr;
    QLabel *outputSummaryLabel_ = nullptr;
    QLabel *outputHelp_ = nullptr;
    QLabel *outputSecretLabel_ = nullptr;
    QLineEdit *outputUrlInput_ = nullptr;
    QLineEdit *outputSecretInput_ = nullptr;
    QPushButton *outputSecretRevealButton_ = nullptr;
    QLineEdit *outputStreamIdInput_ = nullptr;
    QSpinBox *outputLatencySpin_ = nullptr;
    QSpinBox *aacBitrateSpin_ = nullptr;
    QString previousOutput_ = QStringLiteral("vdo");
    bool switchingOutput_ = false;
    QHash<QString, output::Config> outputProfiles_;
    QComboBox *audioChannelsSelect_ = nullptr;
    QCheckBox *includeMicrophoneCheck_ = nullptr;
    QComboBox *microphoneDeviceSelect_ = nullptr;
    QPushButton *microphoneMuteButton_ = nullptr;
    QSpinBox *primaryAudioGainSpin_ = nullptr;
    QSpinBox *microphoneAudioGainSpin_ = nullptr;
    QCheckBox *audioLimiterCheck_ = nullptr;
    QLineEdit *ffmpegPathInput_ = nullptr;
    QLineEdit *ffmpegOptionsInput_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QLabel *shareLabel_ = nullptr;
    QLabel *shareStaleWarning_ = nullptr;
    QWidget *shareSection_ = nullptr;
    QLabel *shareLiveHint_ = nullptr;
    QWidget *goLiveWidget_ = nullptr;
    QWidget *audioSourcesWidget_ = nullptr;
    QLabel *shareLinkNotice_ = nullptr;
    QString lastCopiedShareLink_;
    QPushButton *copyShareLinkButton_ = nullptr;
    QPushButton *openShareLinkButton_ = nullptr;
    QLabel *previewLabel_ = nullptr;
    QLabel *audioLevelLabel_ = nullptr;
    QProgressBar *audioMeter_ = nullptr;
    QLabel *primaryAudioSourceLabel_ = nullptr;
    QProgressBar *primaryAudioMeter_ = nullptr;
    QLabel *primaryAudioLevelLabel_ = nullptr;
    QPushButton *primaryMuteButton_ = nullptr;
    QLabel *muteHeaderLabel_ = nullptr;
    QLabel *microphoneAudioSourceLabel_ = nullptr;
    QProgressBar *microphoneAudioMeter_ = nullptr;
    QLabel *microphoneAudioLevelLabel_ = nullptr;
    QLabel *connectionHealthLabel_ = nullptr;
    QLabel *connectionMediaLabel_ = nullptr;
    QLabel *systemResourceLabel_ = nullptr;
    QLabel *connectionIssueLabel_ = nullptr;
    QLabel *encoderStatusLabel_ = nullptr;
    QPushButton *goLiveButton_ = nullptr;
    StatsPanel *statsPanel_ = nullptr;

    // System tray
    // The Receive page, so shutdown and the window's own actions can reach it later.
    ReceiveTab *receiveTab_ = nullptr;
    SettingsTab *settingsTab_ = nullptr;
    versus::receiver::ReceiveSettings receiveSettings_;
    versus::receiver::SceneSetupSettings sceneSetupSettings_;
    void saveReceiveSettings();
    void saveSceneSetupSettings();
    // Stops every receive card through the tab's supervisor: the clear-frame teardown, in one place.
    void stopReceiveWorkers();

    QSystemTrayIcon *trayIcon_ = nullptr;
    QIcon trayBaseIcon_;
    QMenu *trayMenu_ = nullptr;
    QAction *showHideAction_ = nullptr;
    QAction *goLiveAction_ = nullptr;
    QAction *goLiveMenuAction_ = nullptr;
    QAction *copyShareLinkAction_ = nullptr;
    QAction *copyShareLinkTrayAction_ = nullptr;
    QAction *openShareLinkAction_ = nullptr;
    QAction *openShareLinkTrayAction_ = nullptr;
    QAction *resetDefaultsAction_ = nullptr;
    QAction *minimizeToTrayOnCloseAction_ = nullptr;
    QAction *recordDiagnosticsJsonAction_ = nullptr;

    // Stats timer
    QTimer *statsTimer_ = nullptr;
    QTimer *diagnosticsTimer_ = nullptr;
    QTimer *previewTimer_ = nullptr;
    QTimer *stopWatchdogTimer_ = nullptr;
    QTimer *ffmpegProbeTimer_ = nullptr;
    QFutureWatcher<versus::video::FfmpegProbeInfo> *ffmpegProbeWatcher_ = nullptr;
    quint64 ffmpegProbeRevision_ = 0;
    bool ffmpegProbeRequested_ = false;

    // State
    bool isLive_ = false;
    bool startInProgress_ = false;
    bool stopInProgress_ = false;
    bool reconnectNoticeActive_ = false;
    bool quitRequested_ = false;
    bool quitAfterPendingOps_ = false;
    bool stopAfterPendingStart_ = false;
    bool forceQuitEnabled_ = false;
    bool forceQuitRequested_ = false;
    bool minimizeToTrayOnClose_ = true;
    // Session-only, never persisted: the Help menu toggle decides whether snapshots are written.
    bool recordDiagnosticsJson_ = false;
    QString activeDiagnosticsJsonPath_;
    quint64 diagnosticsSessionSeq_ = 0;
    bool loadingPersistedSettings_ = false;
    bool roomModeLqPreference_ = true;
    // The operator's stored send-pacing intent, kept apart from the checkbox's
    // checked state the same way roomModeLqPreference_ is: on a codec that
    // cannot pace (VP9) the checkbox reads off and disabled, but the choice
    // survives so it applies again on a codec that does pace.
    bool sendPacingPreference_ = false;
    // The stored latency bound in milliseconds, kept beside the intent for the same
    // reason: it applies whether or not the toggle is currently honoured.
    int sendPacingQueueMsPreference_ = 50;
    bool configControlsEnabled_ = true;
    QString previousSourceMode_ = QStringLiteral("window");
    QString preferredWindowAudioSource_ = QStringLiteral("selected-window");
    quint64 startOpId_ = 0;
    quint64 stopOpId_ = 0;
    QFuture<void> startFuture_;
    QFuture<void> stopFuture_;
    QString selectedWindowId_;
    QColor alphaBackgroundColor_ = QColor(0, 255, 0);
};

}  // namespace versus::ui

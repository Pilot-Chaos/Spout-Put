#pragma once

#include <QColor>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QHash>
#include <QJsonObject>
#include <QScrollArea>
#include <QString>
#include <QVector>
#include <QWidget>

#include <functional>
#include <string>

#include "versus/app/versus_app.h"
#include "versus/sender/sender_supervisor.h"
#include "versus/ui/preset_store.h"
#include "versus/ui/stats_panel.h"
#include "versus/video/video_encoder.h"

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QShowEvent;
class QSpinBox;
class QTimer;
class QVBoxLayout;

namespace versus::ui {

class CollapsibleSection;
class MainWindow;
class MainWindowTestAccess;
class SourceEnumerator;
class WindowListWidget;

class SendTab : public QScrollArea {
    Q_OBJECT

  public:
    struct ParsedStreamTarget {
        QString streamId;
        QString room;
        QString password;
        bool valid = false;
        bool isUrl = false;
    };

    using DestinationValidator = std::function<QString(int slot, const QString &destinationKey)>;

    struct Dependencies {
        int slot = 0;
        bool persistedSettingsEnabled = true;
        bool systemIntegrationsEnabled = true;
        SourceEnumerator *sources = nullptr;
        sender::SenderSupervisor *supervisor = nullptr;
        app::VersusApp *testCore = nullptr;  // Non-owning, used only in unit tests.
        DestinationValidator destinationValidator;
    };

    explicit SendTab(const Dependencies &deps, QWidget *parent = nullptr);
    ~SendTab() override;

    static ParsedStreamTarget parseStreamTargetInput(const QString &input);
    static QString sanitizeStreamTargetForUi(const QString &input);
    static webrtc::IceMode iceModeFromUiValue(const QString &value);
    static bool micFeedsPrimarySource(const QString &audioSourceMode, bool includeMicrophone);

    [[nodiscard]] int slot() const { return deps_.slot; }
    [[nodiscard]] bool isLive() const { return isLive_; }
    [[nodiscard]] bool isStarting() const { return startInProgress_; }
    [[nodiscard]] bool isStopping() const { return stopInProgress_; }
    [[nodiscard]] bool isRestarting() const { return restarting_; }
    [[nodiscard]] bool isLiveOrTransitioning() const {
        return isLive_ || startInProgress_ || stopInProgress_ || restarting_;
    }
    [[nodiscard]] bool isExternalOutput() const;
    [[nodiscard]] bool configControlsEnabled() const { return configControlsEnabled_; }
    [[nodiscard]] bool hasSelectedSource() const { return !selectedWindowId_.isEmpty(); }
    [[nodiscard]] int requiredContentWidth() const;

    [[nodiscard]] QString tabLabelHint() const;
    [[nodiscard]] QString oneLineStatusSummary() const;
    [[nodiscard]] QString currentStatusText() const;
    [[nodiscard]] QString currentStatusClass() const { return currentStatusClass_; }
    [[nodiscard]] QString normalizedLiveDestinationKey() const;
    [[nodiscard]] QString candidateShareLink() const;
    [[nodiscard]] QString goLiveButtonText() const;
    [[nodiscard]] bool goLiveButtonEnabled() const;
    [[nodiscard]] QString goLiveActionLabel() const;

    bool confirmShareWhileLive();
    void copyShareLink();
    void openClipboardCollabLink();
    void triggerGoLiveOrStop();
    void requestStop();
    void refreshWindowsAndSources();

    void loadPersistedSettings();
    void savePersistedSettings();
    void resetUiAfterSettingsCleared();
    void refreshPresetsFromStore();

    void syncWithSupervisorState(sender::SenderSlotState state, const QString &detail);
    void applySupervisorStats(const sender::SenderWorkerStats &stats);
    void handleSupervisorRuntimeEvent(const QString &message, bool fatal);
    [[nodiscard]] QJsonObject fallbackDiagnosticsSnapshot() const;

    // Exposed for MainWindowTestAccess compatibility on slot 0.
    versus::video::EncoderConfig buildEncoderConfigFromUi(
        int width,
        int height,
        int fps,
        int bitrate) const;
    versus::app::StartOptions buildStartOptionsFromUi() const;
    sender::SenderStartConfig buildStartConfigFromUi() const;
    int effectiveTargetFps() const;
    void setConfigControlsEnabled(bool enabled);
    void syncCodecUiState();
    void applyQualityPreset(int presetSlot);
    void applyConnectionPreset(int presetSlot);
    void saveConnectionPresetAs(int presetSlot, const QString &name);
    void saveQualityPresetAs(int presetSlot, const QString &name);
    void resetQualityToPreset();
    void removeEmptyTrailingSlots();
    void applyQualityToUi(const presets::QualitySettings &quality);
    void updateShareLinkState();
    void updateOperatorHealthUi(const versus::app::ConnectionHealth &health);
    void applyLiveBitrate(int kbps);
    void refreshMuteButtons();
    void refreshLiveTweaks();
    int selectedBitrateKbps() const;
    int chooseSaveSlot(presets::StoreKind kind);

  protected:
    void showEvent(QShowEvent *event) override;

  signals:
    void stateChanged(int slot);
    void statusChanged(int slot, QString text, QString statusClass);
    void shareLinkStateChanged(int slot);
    void presetsChanged();
    void titleContextChanged(int slot);

  private:
    friend class MainWindow;
    friend class MainWindowTestAccess;

    void setupUI();
    void connectPersistedSettingSignals();
    void updateStatus(const QString &text, const QString &statusClass);
    void updateGoLiveButton();
    void refreshWindowList();
    void refreshMicrophoneDevices(const QString &preferredDeviceId = QString());
    void refreshSelectedWindowPreview();
    QString effectiveCodecValue() const;
    bool alphaWorkflowEffectiveForSelectedCodec() const;
    void syncRoomModeLqUiState();
    void updateAlphaBackgroundColorButton();
    void updateResolutionGating();
    void chooseAlphaBackgroundColor();
    void refreshFfmpegStatus();
    void startFfmpegStatusProbe();
    void showFfmpegStatus(const versus::video::FfmpegProbeInfo &info);
    void onWindowSelected(const QString &windowId);
    void onRefreshWindows();
    void onAutoRefreshWindows();
    void onGoLiveClicked();
    void onBitratePresetChanged(int index);
    void updateAudioEncodingControls();
    output::Config outputConfigFromUi() const;
    void switchOutputProtocol();
    void updateOutputControls();
    int requestedBitrateKbps() const;
    [[nodiscard]] bool alphaPackingSupportedForSource() const;
    bool alphaPackingSelected() const;
    bool packedBitrateAutoScaleActive() const;
    QString audioSourceSummaryText() const;
    QString microphoneSourceSummaryText() const;
    void resetOperatorHealthUi();
    void updateAudioMeter(QProgressBar *meter, QLabel *label, float rms, float peak);
    void buildConnectionPresetBar(QVBoxLayout *layout);
    void refreshConnectionPresetBar();
    void saveConnectionPreset(int presetSlot);
    void clearConnectionPreset(int presetSlot);
    presets::IdentitySettings currentIdentity() const;
    presets::QualitySettings currentQuality() const;
    void applyIdentityToUi(const presets::IdentitySettings &identity);
    void persistActivePresetSlots();
    void normalizeStreamIdInput();
    void refreshQualityPresetChips();
    void saveQualityPreset(int presetSlot);
    void clearQualityPreset(int presetSlot);
    void ensureQualityDefaults();
    void updatePresetProvenance();
    void buildQualityChipRow(QWidget *parent, QFormLayout *form);
    void transitionToStoppedUi(const QString &statusText, const QString &statusClass);

    QString settingsKey(const QString &key) const;
    QVariant readSetting(const QString &key, const QVariant &defaultValue = QVariant()) const;
    void writeSetting(const QString &key, const QVariant &value) const;
    bool containsSetting(const QString &key) const;

    Dependencies deps_;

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
    QCheckBox *autoCodecFallbackCheck_ = nullptr;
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
    QLabel *codecNote_ = nullptr;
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

    QTimer *previewTimer_ = nullptr;
    QTimer *ffmpegProbeTimer_ = nullptr;
    QFutureWatcher<versus::video::FfmpegProbeInfo> *ffmpegProbeWatcher_ = nullptr;
    quint64 ffmpegProbeRevision_ = 0;
    bool ffmpegProbeRequested_ = false;

    bool isLive_ = false;
    bool startInProgress_ = false;
    bool stopInProgress_ = false;
    bool restarting_ = false;
    bool loadingPersistedSettings_ = false;
    bool roomModeLqPreference_ = true;
    bool sendPacingPreference_ = false;
    int sendPacingQueueMsPreference_ = 50;
    QString alphaPackingPreference_ = QStringLiteral("side-by-side-horizontal");
    bool configControlsEnabled_ = true;
    QString previousSourceMode_ = QStringLiteral("window");
    QString preferredWindowAudioSource_ = QStringLiteral("selected-window");
    QString selectedWindowId_;
    std::vector<versus::video::WindowInfo> spoutSenders_;
    QColor alphaBackgroundColor_ = QColor(0, 255, 0);
    QString currentStatusClass_ = QStringLiteral("idle");
    bool liveWindowMinimized_ = false;
    QString liveBaseStatusText_;
    QString liveBaseStatusClass_;
    QString liveShareLink_;
    sender::SenderWorkerStats lastWorkerStats_;
    bool hasLastWorkerStats_ = false;
};

}  // namespace versus::ui

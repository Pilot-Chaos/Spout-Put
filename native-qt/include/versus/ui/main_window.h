#pragma once

#include <QByteArray>
#include <QHash>
#include <QIcon>
#include <QMainWindow>
#include <QMap>
#include <QString>
#include <QSystemTrayIcon>
#include <QVector>

#include <memory>

#include "versus/app/versus_app.h"
#include "versus/diagnostics/codec_probe.h"
#include "versus/receiver/receive_settings.h"
#include "versus/receiver/scene_setup_client.h"
#include "versus/receiver/scene_setup_settings.h"
#include "versus/sender/sender_supervisor.h"
#include "versus/ui/preset_store.h"
#include "versus/ui/send_tab.h"

class QAction;
class QHBoxLayout;
class QLabel;
class QMenu;
class QProcess;
class QPushButton;
class QShortcut;
class QTabWidget;
class QTimer;

namespace versus::ui {

class MainWindowTestAccess;
class ReceiveTab;
class SettingsTab;
class SourceEnumerator;

class MainWindow : public QMainWindow {
    Q_OBJECT

  public:
    static constexpr int kMaxSenderTabs = 8;
    static constexpr int kGpuWarningSenderThreshold = 4;

    using ParsedStreamTarget = SendTab::ParsedStreamTarget;

    struct RuntimeOptions {
        bool persistedSettingsEnabled = true;
        bool systemIntegrationsEnabled = true;
        // Overrides the diagnostics log folder used by Help -> Record Diagnostics JSON.
        QString diagnosticsLogFolderOverride;
        // Uses an alternate receiver worker binary (tests and non-standard packaged layouts).
        QString receiverWorkerExecutable;
    };

    explicit MainWindow(app::VersusApp *testCore = nullptr,
                        QWidget *parent = nullptr);
    MainWindow(app::VersusApp *testCore,
               const RuntimeOptions &options,
               QWidget *parent = nullptr);
    ~MainWindow() override;

    static ParsedStreamTarget parseStreamTargetInput(const QString &input);
    static QString sanitizeStreamTargetForUi(const QString &input);
    static webrtc::IceMode iceModeFromUiValue(const QString &value);
    static bool micFeedsPrimarySource(const QString &audioSourceMode, bool includeMicrophone);

    void requestQuit();
    void requestStop();
    void stopAllSenders();

    [[nodiscard]] int senderTabCount() const { return senderTabs_.size(); }
    [[nodiscard]] SendTab *primarySendTab() const;
    [[nodiscard]] SendTab *sendTabForSlot(int slot) const;
    [[nodiscard]] SendTab *activeOrLastSendTab() const;
    SendTab *addSenderTab(int explicitSlot = -1, bool switchToNew = true);
    bool closeSenderTab(int slot, bool promptIfLive = true);

    [[nodiscard]] QString validateUniqueDestination(int slot, const QString &destinationKey) const;
    [[nodiscard]] QByteArray buildCombinedDiagnosticsJson() const;
    [[nodiscard]] SourceEnumerator *sourceEnumerator() const { return sources_.get(); }
    [[nodiscard]] sender::SenderSupervisor *senderSupervisor() const { return senderSupervisor_.get(); }
    void refreshPeerTransportsAll();

    void initializeCodecCompatibility();
    void runCodecCompatibilityCheck();
    void applyCodecCompatibilityReport(const diag::CodecCompatibilityReport &report, bool persistResult);

  protected:
    void closeEvent(QCloseEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

  private slots:
    void onRecordDiagnosticsJsonToggled(bool checked);
    void onResetToDefaults();
    void onTrayIconActivated(QSystemTrayIcon::ActivationReason reason);
    void onSenderSlotStateChanged(int slot, versus::sender::SenderSlotState state, const QString &detail);
    void onSenderSlotStatsUpdated(int slot, const versus::sender::SenderWorkerStats &stats);
    void onSenderSlotRuntimeEvent(int slot, const QString &message, bool fatal);

  private:
    friend class MainWindowTestAccess;

    void setupMenuBar();
    void setupUI();
    void setupTrayIcon();
    void applyDarkTheme();
    void setupKeyboardShortcuts();
    void showFirewallWarningIfNeeded();

    SendTab *createSendTabForSlot(int slot);
    void insertSendTabSorted(SendTab *tab, bool switchToNew);
    void updateSenderTabVisuals();
    void updateSenderStatusStrip();
    void updateGpuLoadWarningBanner();
    void updateActionStates();
    void updateTrayLiveIndicator();
    void persistOpenSenderSlots() const;
    QVector<int> loadPersistedOpenSenderSlots() const;
    [[nodiscard]] int firstAvailableSenderSlot() const;
    [[nodiscard]] bool anySenderLiveOrTransitioning() const;
    [[nodiscard]] int liveOrTransitioningSenderCount() const;

    void loadPersistedWindowSettings();
    void saveWindowGeometry() const;
    void updateMinimumWindowWidth();
    void saveReceiveSettings();
    void scheduleReceiveSave();
    void saveSceneSetupSettings();
    void stopReceiveWorkers();
    bool resetPersistedSettingsToDefaults();

    QString diagnosticsLogFolderPath() const;
    QString startDiagnosticsJsonSessionPath();
    bool writeDiagnosticsJsonSnapshot(const char *reason, bool startNewSession = false);

    // Forwarding helpers preserving MainWindowTestAccess compatibility on slot 0.
    versus::video::EncoderConfig buildEncoderConfigFromUi(int width, int height, int fps, int bitrate) const;
    versus::app::StartOptions buildStartOptionsFromUi() const;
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

    app::VersusApp *testCore_ = nullptr;
    RuntimeOptions runtimeOptions_;
    std::unique_ptr<SourceEnumerator> sources_;
    std::unique_ptr<sender::SenderSupervisor> senderSupervisor_;

    QTabWidget *mainTabs_ = nullptr;
    QVector<SendTab *> senderTabs_;
    QWidget *newSenderPlaceholder_ = nullptr;
    ReceiveTab *receiveTab_ = nullptr;
    SettingsTab *settingsTab_ = nullptr;
    int lastFocusedSendSlot_ = 0;
    bool tabSyncInProgress_ = false;

    QWidget *senderStatusStrip_ = nullptr;
    QHBoxLayout *senderStatusLayout_ = nullptr;
    QMap<int, QPushButton *> senderStatusChips_;
    QPushButton *receiveStatusChip_ = nullptr;
    QLabel *gpuLoadWarningBanner_ = nullptr;
    QLabel *updateStatusLabel_ = nullptr;

    QAction *goLiveMenuAction_ = nullptr;
    QAction *stopAllSendersMenuAction_ = nullptr;
    QAction *copyShareLinkAction_ = nullptr;
    QAction *openShareLinkAction_ = nullptr;
    QAction *resetDefaultsAction_ = nullptr;
    QAction *minimizeToTrayOnCloseAction_ = nullptr;
    QAction *recordDiagnosticsJsonAction_ = nullptr;

    QSystemTrayIcon *trayIcon_ = nullptr;
    QMenu *trayMenu_ = nullptr;
    QIcon trayBaseIcon_;
    QAction *showHideAction_ = nullptr;
    QAction *goLiveAction_ = nullptr;
    QAction *stopAllSendersTrayAction_ = nullptr;
    QAction *copyShareLinkTrayAction_ = nullptr;
    QAction *openShareLinkTrayAction_ = nullptr;

    bool minimizeToTrayOnClose_ = false;
    bool allowWindowClose_ = false;
    // Test seam: closing must take the same fallback path on a machine with or without a real tray.
    bool forceTrayUnavailableForTesting_ = false;
    bool forceQuitRequested_ = false;
    bool recordDiagnosticsJson_ = false;
    int lastTrayLiveCount_ = -1;
    QString activeDiagnosticsJsonPath_;
    QTimer *diagnosticsTimer_ = nullptr;

    receiver::ReceiveSettings receiveSettings_;
    receiver::SceneSetupSettings sceneSetupSettings_;
    bool suppressReceiveSave_ = false;
    bool resettingSettings_ = false;
    QTimer *receiveSaveTimer_ = nullptr;

    QProcess *codecProbeProcess_ = nullptr;
    QByteArray codecProbeStdoutBuffer_;
    diag::CodecCompatibilityReport codecCompatReport_;
    QVector<QShortcut *> tabShortcuts_;
};

}  // namespace versus::ui

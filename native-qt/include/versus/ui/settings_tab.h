#pragma once

#include <QWidget>

#include "versus/diagnostics/codec_probe.h"
#include "versus/receiver/scene_setup_client.h"

class QCheckBox;
class QGroupBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QThread;

namespace versus::ui {

// Third main tab ("Settings"): holds scene-setup target selection (OBS Studio vs Streamlabs
// Desktop, mutually exclusive and off by default) and the low-trust Lua script helper.
class SettingsTab : public QWidget {
    Q_OBJECT

  public:
    explicit SettingsTab(QWidget *parent = nullptr);
    ~SettingsTab() override;

    [[nodiscard]] receiver::SceneSetupConfig config() const;
    void applyConfig(const receiver::SceneSetupConfig &config);
    void showLuaCopyFeedback(const QString &message);
    void applyCodecCompatibilityReport(const diag::CodecCompatibilityReport &report);
    void setCodecProbeRunning(bool running);

    // Resolves the bundled static setup-receiver-spout.lua script directory if present.
    [[nodiscard]] static QString resolveLuaScriptPath();

  signals:
    void settingsChanged(const versus::receiver::SceneSetupConfig &config);
    void copyLuaNamesRequested();
    void codecProbeRequested();

  private:
    void syncCardEnabledStates();
    void emitConfigChanged();
    void runConnectionTest(receiver::SceneSetupBackend backend);
    void openLuaScriptFolder();

    QLineEdit *sceneNameEdit_ = nullptr;
    QLineEdit *sourcePrefixEdit_ = nullptr;
    QLabel *safetyNoticeLabel_ = nullptr;
    QCheckBox *allowLanCheck_ = nullptr;
    QLabel *allowLanWarningLabel_ = nullptr;

    // OBS Studio card
    QGroupBox *obsCard_ = nullptr;
    QCheckBox *obsEnableCheck_ = nullptr;
    QWidget *obsFieldsHost_ = nullptr;
    QCheckBox *obsAutoConfigCheck_ = nullptr;
    QWidget *obsManualHost_ = nullptr;
    QLineEdit *obsHostEdit_ = nullptr;
    QSpinBox *obsPortSpin_ = nullptr;
    QLineEdit *obsPasswordEdit_ = nullptr;
    QPushButton *obsTestButton_ = nullptr;
    QLabel *obsTestStatus_ = nullptr;

    // Streamlabs Desktop card
    QGroupBox *streamlabsCard_ = nullptr;
    QCheckBox *streamlabsEnableCheck_ = nullptr;
    QWidget *streamlabsFieldsHost_ = nullptr;
    QLineEdit *streamlabsHostEdit_ = nullptr;
    QSpinBox *streamlabsPortSpin_ = nullptr;
    QLineEdit *streamlabsTokenEdit_ = nullptr;
    QPushButton *streamlabsTestButton_ = nullptr;
    QLabel *streamlabsTestStatus_ = nullptr;

    // Low-trust Lua script card
    QGroupBox *luaCard_ = nullptr;
    QPushButton *luaCopyNamesButton_ = nullptr;
    QPushButton *luaOpenFolderButton_ = nullptr;
    QLabel *luaFeedbackLabel_ = nullptr;

    // Hardware Codec Compatibility card
    QGroupBox *codecCompatGroup_ = nullptr;
    QLabel *codecCompatSummary_ = nullptr;
    QTableWidget *codecCompatTable_ = nullptr;
    QPushButton *codecCompatRunButton_ = nullptr;

    // skipConfirm is toggled in the Receive tab's setup dialog; the tab forwards it through
    // applyConfig() and this class returns it from config() so MainWindow persists the current
    // value instead of losing it on the next Settings edit.
    bool skipConfirm_ = false;
    bool testInFlight_ = false;
    // Connection test worker. Joined in ~SettingsTab() so thread-local network state cannot outlive
    // the tab; cleared by the queued finished handler on the GUI thread.
    QThread *testWorker_ = nullptr;
};

}  // namespace versus::ui

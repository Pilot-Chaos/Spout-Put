#pragma once

#include <QStringList>
#include <QVector>
#include <QWidget>

#include <vector>

#include "versus/audio/window_audio_capture_core.h"
#include <memory>

#include "versus/receiver/receive_settings.h"
#include "versus/receiver/receiver_supervisor.h"
#include "versus/receiver/scene_setup_client.h"

class QLabel;
class QPushButton;
class QScrollArea;
class QShowEvent;
class QSpinBox;
class QThread;
class QVBoxLayout;

namespace versus::receiver {
class ReceiverSupervisor;
}

namespace versus::ui {

class ReceiveCard;

struct ReceiveStatusSummary {
    int liveCount = 0;
    int warningCount = 0;
    int connectingCount = 0;
    int failedCount = 0;
    int firstAttentionCard = -1;
    QString text;
    QString tooltip;
};

// The Receive page: a scroll area holding one ReceiveCard per configured stream, plus the card-count
// control and the warning it shows past the recommended ceiling. The tab owns an optional supervisor
// once a card is activated or auto-started; the supervisor owns the worker processes.
class ReceiveTab : public QWidget {
    Q_OBJECT

  public:
    explicit ReceiveTab(QWidget *parent = nullptr);
    ~ReceiveTab() override;

    [[nodiscard]] int cardCount() const;
    void setCardCount(int count);
    [[nodiscard]] ReceiveCard *card(int index) const;
    [[nodiscard]] bool isMaxWarningVisible() const;
    [[nodiscard]] QString maxWarningText() const;

    // Persistence. Loading applies every card's blob; saving writes back only the cards in use.
    void loadFromSettings(const receiver::ReceiveSettings &settings);
    void saveToSettings(receiver::ReceiveSettings *settings) const;

    // The per-card override when nonzero, otherwise the global value, through the settings rule.
    [[nodiscard]] int effectiveBufferMs(int index, int globalMs) const;

    // The global buffer used by cards without a per-card override, exposed so a test reads the
    // control instead of poking at widgets.
    [[nodiscard]] int globalBufferMs() const;
    void setGlobalBufferMs(int ms);

    // Render endpoints the combo lists. The tab is the seam: cards never enumerate devices, which
    // keeps the UI free of a link dependency on the audio renderer.
    void refreshAudioDevices();

    // The supervisor is the runtime. The tab owns it once the window hands one in, or creates one on
    // first activation from the worker beside the app. A card never holds a supervisor and never
    // touches a worker process: it asks the tab, and the tab asks the supervisor.
    void setWorkerExecutable(const QString &path);       // for tests and for the packaged layout
    [[nodiscard]] QString workerExecutable() const;
    void setSupervisorForTesting(versus::receiver::ReceiverSupervisor *supervisor);  // non-owning
    [[nodiscard]] versus::receiver::ReceiverSupervisor *supervisor() const;

    // Activation and teardown. Public so the window (auto-start) and tests drive the same path the
    // card's buttons use. Returns false when the link cannot be played; the card then shows the named
    // failure instead of a worker that starts and dies.
    bool activateCard(int index);
    void deactivateCard(int index);
    void deactivateAll();
    // Runs the auto-start cards once, after the settings are loaded and a supervisor exists.
    void applyAutoStart();
    // Pushes the settings that a running worker accepts live (render endpoint, gain, mute, buffer) and
    // records the ones that need a restart, so a re-activation cannot resurrect stale values.
    void applyRunningSettings(int index);
    // Ensures every UI card owns a supervisor slot, so slot i is UI card i. A supervisor card's config
    // is fixed at addCard(), so a changed link gets a fresh slot instead of silently keeping the old.
    void ensureSupervisorCards();

    // Automatic scene setup (OBS / Streamlabs) and low-trust Lua sender-name export.
    void setSceneSetupConfig(const receiver::SceneSetupConfig &config);
    void setAllowedVideoCodecs(std::vector<std::string> codecs);
    [[nodiscard]] QString formattedLuaSenderNames() const;
    int copyLuaSenderNamesToClipboard();

    [[nodiscard]] ReceiveStatusSummary statusSummary() const;
    // Scrolls the highest-priority card needing attention (Failed -> Warned -> Connecting) into view.
    // Returns the card index scrolled to, or -1 if no card needs attention.
    int focusAttentionCard();

  signals:
    // Emitted when a card asks to activate or stop; the tab immediately drives the supervisor.
    void activateRequested(int index);
    void stopRequested(int index);
    // A field on a card changed: the window persists the cards when this fires.
    void settingsEdited(int index);
    // Fired when the user toggles the "run immediately" option in the scene setup dialog.
    void sceneSetupConfigChanged(const versus::receiver::SceneSetupConfig &config);
    void statusSummaryChanged();

  protected:
    void showEvent(QShowEvent *event) override;

  private:
    void ensureCards(int count);
    [[nodiscard]] QStringList luaSenderNames() const;
    std::vector<versus::audio::AudioDeviceInfo> renderDevices_;
    void updateCountWarning();

    QScrollArea *scrollArea_ = nullptr;
    QWidget *cardsHost_ = nullptr;
    QVBoxLayout *cardsLayout_ = nullptr;
    QSpinBox *countSpin_ = nullptr;
    QSpinBox *globalBufferSpin_ = nullptr;
    QPushButton *sceneSetupAllButton_ = nullptr;
    QLabel *warningLabel_ = nullptr;
    receiver::SceneSetupConfig sceneSetupConfig_;
    std::vector<std::string> allowedVideoCodecs_;
    bool sceneSetupInFlight_ = false;
    // Scene-setup worker. Joined in ~ReceiveTab() before static network teardown; cleared by the
    // queued finished handler on the GUI thread.
    QThread *sceneSetupWorker_ = nullptr;
    // Cards are built once and reused (the preset-bar reasoning): the vector only grows, while
    // configuredCount_ is what the user asked for and what cardCount() reports.
    int configuredCount_ = receiver::ReceiveSettings::kDefaultCardCount;
    QVector<ReceiveCard *> cards_;
    QString workerExecutable_;
    versus::receiver::ReceiverSupervisor *supervisor_ = nullptr;
    std::unique_ptr<versus::receiver::ReceiverSupervisor> ownedSupervisor_;
    bool autoStartApplied_ = false;
    bool supervisorConnected_ = false;
    // UI card index -> the supervisor's card slot, so a restart reuses the same worker slot.
    // Card index -> the config the worker was started with, so diagnostics can name the spout sender
    // and log path the supervisor is actually using.
    QHash<int, versus::receiver::ReceiveCardConfig> runningConfigs_;
    QHash<int, int> supervisorSlots_;
    // Supervisor slot -> UI card index. The supervisor names its cards by slot, and a slot is only the
    // UI index by coincidence: rendering by slot is how card 2 used to update card 0.
    QHash<int, int> uiIndexForSlot_;
    QHash<int, int> lastMeasuredRttMs_;
    void ensureSupervisor();
    void connectSupervisor();
    void applySupervisorState(int index, versus::receiver::ReceiveCardState state, const QString &detail);
    void updateBufferRttWarning(int uiIndex);
    void updateSceneSetupUi();
    void triggerSceneSetup(const QVector<int> &cardIndices);
};

}  // namespace versus::ui

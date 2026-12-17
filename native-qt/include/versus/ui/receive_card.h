#pragma once

#include <QString>
#include <QWidget>

#include <optional>
#include <vector>

#include "versus/audio/window_audio_capture_core.h"
#include "versus/receiver/receive_settings.h"
#include "versus/receiver/scene_setup_client.h"

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSlider;
class QSpinBox;

namespace versus::ui {

class CollapsibleSection;

// The card reads and writes the same struct the settings store persists; the alias keeps the
// header readable without pulling receiver:: into every signature below.
using ReceiveCardSettings = versus::receiver::ReceiveCardSettings;

// The spec's five card states. They are a UI projection of the supervisor's four, plus
// "Reconnecting" for the restart a user can see; nothing here talks to a worker yet - the card
// accepts a state and renders it, and a fresh card rests in Stopped.
enum class ReceiveCardUiState {
    Stopped,
    Starting,
    Live,
    Reconnecting,
    Failed,
};

// One configured stream: url and label, an Activate/Stop button, a one-line status, an auto-start
// toggle, and a collapsible advanced section. Object names follow the plan so the tests can find
// every part by name: receiveCard<i>, ...Url, ...Label, ...Activate, ...Status, ...AutoStart,
// ...SpoutName, ...AudioDevice, ...Volume, ...Mute, ...BufferMs, ...SplitPoint, ...LimitedRange,
// ...AlphaGain, ...AlphaLift, ...SenderPacksSbs, ...Stats.
class ReceiveCard : public QWidget {
    Q_OBJECT

  public:
    explicit ReceiveCard(int index, QWidget *parent = nullptr);

    [[nodiscard]] int index() const { return index_; }
    // The CollapsibleSection id, which also decides the persistence key ui/sections/<id>Open.
    [[nodiscard]] QString sectionId() const;
    [[nodiscard]] ReceiveCardUiState state() const { return state_; }
    [[nodiscard]] QString statusText() const;

    void setState(ReceiveCardUiState state, const QString &detail = {});
    // The settings this card would persist. The caller saves it; the card never touches QSettings
    // itself except for its own section-open flag, which CollapsibleSection owns.
    [[nodiscard]] ReceiveCardSettings settings() const;
    void applySettings(const ReceiveCardSettings &settings);

    [[nodiscard]] bool isAutoStartEnabled() const;

    // The states in which the button stops an active card instead of starting one. Deliberately one
    // predicate for both the label and the click: they disagreed once, and a Stop that emitted Activate
    // did nothing at all, because the supervisor's activate is a no-op for a card already starting.
    [[nodiscard]] static bool isRunningState(ReceiveCardUiState state);

    // The link as typed. The tab parses it before it builds a worker config, so an unparsable link is
    // a named failure on the card instead of a worker that starts and dies.
    [[nodiscard]] QString link() const;

    // Supervisor-derived detail: restarts, the decode stats, and optional RTT. Rendered under the
    // status line, which is where a reader looks after a reconnect.
    void setSupervisorDetails(int restarts, double fps, int bitrateKbps,
                              std::optional<int> rttMs = std::nullopt);
    [[nodiscard]] QString supervisorDetailsText() const;

    // Returns the recommended playout buffer in ms (rounded up to 10 ms, capped at kMaxBufferMs)
    // when a live link's RTT is high enough that the current effective buffer is too small to
    // absorb NACK/RTX retransmission jitter; returns 0 when no warning is needed.
    [[nodiscard]] static int recommendedBufferMsForRtt(int rttMs, int effectiveBufferMs);
    void setBufferRttWarning(int rttMs, int recommendedBufferMs);
    [[nodiscard]] bool hasBufferRttWarning() const { return lowBufferRecommendedMs_ > 0; }

    // The render devices the tab hands in; the card does not enumerate them itself so the UI stays
    // free of a link dependency on the audio renderer.
    void setAudioDevices(const std::vector<versus::audio::AudioDeviceInfo> &devices);
    // What the worker would be told to publish as: the typed name, or "SpoutPut: <label>" where the
    // label falls back to the stream id.
    [[nodiscard]] QString effectiveSpoutName() const;
    [[nodiscard]] QString derivedLabel() const;
    [[nodiscard]] bool hasValidLink() const;
    void setSceneSetupBackend(versus::receiver::SceneSetupBackend backend);

  signals:
    // Requests only: the tab decides what, if anything, happens. No worker is wired yet.
    void activateRequested(int index);
    void stopRequested(int index);
    void settingsEdited(int index);
    void sceneSetupRequested(int index);
    void statusChanged(int index);

  private:
    [[nodiscard]] QWidget *buildAdvancedSection();
    void preserveSelection(const QString &selected);
    void refreshStatusAppearance();
    void updateSceneSetupButton();
    // The label the URL implies, without consulting the label field (derivedLabel() prefers a typed
    // label; the auto-fill must not read itself).
    [[nodiscard]] QString labelFromLink() const;
    void updateAutoLabel();

    int index_ = 0;
    ReceiveCardUiState state_ = ReceiveCardUiState::Stopped;
    QString detail_;
    QString supervisorDetailsText_;
    int warningRttMs_ = 0;
    int lowBufferRecommendedMs_ = 0;
    // The value updateAutoLabel() wrote last: a URL edit refreshes the label only while the user has
    // not typed a custom one.
    QString labelAuto_;

    QLineEdit *urlEdit_ = nullptr;
    QLineEdit *labelEdit_ = nullptr;
    QPushButton *activateButton_ = nullptr;
    QPushButton *muteButton_ = nullptr;
    QPushButton *sceneSetupButton_ = nullptr;
    versus::receiver::SceneSetupBackend sceneSetupBackend_ =
        versus::receiver::SceneSetupBackend::None;
    QLabel *statusLabel_ = nullptr;
    QCheckBox *autoStartCheck_ = nullptr;
    CollapsibleSection *advanced_ = nullptr;

    QLineEdit *spoutNameEdit_ = nullptr;
    QComboBox *audioDeviceCombo_ = nullptr;
    QSlider *volumeSlider_ = nullptr;
    QLabel *volumeValueLabel_ = nullptr;
    QSpinBox *bufferSpin_ = nullptr;
    QDoubleSpinBox *splitSpin_ = nullptr;
    QSlider *splitSlider_ = nullptr;
    QCheckBox *limitedRangeCheck_ = nullptr;
    QDoubleSpinBox *alphaGainSpin_ = nullptr;
    QSlider *alphaGainSlider_ = nullptr;
    QDoubleSpinBox *alphaLiftSpin_ = nullptr;
    QSlider *alphaLiftSlider_ = nullptr;
    QCheckBox *senderPacksSbsCheck_ = nullptr;
    QLabel *statsLabel_ = nullptr;
};

}  // namespace versus::ui

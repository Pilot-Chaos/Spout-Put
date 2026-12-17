#pragma once

#include <QString>
#include <QWidget>

#include <vector>

#include "versus/audio/window_audio_capture_core.h"
#include "versus/receiver/receive_settings.h"

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPushButton;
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
// ...AlphaGain, ...AlphaLift, ...Stats.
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

    // The link as typed. The tab parses it before it builds a worker config, so an unparsable link is
    // a named failure on the card instead of a worker that starts and dies.
    [[nodiscard]] QString link() const;

    // Supervisor-derived detail: restarts and the decode stats. Rendered under the status line, which
    // is where a reader looks after a reconnect.
    void setSupervisorDetails(int restarts, double fps, int bitrateKbps);
    [[nodiscard]] QString supervisorDetailsText() const;

    // The render devices the tab hands in; the card does not enumerate them itself so the UI stays
    // free of a link dependency on the audio renderer.
    void setAudioDevices(const std::vector<versus::audio::AudioDeviceInfo> &devices);
    // What the worker would be told to publish as: the typed name, or "SpoutPut: <label>" where the
    // label falls back to the stream id.
    [[nodiscard]] QString effectiveSpoutName() const;
    [[nodiscard]] QString derivedLabel() const;

  signals:
    // Requests only: the tab decides what, if anything, happens. No worker is wired yet.
    void activateRequested(int index);
    void stopRequested(int index);
    void settingsEdited(int index);

  private:
    [[nodiscard]] QWidget *buildAdvancedSection();
    void preserveSelection(const QString &selected);
    void refreshStatusAppearance();
    void disableAutoStartAfterLaunch();

    int index_ = 0;
    ReceiveCardUiState state_ = ReceiveCardUiState::Stopped;
    QString detail_;
    QString supervisorDetailsText_;

    QLineEdit *urlEdit_ = nullptr;
    QLineEdit *labelEdit_ = nullptr;
    QPushButton *activateButton_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QCheckBox *autoStartCheck_ = nullptr;
    CollapsibleSection *advanced_ = nullptr;

    QLineEdit *spoutNameEdit_ = nullptr;
    QComboBox *audioDeviceCombo_ = nullptr;
    QSpinBox *volumeSpin_ = nullptr;
    QCheckBox *muteCheck_ = nullptr;
    QSpinBox *bufferSpin_ = nullptr;
    QDoubleSpinBox *splitSpin_ = nullptr;
    QCheckBox *limitedRangeCheck_ = nullptr;
    QDoubleSpinBox *alphaGainSpin_ = nullptr;
    QDoubleSpinBox *alphaLiftSpin_ = nullptr;
    QLabel *statsLabel_ = nullptr;
};

}  // namespace versus::ui

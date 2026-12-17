#include "versus/ui/receive_card.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QVBoxLayout>

#include "versus/receiver/receive_url.h"
#include "versus/ui/collapsible_section.h"

#include <QSignalBlocker>

#include <algorithm>

namespace versus::ui {

namespace {

QString objectNameFor(int index, const char *suffix)
{
    return QStringLiteral("receiveCard%1%2").arg(index).arg(QString::fromLatin1(suffix));
}

QString stateText(ReceiveCardUiState state)
{
    switch (state) {
        case ReceiveCardUiState::Stopped:
            return QStringLiteral("Stopped");
        case ReceiveCardUiState::Starting:
            return QStringLiteral("Connecting...");
        case ReceiveCardUiState::Reconnecting:
            return QStringLiteral("Reconnecting...");
        case ReceiveCardUiState::Live:
            return QStringLiteral("Live");
        case ReceiveCardUiState::Failed:
            return QStringLiteral("Failed");
    }
    return {};
}

// Same palette as the send side (main_window.cpp COLOR_ACCENT / COLOR_RED / COLOR_YELLOW /
// COLOR_TEXT_DIM): the receive and send status lines should read as one system.
QString statusColor(ReceiveCardUiState state)
{
    switch (state) {
        case ReceiveCardUiState::Live:
            return QStringLiteral("#00c2ff");
        case ReceiveCardUiState::Failed:
            return QStringLiteral("#ff4d5a");
        case ReceiveCardUiState::Starting:
        case ReceiveCardUiState::Reconnecting:
            return QStringLiteral("#f0b84d");
        case ReceiveCardUiState::Stopped:
            break;
    }
    return QStringLiteral("#89a2ba");
}

// Ignore mouse wheel on ReceiveCard inputs so scrolling over the card scrolls the page rather
// than accidentally changing settings (open combo popups still scroll their item list).
class ReceiveWheelIgnoreFilter final : public QObject {
  public:
    explicit ReceiveWheelIgnoreFilter(QObject *parent) : QObject(parent) {}

  protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() != QEvent::Wheel) {
            return QObject::eventFilter(watched, event);
        }
        if (auto *combo = qobject_cast<QComboBox *>(watched)) {
            if (combo->view() && combo->view()->isVisible()) {
                return QObject::eventFilter(watched, event);
            }
        }
        event->ignore();
        return true;
    }
};

void installWheelIgnore(QWidget *widget)
{
    if (widget == nullptr) {
        return;
    }
    widget->setFocusPolicy(Qt::StrongFocus);
    widget->installEventFilter(new ReceiveWheelIgnoreFilter(widget));
}

}  // namespace

ReceiveCard::ReceiveCard(int index, QWidget *parent)
    : QWidget(parent), index_(index)
{
    setObjectName(QStringLiteral("receiveCard%1").arg(index_));

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);

    if (index_ > 0) {
        // A rule between cards, not around them: the cards are a list, and the border on a widget
        // that does not paint its own background would only draw when the style says so.
        auto *divider = new QFrame(this);
        divider->setObjectName(objectNameFor(index_, "Divider"));
        divider->setFrameShape(QFrame::HLine);
        divider->setFrameShadow(QFrame::Plain);
        layout->addWidget(divider);
    }

    auto *header = new QWidget(this);
    auto *headerLayout = new QGridLayout(header);
    headerLayout->setContentsMargins(0, 0, 0, 0);
    // The label is the card's identity once a link exists, so it takes the primary row; the link
    // itself sits where the status line used to be. Activate and Mute stay beside the identity.
    headerLayout->setColumnStretch(0, 6);  // Label
    headerLayout->setColumnStretch(1, 3);  // Activate
    headerLayout->setColumnStretch(2, 1);  // Mute

    const QString cardName = QStringLiteral("Receive card %1").arg(index_ + 1);
    labelEdit_ = new QLineEdit(header);
    labelEdit_->setObjectName(objectNameFor(index_, "Label"));
    labelEdit_->setAccessibleName(cardName + QStringLiteral(" label"));
    labelEdit_->setPlaceholderText(QStringLiteral("Label (auto from the link)"));
    headerLayout->addWidget(labelEdit_, 0, 0);

    activateButton_ = new QPushButton(QStringLiteral("Activate"), header);
    activateButton_->setObjectName(objectNameFor(index_, "Activate"));
    headerLayout->addWidget(activateButton_, 0, 1);

    muteButton_ = new QPushButton(QStringLiteral("Mute"), header);
    muteButton_->setObjectName(objectNameFor(index_, "Mute"));
    muteButton_->setAccessibleName(cardName + QStringLiteral(" mute"));
    muteButton_->setCheckable(true);
    muteButton_->setToolTip(QStringLiteral("Applied inside the worker, so Streamlabs' capture follows "
                                           "it instead of going silent."));
    headerLayout->addWidget(muteButton_, 0, 2);

    urlEdit_ = new QLineEdit(header);
    urlEdit_->setObjectName(objectNameFor(index_, "Url"));
    urlEdit_->setAccessibleName(cardName + QStringLiteral(" VDO.Ninja link"));
    urlEdit_->setPlaceholderText(QStringLiteral("VDO.Ninja link or stream id"));
    headerLayout->addWidget(urlEdit_, 1, 0, 1, 3);

    // Bottom line: auto-start, the status between it and the volume, then the volume control. The
    // stretches keep the status centred rather than stacking it under the label.
    auto *bottomRow = new QWidget(header);
    auto *bottomLayout = new QHBoxLayout(bottomRow);
    bottomLayout->setContentsMargins(0, 0, 0, 0);
    bottomLayout->setSpacing(12);

    autoStartCheck_ = new QCheckBox(QStringLiteral("Start automatically on launch"), bottomRow);
    autoStartCheck_->setObjectName(objectNameFor(index_, "AutoStart"));
    autoStartCheck_->setAccessibleName(cardName + QStringLiteral(" start automatically on launch"));
    autoStartCheck_->setChecked(false);
    bottomLayout->addWidget(autoStartCheck_);
    bottomLayout->addStretch(1);

    statusLabel_ = new QLabel(stateText(state_), bottomRow);
    statusLabel_->setObjectName(objectNameFor(index_, "Status"));
    statusLabel_->setAlignment(Qt::AlignCenter);
    bottomLayout->addWidget(statusLabel_);
    bottomLayout->addStretch(1);

    auto *volumeHost = new QWidget(bottomRow);
    auto *volumeRow = new QHBoxLayout(volumeHost);
    volumeRow->setContentsMargins(0, 0, 0, 0);
    auto *volumeLabel = new QLabel(QStringLiteral("Volume"), volumeHost);
    volumeSlider_ = new QSlider(Qt::Horizontal, volumeHost);
    volumeSlider_->setObjectName(objectNameFor(index_, "Volume"));
    volumeSlider_->setAccessibleName(cardName + QStringLiteral(" volume"));
    volumeSlider_->setRange(0, 100);
    volumeSlider_->setValue(100);
    volumeValueLabel_ = new QLabel(QStringLiteral("100"), volumeHost);
    volumeValueLabel_->setObjectName(objectNameFor(index_, "VolumeValue"));
    volumeValueLabel_->setMinimumWidth(28);
    volumeRow->addWidget(volumeLabel);
    volumeRow->addWidget(volumeSlider_, 1);
    volumeRow->addWidget(volumeValueLabel_);
    bottomLayout->addWidget(volumeHost);
    headerLayout->addWidget(bottomRow, 2, 0, 1, 3);

    layout->addWidget(header);
    advanced_ = new CollapsibleSection(sectionId(), QStringLiteral("Advanced"),
                                       buildAdvancedSection(), false, this);
    sceneSetupButton_ = new QPushButton(QStringLiteral("Setup in OBS"), this);
    sceneSetupButton_->setObjectName(objectNameFor(index_, "SceneSetup"));
    sceneSetupButton_->setAccessibleName(cardName + QStringLiteral(" scene setup"));
    sceneSetupButton_->setVisible(false);
    advanced_->setHeaderAccessoryWidget(sceneSetupButton_);
    layout->addWidget(advanced_);

    connect(sceneSetupButton_, &QPushButton::clicked, this,
            [this]() { emit sceneSetupRequested(index_); });

    connect(activateButton_, &QPushButton::clicked, this, [this]() {
        if (isRunningState(state_)) {
            emit stopRequested(index_);
            return;
        }
        emit activateRequested(index_);
    });
    connect(urlEdit_, &QLineEdit::textEdited, this, [this]() {
        updateAutoLabel();
        updateSceneSetupButton();
        emit settingsEdited(index_);
    });
    connect(labelEdit_, &QLineEdit::textEdited, this, [this]() { emit settingsEdited(index_); });
    connect(autoStartCheck_, &QCheckBox::toggled, this, [this]() { emit settingsEdited(index_); });
    connect(muteButton_, &QPushButton::toggled, this, [this]() { emit settingsEdited(index_); });
    connect(volumeSlider_, &QSlider::valueChanged, this, [this](int value) {
        volumeValueLabel_->setText(QString::number(value));
        emit settingsEdited(index_);
    });
    // Everything below reaches the worker (sender name, render endpoint, gain, buffer, unpack
    // tuning), so an edit has to persist and be pushed to a running worker through the tab.
    for (QLineEdit *edit : {spoutNameEdit_}) {
        connect(edit, &QLineEdit::textEdited, this, [this]() { emit settingsEdited(index_); });
    }
    for (QComboBox *combo : {audioDeviceCombo_}) {
        connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
                [this]() { emit settingsEdited(index_); });
    }
    for (QSpinBox *spin : {bufferSpin_}) {
        connect(spin, QOverload<int>::of(&QSpinBox::valueChanged), this,
                [this]() { emit settingsEdited(index_); });
    }
    connect(splitSlider_, &QSlider::valueChanged, this, [this](int value) {
        const QSignalBlocker blocker(splitSpin_);
        splitSpin_->setValue(value / 1000.0);
        emit settingsEdited(index_);
    });
    connect(splitSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
            [this](double value) {
                const QSignalBlocker blocker(splitSlider_);
                splitSlider_->setValue(qRound(value * 1000.0));
                emit settingsEdited(index_);
            });
    // Slider and spin box are two views of one alpha value; the blockers keep the pair from echoing.
    connect(alphaGainSlider_, &QSlider::valueChanged, this, [this](int value) {
        const QSignalBlocker blocker(alphaGainSpin_);
        alphaGainSpin_->setValue(value / 100.0);
        emit settingsEdited(index_);
    });
    connect(alphaGainSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
            [this](double value) {
                const QSignalBlocker blocker(alphaGainSlider_);
                alphaGainSlider_->setValue(qRound(value * 100.0));
                emit settingsEdited(index_);
            });
    connect(alphaLiftSlider_, &QSlider::valueChanged, this, [this](int value) {
        const QSignalBlocker blocker(alphaLiftSpin_);
        alphaLiftSpin_->setValue(value / 100.0);
        emit settingsEdited(index_);
    });
    connect(alphaLiftSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
            [this](double value) {
                const QSignalBlocker blocker(alphaLiftSlider_);
                alphaLiftSlider_->setValue(qRound(value * 100.0));
                emit settingsEdited(index_);
            });
    for (QCheckBox *check : {limitedRangeCheck_, senderPacksSbsCheck_}) {
        connect(check, &QCheckBox::toggled, this, [this]() { emit settingsEdited(index_); });
    }

    refreshStatusAppearance();
}

QString ReceiveCard::sectionId() const
{
    return QStringLiteral("receiveCard%1").arg(index_);
}

QString ReceiveCard::statusText() const
{
    QString text;
    if (state_ == ReceiveCardUiState::Live && lowBufferRecommendedMs_ > 0) {
        text = QStringLiteral("%1: High RTT (%2 ms) \u2014 set buffer override to %3 ms")
                   .arg(stateText(state_))
                   .arg(warningRttMs_)
                   .arg(lowBufferRecommendedMs_);
    } else if (state_ == ReceiveCardUiState::Failed || state_ == ReceiveCardUiState::Live) {
        text = detail_.isEmpty() ? stateText(state_)
                                 : QStringLiteral("%1: %2").arg(stateText(state_), detail_);
    } else {
        text = detail_.isEmpty() ? stateText(state_)
                                 : QStringLiteral("%1 %2").arg(stateText(state_), detail_);
    }
    // Supervisor numbers (restarts, fps, bitrate) ride on the same line: they are what a reader looks
    // for after a reconnect, and a second label would compete with the status.
    if (!supervisorDetailsText_.isEmpty()) {
        text += QStringLiteral("  \u00b7  ") + supervisorDetailsText_;
    }
    return text;
}

void ReceiveCard::setState(ReceiveCardUiState state, const QString &detail)
{
    const bool clearedWarning =
        state != ReceiveCardUiState::Live && (warningRttMs_ != 0 || lowBufferRecommendedMs_ != 0);
    const bool changed = (state_ != state || detail_ != detail || clearedWarning);
    state_ = state;
    detail_ = detail;
    if (state_ != ReceiveCardUiState::Live) {
        warningRttMs_ = 0;
        lowBufferRecommendedMs_ = 0;
    }
    refreshStatusAppearance();
    if (changed) {
        emit statusChanged(index_);
    }
}

int ReceiveCard::recommendedBufferMsForRtt(int rttMs, int effectiveBufferMs)
{
    // Only warn on high-RTT links (>= 100 ms); domestic/LAN links intentionally run low
    // playout buffers and adaptive NACK handles minor loss without nagging.
    if (rttMs < 100) {
        return 0;
    }
    const int clampedBuf =
        std::clamp(effectiveBufferMs, 0, versus::receiver::ReceiveSettings::kMaxBufferMs);
    // Target ~RTT + 20 ms rounded up to the nearest 10 ms, capped at kMaxBufferMs (250 ms).
    const int target = std::min(versus::receiver::ReceiveSettings::kMaxBufferMs,
                                ((rttMs + 29) / 10) * 10);
    // 20 ms hysteresis prevents flickering near the threshold and never warns once already at max.
    if (clampedBuf + 20 >= target) {
        return 0;
    }
    return target;
}

void ReceiveCard::setBufferRttWarning(int rttMs, int recommendedBufferMs)
{
    const int nextRtt = (state_ == ReceiveCardUiState::Live && recommendedBufferMs > 0) ? rttMs : 0;
    const int nextRec = (state_ == ReceiveCardUiState::Live && recommendedBufferMs > 0)
                            ? recommendedBufferMs
                            : 0;
    if (warningRttMs_ == nextRtt && lowBufferRecommendedMs_ == nextRec) {
        return;
    }
    warningRttMs_ = nextRtt;
    lowBufferRecommendedMs_ = nextRec;
    refreshStatusAppearance();
    emit statusChanged(index_);
}

void ReceiveCard::refreshStatusAppearance()
{
    const QString text = statusText();
    if (statusLabel_->text() != text) {
        statusLabel_->setText(text);
    }
    // Same palette as the send side's status line; the class name is not a stylesheet key because the
    // receive page carries no per-class QSS of its own.
    const bool lowBufferWarn =
        state_ == ReceiveCardUiState::Live && lowBufferRecommendedMs_ > 0;
    const bool bold = state_ == ReceiveCardUiState::Live;
    const QString color =
        lowBufferWarn ? QStringLiteral("#f0b84d") : statusColor(state_);
    const QString style = QStringLiteral("color: %1; font-weight: %2;")
                              .arg(color, bold ? QStringLiteral("bold") : QStringLiteral("normal"));
    if (statusLabel_->styleSheet() != style) {
        statusLabel_->setStyleSheet(style);
    }
    if (lowBufferWarn) {
        const QString streamPrefix =
            detail_.isEmpty() ? QString() : QStringLiteral("%1 — ").arg(detail_);
        statusLabel_->setToolTip(
            QStringLiteral("%1Measured RTT is %2 ms. Increase this card's Advanced -> Buffer "
                           "override to %3 ms (or raise Global buffer) to clear this warning.")
                .arg(streamPrefix)
                .arg(warningRttMs_)
                .arg(lowBufferRecommendedMs_));
    } else if (!statusLabel_->toolTip().isEmpty()) {
        statusLabel_->setToolTip(QString());
    }

    // At rest the card offers Activate; once a stream is starting or live the same button is Stop.
    // The Activate/Stop button is never disabled: a card the user cannot press is the bug this repairs.
    const bool running = isRunningState(state_);
    // Link, label and Spout name are baked into the worker Start command; editing them live would
    // show a new identity while the worker kept the old one, so they are read-only until Stop.
    if (urlEdit_ != nullptr) {
        urlEdit_->setEnabled(!running);
    }
    if (labelEdit_ != nullptr) {
        labelEdit_->setEnabled(!running);
    }
    if (spoutNameEdit_ != nullptr) {
        spoutNameEdit_->setEnabled(!running);
    }
    const QString btnText = running ? QStringLiteral("Stop") : QStringLiteral("Activate");
    if (activateButton_->text() != btnText) {
        activateButton_->setText(btnText);
    }
    const QString activateName =
        QStringLiteral("%1 receive card %2").arg(btnText).arg(index_ + 1);
    if (activateButton_->accessibleName() != activateName) {
        activateButton_->setAccessibleName(activateName);
    }
    if (!activateButton_->isEnabled()) {
        activateButton_->setEnabled(true);
    }
}

QWidget *ReceiveCard::buildAdvancedSection()
{
    const QString cardName = QStringLiteral("Receive card %1").arg(index_ + 1);
    auto *content = new QWidget(this);
    auto *form = new QFormLayout(content);

    spoutNameEdit_ = new QLineEdit(content);
    spoutNameEdit_->setObjectName(objectNameFor(index_, "SpoutName"));
    spoutNameEdit_->setAccessibleName(cardName + QStringLiteral(" Spout sender name"));
    spoutNameEdit_->setPlaceholderText(QStringLiteral("SpoutPut: <label>"));
    form->addRow(QStringLiteral("Spout sender name"), spoutNameEdit_);

    audioDeviceCombo_ = new QComboBox(content);
    audioDeviceCombo_->setObjectName(objectNameFor(index_, "AudioDevice"));
    audioDeviceCombo_->setAccessibleName(cardName + QStringLiteral(" output audio device"));
    // The tab fills the real devices in; the default entry exists from the start so a card without
    // an enumeration still means "system default" rather than "nothing selected".
    audioDeviceCombo_->addItem(QStringLiteral("System default"), QString());
    installWheelIgnore(audioDeviceCombo_);
    form->addRow(QStringLiteral("Output audio device"), audioDeviceCombo_);

    bufferSpin_ = new QSpinBox(content);
    bufferSpin_->setObjectName(objectNameFor(index_, "BufferMs"));
    bufferSpin_->setAccessibleName(cardName + QStringLiteral(" buffer override"));
    bufferSpin_->setRange(0, versus::receiver::ReceiveSettings::kMaxBufferMs);
    bufferSpin_->setSuffix(QStringLiteral(" ms"));
    bufferSpin_->setSpecialValueText(QStringLiteral("Global"));
    bufferSpin_->setToolTip(QStringLiteral(
        "Global uses the page-level Global buffer; any positive value overrides it for this card."));
    installWheelIgnore(bufferSpin_);
    form->addRow(QStringLiteral("Buffer override"), bufferSpin_);

    // The card's explicit layout opt-in. A publisher before 0.3 (the shipped 0.2.82) packs SBS but
    // never sends the packed-sbs-v1 announcement, so the worker has no honest signal; guessing from
    // the geometry would halve a genuine 2:1 opaque source.
    senderPacksSbsCheck_ = new QCheckBox(content);
    senderPacksSbsCheck_->setObjectName(objectNameFor(index_, "SenderPacksSbs"));
    senderPacksSbsCheck_->setAccessibleName(cardName + QStringLiteral(" sender packs SBS (2W x H)"));
    senderPacksSbsCheck_->setChecked(false);
    senderPacksSbsCheck_->setToolTip(
        QStringLiteral("For publishers that pack SBS 2W x H without sending the packed-sbs-v1 "
                       "announcement (0.2.82). Leave it off for streams that announce it, or for "
                       "ordinary W x H video: with it off an unannounced 2W x H frame stays opaque. "
                       "Takes effect on the next Start of this card; a running stream keeps its layout."));
    form->addRow(QStringLiteral("Sender packs SBS (2W x H)"), senderPacksSbsCheck_);

    limitedRangeCheck_ = new QCheckBox(content);
    limitedRangeCheck_->setObjectName(objectNameFor(index_, "LimitedRange"));
    limitedRangeCheck_->setAccessibleName(cardName + QStringLiteral(" expand limited-range alpha"));
    // On by default: the bundled encoders and every browser test so far send limited range.
    limitedRangeCheck_->setChecked(true);
    form->addRow(QStringLiteral("Expand limited-range alpha"), limitedRangeCheck_);

    // Gain and lift mirror the sender's shader controls: a slider for the eye, a spin box for the
    // exact value, both writing the same setting.
    auto *gainHost = new QWidget(content);
    auto *gainRow = new QHBoxLayout(gainHost);
    gainRow->setContentsMargins(0, 0, 0, 0);
    alphaGainSlider_ = new QSlider(Qt::Horizontal, gainHost);
    alphaGainSlider_->setObjectName(objectNameFor(index_, "AlphaGainSlider"));
    alphaGainSlider_->setAccessibleName(cardName + QStringLiteral(" alpha gain slider"));
    alphaGainSlider_->setRange(0, 400);
    alphaGainSlider_->setValue(100);
    installWheelIgnore(alphaGainSlider_);
    alphaGainSpin_ = new QDoubleSpinBox(gainHost);
    alphaGainSpin_->setObjectName(objectNameFor(index_, "AlphaGain"));
    alphaGainSpin_->setAccessibleName(cardName + QStringLiteral(" alpha gain"));
    alphaGainSpin_->setRange(0.0, 4.0);
    alphaGainSpin_->setDecimals(2);
    alphaGainSpin_->setSingleStep(0.05);
    alphaGainSpin_->setValue(1.0);
    installWheelIgnore(alphaGainSpin_);
    gainRow->addWidget(alphaGainSlider_, 1);
    gainRow->addWidget(alphaGainSpin_);
    form->addRow(QStringLiteral("Alpha gain"), gainHost);

    auto *liftHost = new QWidget(content);
    auto *liftRow = new QHBoxLayout(liftHost);
    liftRow->setContentsMargins(0, 0, 0, 0);
    alphaLiftSlider_ = new QSlider(Qt::Horizontal, liftHost);
    alphaLiftSlider_->setObjectName(objectNameFor(index_, "AlphaLiftSlider"));
    alphaLiftSlider_->setAccessibleName(cardName + QStringLiteral(" alpha lift slider"));
    alphaLiftSlider_->setRange(-100, 100);
    alphaLiftSlider_->setValue(
        qRound(versus::receiver::ReceiveSettings::kDefaultAlphaLift * 100.0));
    installWheelIgnore(alphaLiftSlider_);
    alphaLiftSpin_ = new QDoubleSpinBox(liftHost);
    alphaLiftSpin_->setObjectName(objectNameFor(index_, "AlphaLift"));
    alphaLiftSpin_->setAccessibleName(cardName + QStringLiteral(" alpha lift"));
    alphaLiftSpin_->setRange(versus::receiver::ReceiveSettings::kMinAlphaLift,
                             versus::receiver::ReceiveSettings::kMaxAlphaLift);
    alphaLiftSpin_->setDecimals(2);
    alphaLiftSpin_->setSingleStep(0.01);
    alphaLiftSpin_->setValue(versus::receiver::ReceiveSettings::kDefaultAlphaLift);
    installWheelIgnore(alphaLiftSpin_);
    liftRow->addWidget(alphaLiftSlider_, 1);
    liftRow->addWidget(alphaLiftSpin_);
    form->addRow(QStringLiteral("Alpha lift"), liftHost);

    // Still a fraction of the packed width, matching the shader docs: 0.500 is a centred split and
    // only the narrow centre band is valid. Slider and spin box are two views of that value; the
    // spin box is authoritative because it can type the third decimal.
    auto *splitHost = new QWidget(content);
    auto *splitRow = new QHBoxLayout(splitHost);
    splitRow->setContentsMargins(0, 0, 0, 0);
    splitSlider_ = new QSlider(Qt::Horizontal, splitHost);
    splitSlider_->setObjectName(objectNameFor(index_, "SplitPointSlider"));
    splitSlider_->setAccessibleName(cardName + QStringLiteral(" split point slider"));
    splitSlider_->setRange(static_cast<int>(versus::receiver::ReceiveSettings::kMinSplitFraction * 1000.0),
                           static_cast<int>(versus::receiver::ReceiveSettings::kMaxSplitFraction * 1000.0));
    splitSlider_->setValue(500);
    installWheelIgnore(splitSlider_);
    splitSpin_ = new QDoubleSpinBox(splitHost);
    splitSpin_->setObjectName(objectNameFor(index_, "SplitPoint"));
    splitSpin_->setAccessibleName(cardName + QStringLiteral(" split point"));
    splitSpin_->setRange(versus::receiver::ReceiveSettings::kMinSplitFraction,
                         versus::receiver::ReceiveSettings::kMaxSplitFraction);
    splitSpin_->setDecimals(3);
    splitSpin_->setSingleStep(0.005);
    splitSpin_->setValue(0.500);
    installWheelIgnore(splitSpin_);
    splitRow->addWidget(splitSlider_, 1);
    splitRow->addWidget(splitSpin_);
    form->addRow(QStringLiteral("Split point"), splitHost);

    statsLabel_ = new QLabel(QStringLiteral("No stream statistics yet"), content);
    statsLabel_->setObjectName(objectNameFor(index_, "Stats"));
    form->addRow(QStringLiteral("Statistics"), statsLabel_);

    return content;
}

QString ReceiveCard::link() const {
    return urlEdit_ != nullptr ? urlEdit_->text().trimmed() : QString();
}

void ReceiveCard::setSupervisorDetails(int restarts, double fps, int bitrateKbps,
                                       std::optional<int> rttMs) {
    QStringList parts;
    if (restarts > 0) {
        parts << QStringLiteral("restarts: %1").arg(restarts);
    }
    if (fps > 0.0) {
        parts << QStringLiteral("%1 fps").arg(fps, 0, 'f', 1);
    }
    if (bitrateKbps > 0) {
        parts << QStringLiteral("%1 kbps").arg(bitrateKbps);
    }
    supervisorDetailsText_ = parts.join(QStringLiteral("  "));
    QStringList statsParts = parts;
    if (rttMs.has_value() && *rttMs > 0) {
        statsParts << QStringLiteral("%1 ms RTT").arg(*rttMs);
    }
    // The statistics get their own label: the status line names what the card is doing, and "No stream
    // statistics yet" used to sit there for ever because nothing ever wrote it.
    if (statsLabel_ != nullptr) {
        statsLabel_->setText(statsParts.isEmpty() ? QStringLiteral("No stream statistics yet")
                                                  : statsParts.join(QStringLiteral("  ")));
    }
    refreshStatusAppearance();
}

QString ReceiveCard::supervisorDetailsText() const {
    return supervisorDetailsText_;
}

bool ReceiveCard::isRunningState(ReceiveCardUiState state)
{
    return state == ReceiveCardUiState::Starting || state == ReceiveCardUiState::Live ||
           state == ReceiveCardUiState::Reconnecting;
}

bool ReceiveCard::isAutoStartEnabled() const
{
    return autoStartCheck_ != nullptr && autoStartCheck_->isChecked();
}

ReceiveCardSettings ReceiveCard::settings() const
{
    ReceiveCardSettings settings;
    settings.streamId = urlEdit_->text().toStdString();
    settings.label = labelEdit_->text().toStdString();
    settings.spoutName = spoutNameEdit_->text().toStdString();
    settings.audioDeviceId = audioDeviceCombo_->currentData().toString().toStdString();
    settings.volume = volumeSlider_->value();
    settings.mute = muteButton_->isChecked();
    settings.bufferMs = bufferSpin_->value();
    settings.splitFraction = splitSpin_->value();
    settings.limitedRange = limitedRangeCheck_->isChecked();
    settings.alphaGain = alphaGainSpin_->value();
    settings.alphaLift = alphaLiftSpin_->value();
    settings.senderPacksSbs = senderPacksSbsCheck_->isChecked();
    settings.autoStart = autoStartCheck_->isChecked();
    return settings;
}

void ReceiveCard::setAudioDevices(const std::vector<versus::audio::AudioDeviceInfo> &devices)
{
    const QString selected = audioDeviceCombo_->currentData().toString();
    const QSignalBlocker blocker(audioDeviceCombo_);
    audioDeviceCombo_->clear();
    audioDeviceCombo_->addItem(QStringLiteral("System default"), QString());
    for (const auto &device : devices) {
        audioDeviceCombo_->addItem(QString::fromStdString(device.name),
                                   QString::fromStdString(device.id));
    }
    preserveSelection(selected);
}

void ReceiveCard::preserveSelection(const QString &selected)
{
    if (selected.isEmpty()) {
        audioDeviceCombo_->setCurrentIndex(0);
        return;
    }
    int index = audioDeviceCombo_->findData(selected);
    if (index < 0) {
        // The saved endpoint is gone (unplugged, driver removed). Keep the choice visible so the
        // card still says what it will ask for instead of silently switching to the default.
        audioDeviceCombo_->addItem(QStringLiteral("%1 (unavailable)").arg(selected), selected);
        index = audioDeviceCombo_->count() - 1;
    }
    audioDeviceCombo_->setCurrentIndex(index);
}

QString ReceiveCard::labelFromLink() const
{
    // The link is parsed by the one parser the rest of the app trusts: substring matching on
    // "view=" read "preview=1" as a stream called "1", and missed streamid/v/pull/room entirely.
    const QString text = urlEdit_->text().trimmed();
    const auto parsed = versus::receiver::parseReceiveUrl(text.toStdString());
    if (parsed) {
        if (!parsed->streamId.empty()) {
            return QString::fromStdString(parsed->streamId);
        }
        if (!parsed->room.empty()) {
            return QString::fromStdString(parsed->room);
        }
    }
    return QStringLiteral("Stream %1").arg(index_ + 1);
}

void ReceiveCard::updateAutoLabel()
{
    // Only overwrite what the card itself wrote: a label the user typed is theirs.
    const QString derived = labelFromLink();
    const QString current = labelEdit_->text().trimmed();
    if (current.isEmpty() || current == labelAuto_) {
        const QSignalBlocker blocker(labelEdit_);
        labelEdit_->setText(derived);
        labelAuto_ = derived;
    }
}

QString ReceiveCard::derivedLabel() const
{
    QString typed = labelEdit_->text().trimmed();
    if (!typed.isEmpty()) {
        return typed;
    }
    return labelFromLink();
}

QString ReceiveCard::effectiveSpoutName() const
{
    QString typed = spoutNameEdit_->text().trimmed();
    if (!typed.isEmpty()) {
        return typed;
    }
    return QStringLiteral("SpoutPut: %1").arg(derivedLabel());
}

bool ReceiveCard::hasValidLink() const
{
    const QString text = link();
    if (text.isEmpty()) {
        return false;
    }
    return versus::receiver::parseReceiveUrl(text.toStdString()).has_value();
}

void ReceiveCard::setSceneSetupBackend(versus::receiver::SceneSetupBackend backend)
{
    sceneSetupBackend_ = backend;
    updateSceneSetupButton();
}

void ReceiveCard::updateSceneSetupButton()
{
    if (sceneSetupButton_ == nullptr) {
        return;
    }
    switch (sceneSetupBackend_) {
        case versus::receiver::SceneSetupBackend::Obs:
            sceneSetupButton_->setText(QStringLiteral("Setup in OBS"));
            sceneSetupButton_->setVisible(true);
            sceneSetupButton_->setEnabled(hasValidLink());
            break;
        case versus::receiver::SceneSetupBackend::Streamlabs:
            sceneSetupButton_->setText(QStringLiteral("Setup in Streamlabs"));
            sceneSetupButton_->setVisible(true);
            sceneSetupButton_->setEnabled(hasValidLink());
            break;
        case versus::receiver::SceneSetupBackend::None:
            sceneSetupButton_->setVisible(false);
            sceneSetupButton_->setEnabled(false);
            break;
    }
}

void ReceiveCard::applySettings(const ReceiveCardSettings &settings)
{
    // Loading a card is not the user editing it: every widget below is here to be filled in, and
    // letting their signals out would emit settingsEdited() for each field, saving a half-loaded
    // card back over the store that is being read.
    const QSignalBlocker blocker(this);
    urlEdit_->setText(QString::fromStdString(settings.streamId));
    const QString derived = labelFromLink();
    if (settings.label.empty()) {
        // An empty saved label is "derive it": show what the link says so the field is not blank.
        labelEdit_->setText(derived);
        labelAuto_ = derived;
    } else {
        const QString loaded = QString::fromStdString(settings.label);
        labelEdit_->setText(loaded);
        // If the saved label still matches what the link derives, keep auto-labeling active across
        // restarts instead of freezing it as a custom override.
        labelAuto_ = (!derived.isEmpty() && loaded.trimmed() == derived) ? derived : QString();
    }
    spoutNameEdit_->setText(QString::fromStdString(settings.spoutName));
    preserveSelection(QString::fromStdString(settings.audioDeviceId));
    volumeSlider_->setValue(std::clamp(settings.volume, 0, 100));
    volumeValueLabel_->setText(QString::number(volumeSlider_->value()));
    muteButton_->setChecked(settings.mute);
    bufferSpin_->setValue(settings.bufferMs);
    splitSpin_->setValue(settings.splitFraction);
    splitSlider_->setValue(qRound(settings.splitFraction * 1000.0));
    limitedRangeCheck_->setChecked(settings.limitedRange);
    alphaGainSpin_->setValue(settings.alphaGain);
    alphaGainSlider_->setValue(qRound(settings.alphaGain * 100.0));
    alphaLiftSpin_->setValue(settings.alphaLift);
    alphaLiftSlider_->setValue(qRound(settings.alphaLift * 100.0));
    senderPacksSbsCheck_->setChecked(settings.senderPacksSbs);
    autoStartCheck_->setChecked(settings.autoStart);
    updateSceneSetupButton();
}

}  // namespace versus::ui

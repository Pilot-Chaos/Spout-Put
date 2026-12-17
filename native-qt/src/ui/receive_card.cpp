#include "versus/ui/receive_card.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

#include "versus/ui/collapsible_section.h"

#include <QSignalBlocker>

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

QString stateStyleClass(ReceiveCardUiState state)
{
    switch (state) {
        case ReceiveCardUiState::Stopped:
            return QStringLiteral("statusIdle");
        case ReceiveCardUiState::Live:
            return QStringLiteral("statusOk");
        case ReceiveCardUiState::Starting:
        case ReceiveCardUiState::Reconnecting:
            return QStringLiteral("statusBusy");
        case ReceiveCardUiState::Failed:
            return QStringLiteral("statusError");
    }
    return {};
}

}  // namespace

ReceiveCard::ReceiveCard(int index, QWidget *parent)
    : QWidget(parent), index_(index)
{
    setObjectName(QStringLiteral("receiveCard%1").arg(index_));

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);

    auto *header = new QWidget(this);
    auto *headerLayout = new QGridLayout(header);
    headerLayout->setContentsMargins(0, 0, 0, 0);
    headerLayout->setColumnStretch(0, 1);
    headerLayout->setColumnStretch(1, 1);

    urlEdit_ = new QLineEdit(header);
    urlEdit_->setObjectName(objectNameFor(index_, "Url"));
    urlEdit_->setPlaceholderText(QStringLiteral("VDO.Ninja link or stream id"));
    headerLayout->addWidget(urlEdit_, 0, 0);

    labelEdit_ = new QLineEdit(header);
    labelEdit_->setObjectName(objectNameFor(index_, "Label"));
    labelEdit_->setPlaceholderText(QStringLiteral("Label"));
    headerLayout->addWidget(labelEdit_, 0, 1);

    activateButton_ = new QPushButton(QStringLiteral("Activate"), header);
    activateButton_->setObjectName(objectNameFor(index_, "Activate"));
    headerLayout->addWidget(activateButton_, 1, 0);

    statusLabel_ = new QLabel(stateText(state_), header);
    statusLabel_->setObjectName(objectNameFor(index_, "Status"));
    headerLayout->addWidget(statusLabel_, 1, 1);

    autoStartCheck_ = new QCheckBox(QStringLiteral("Start automatically on launch"), header);
    autoStartCheck_->setObjectName(objectNameFor(index_, "AutoStart"));
    autoStartCheck_->setChecked(false);
    headerLayout->addWidget(autoStartCheck_, 2, 0, 1, 2);

    layout->addWidget(header);
    advanced_ = new CollapsibleSection(sectionId(), QStringLiteral("Advanced"),
                                       buildAdvancedSection(), false, this);
    layout->addWidget(advanced_);

    connect(activateButton_, &QPushButton::clicked, this, [this]() {
        if (state_ == ReceiveCardUiState::Live || state_ == ReceiveCardUiState::Reconnecting) {
            emit stopRequested(index_);
            return;
        }
        emit activateRequested(index_);
    });
    connect(urlEdit_, &QLineEdit::textEdited, this, [this]() { emit settingsEdited(index_); });
    connect(labelEdit_, &QLineEdit::textEdited, this, [this]() { emit settingsEdited(index_); });
    connect(autoStartCheck_, &QCheckBox::toggled, this, [this]() { emit settingsEdited(index_); });

    refreshStatusAppearance();
}

QString ReceiveCard::sectionId() const
{
    return QStringLiteral("receiveCard%1").arg(index_);
}

QString ReceiveCard::statusText() const
{
    QString text;
    if (state_ == ReceiveCardUiState::Failed || state_ == ReceiveCardUiState::Live) {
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
    state_ = state;
    detail_ = detail;
    refreshStatusAppearance();
}

void ReceiveCard::refreshStatusAppearance()
{
    statusLabel_->setText(statusText());
    statusLabel_->setProperty("statusClass", stateStyleClass(state_));
    statusLabel_->style()->unpolish(statusLabel_);
    statusLabel_->style()->polish(statusLabel_);

    // At rest the card offers Activate; once a stream is starting or live the same button is Stop.
    // Nothing is ever disabled: a card the user cannot press is the bug this repairs.
    const bool running = state_ == ReceiveCardUiState::Starting ||
                         state_ == ReceiveCardUiState::Live ||
                         state_ == ReceiveCardUiState::Reconnecting;
    activateButton_->setText(running ? QStringLiteral("Stop") : QStringLiteral("Activate"));
    activateButton_->setEnabled(true);
}

QWidget *ReceiveCard::buildAdvancedSection()
{
    auto *content = new QWidget(this);
    auto *form = new QFormLayout(content);

    spoutNameEdit_ = new QLineEdit(content);
    spoutNameEdit_->setObjectName(objectNameFor(index_, "SpoutName"));
    spoutNameEdit_->setPlaceholderText(QStringLiteral("SpoutPut: <label>"));
    form->addRow(QStringLiteral("Spout sender name"), spoutNameEdit_);

    audioDeviceCombo_ = new QComboBox(content);
    audioDeviceCombo_->setObjectName(objectNameFor(index_, "AudioDevice"));
    // The tab fills the real devices in; the default entry exists from the start so a card without
    // an enumeration still means "system default" rather than "nothing selected".
    audioDeviceCombo_->addItem(QStringLiteral("System default"), QString());
    form->addRow(QStringLiteral("Audio device"), audioDeviceCombo_);

    volumeSpin_ = new QSpinBox(content);
    volumeSpin_->setObjectName(objectNameFor(index_, "Volume"));
    volumeSpin_->setRange(0, 100);
    volumeSpin_->setValue(100);
    form->addRow(QStringLiteral("Volume"), volumeSpin_);

    muteCheck_ = new QCheckBox(content);
    muteCheck_->setObjectName(objectNameFor(index_, "Mute"));
    muteCheck_->setChecked(false);
    muteCheck_->setToolTip(QStringLiteral("Applied inside the worker, so Streamlabs' capture follows "
                                          "it instead of going silent."));
    form->addRow(QStringLiteral("Mute"), muteCheck_);

    bufferSpin_ = new QSpinBox(content);
    bufferSpin_->setObjectName(objectNameFor(index_, "BufferMs"));
    bufferSpin_->setRange(0, versus::receiver::ReceiveSettings::kMaxBufferMs);
    bufferSpin_->setSuffix(QStringLiteral(" ms"));
    bufferSpin_->setSpecialValueText(QStringLiteral("inherit"));
    form->addRow(QStringLiteral("Buffer"), bufferSpin_);

    // A fraction of the packed width, not a duration: the shader splits the frame where the two
    // halves meet, and only a narrow band around the centre is valid.
    splitSpin_ = new QDoubleSpinBox(content);
    splitSpin_->setObjectName(objectNameFor(index_, "SplitPoint"));
    splitSpin_->setRange(versus::receiver::ReceiveSettings::kMinSplitFraction,
                         versus::receiver::ReceiveSettings::kMaxSplitFraction);
    splitSpin_->setDecimals(3);
    splitSpin_->setSingleStep(0.005);
    splitSpin_->setValue(0.500);
    form->addRow(QStringLiteral("Split fraction"), splitSpin_);

    limitedRangeCheck_ = new QCheckBox(content);
    limitedRangeCheck_->setObjectName(objectNameFor(index_, "LimitedRange"));
    // On by default: the bundled encoders and every browser test so far send limited range.
    limitedRangeCheck_->setChecked(true);
    form->addRow(QStringLiteral("Expand limited-range alpha"), limitedRangeCheck_);

    alphaGainSpin_ = new QDoubleSpinBox(content);
    alphaGainSpin_->setObjectName(objectNameFor(index_, "AlphaGain"));
    alphaGainSpin_->setRange(0.0, 4.0);
    alphaGainSpin_->setSingleStep(0.05);
    alphaGainSpin_->setValue(1.0);
    form->addRow(QStringLiteral("Alpha gain"), alphaGainSpin_);

    alphaLiftSpin_ = new QDoubleSpinBox(content);
    alphaLiftSpin_->setObjectName(objectNameFor(index_, "AlphaLift"));
    alphaLiftSpin_->setRange(versus::receiver::ReceiveSettings::kMinAlphaLift,
                             versus::receiver::ReceiveSettings::kMaxAlphaLift);
    alphaLiftSpin_->setDecimals(2);
    alphaLiftSpin_->setSingleStep(0.01);
    alphaLiftSpin_->setValue(0.0);
    form->addRow(QStringLiteral("Alpha lift"), alphaLiftSpin_);

    statsLabel_ = new QLabel(QStringLiteral("No stream statistics yet"), content);
    statsLabel_->setObjectName(objectNameFor(index_, "Stats"));
    form->addRow(QStringLiteral("Statistics"), statsLabel_);

    return content;
}

QString ReceiveCard::link() const {
    return urlEdit_ != nullptr ? urlEdit_->text().trimmed() : QString();
}

void ReceiveCard::setSupervisorDetails(int restarts, double fps, int bitrateKbps) {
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
    refreshStatusAppearance();
}

QString ReceiveCard::supervisorDetailsText() const {
    return supervisorDetailsText_;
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
    settings.volume = volumeSpin_->value();
    settings.mute = muteCheck_->isChecked();
    settings.bufferMs = bufferSpin_->value();
    settings.splitFraction = splitSpin_->value();
    settings.limitedRange = limitedRangeCheck_->isChecked();
    settings.alphaGain = alphaGainSpin_->value();
    settings.alphaLift = alphaLiftSpin_->value();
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

QString ReceiveCard::derivedLabel() const
{
    const QString typed = labelEdit_->text().trimmed();
    if (!typed.isEmpty()) {
        return typed;
    }
    const QString text = urlEdit_->text().trimmed();
    if (text.isEmpty()) {
        return QStringLiteral("Stream %1").arg(index_ + 1);
    }
    // A viewer link names its stream in view=, which is the only part worth showing; a bare stream
    // id or a path link falls back to the last non-empty segment.
    const int viewAt = text.indexOf(QStringLiteral("view="));
    if (viewAt >= 0) {
        QString value = text.mid(viewAt + 5);
        int end = value.indexOf(QLatin1Char('&'));
        const int hash = value.indexOf(QLatin1Char('#'));
        if (hash >= 0 && (end < 0 || hash < end)) {
            end = hash;
        }
        if (end >= 0) {
            value = value.left(end);
        }
        if (!value.isEmpty()) {
            return value;
        }
    }
    QString path = text;
    const int question = path.indexOf(QLatin1Char('?'));
    if (question >= 0) {
        path = path.left(question);
    }
    while (path.endsWith(QLatin1Char('/'))) {
        path.chop(1);
    }
    const int slash = path.lastIndexOf(QLatin1Char('/'));
    if (slash >= 0 && slash + 1 < path.size()) {
        path = path.mid(slash + 1);
    }
    return path.isEmpty() ? QStringLiteral("Stream %1").arg(index_ + 1) : path;
}

QString ReceiveCard::effectiveSpoutName() const
{
    const QString typed = spoutNameEdit_->text().trimmed();
    if (!typed.isEmpty()) {
        return typed;
    }
    return QStringLiteral("SpoutPut: %1").arg(derivedLabel());
}

void ReceiveCard::applySettings(const ReceiveCardSettings &settings)
{
    urlEdit_->setText(QString::fromStdString(settings.streamId));
    labelEdit_->setText(QString::fromStdString(settings.label));
    spoutNameEdit_->setText(QString::fromStdString(settings.spoutName));
    preserveSelection(QString::fromStdString(settings.audioDeviceId));
    volumeSpin_->setValue(settings.volume);
    muteCheck_->setChecked(settings.mute);
    bufferSpin_->setValue(settings.bufferMs);
    splitSpin_->setValue(settings.splitFraction);
    limitedRangeCheck_->setChecked(settings.limitedRange);
    alphaGainSpin_->setValue(settings.alphaGain);
    alphaLiftSpin_->setValue(settings.alphaLift);
    autoStartCheck_->setChecked(settings.autoStart);
}

}  // namespace versus::ui

#include "versus/ui/receive_tab.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QScrollArea>
#include <QSpinBox>
#include <QVBoxLayout>

#include <algorithm>

#include <QCoreApplication>
#include <QHash>
#include <QDir>

#include "versus/receiver/audio_renderer.h"
#include "versus/receiver/receive_url.h"
#include "versus/ui/receive_card.h"

namespace versus::ui {

ReceiveTab::ReceiveTab(QWidget *parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("receivePage"));

    auto *pageLayout = new QVBoxLayout(this);
    pageLayout->setContentsMargins(0, 0, 0, 0);
    pageLayout->setSpacing(8);

    auto *headerRow = new QHBoxLayout();
    auto *headerLabel = new QLabel(QStringLiteral("Receive cards"), this);
    headerRow->addWidget(headerLabel);
    countSpin_ = new QSpinBox(this);
    countSpin_->setObjectName(QStringLiteral("receiveCardCount"));
    countSpin_->setRange(0, receiver::ReceiveSettings::kMaxCardCount);
    countSpin_->setValue(std::min(receiver::ReceiveSettings::kDefaultCardCount,
                                  receiver::ReceiveSettings::kMaxCardCount));
    headerRow->addWidget(countSpin_);
    headerRow->addStretch();
    pageLayout->addLayout(headerRow);

    warningLabel_ = new QLabel(this);
    warningLabel_->setObjectName(QStringLiteral("receiveMaxWarning"));
    warningLabel_->setWordWrap(true);
    warningLabel_->setVisible(false);
    pageLayout->addWidget(warningLabel_);

    scrollArea_ = new QScrollArea(this);
    scrollArea_->setObjectName(QStringLiteral("receiveScrollArea"));
    scrollArea_->setWidgetResizable(true);
    scrollArea_->setFrameShape(QFrame::NoFrame);
    cardsHost_ = new QWidget(scrollArea_);
    cardsHost_->setObjectName(QStringLiteral("receiveCardsHost"));
    cardsLayout_ = new QVBoxLayout(cardsHost_);
    cardsLayout_->setContentsMargins(0, 0, 0, 0);
    cardsLayout_->setSpacing(10);
    cardsLayout_->addStretch();
    scrollArea_->setWidget(cardsHost_);
    pageLayout->addWidget(scrollArea_, 1);

    connect(countSpin_, qOverload<int>(&QSpinBox::valueChanged), this,
            [this](int count) { setCardCount(count); });

    refreshAudioDevices();
    ensureCards(countSpin_->value());
    updateCountWarning();
}

void ReceiveTab::refreshAudioDevices()
{
    // One enumeration for the page; a card that is added later gets the same list.
    renderDevices_ = versus::receiver::enumerateRenderDevices();
    for (ReceiveCard *card : cards_) {
        card->setAudioDevices(renderDevices_);
    }
}

void ReceiveTab::ensureCards(int count)
{
    const int wanted = std::clamp(count, 0, receiver::ReceiveSettings::kMaxCardCount);
    while (cards_.size() < wanted) {
        auto *card = new ReceiveCard(cards_.size(), cardsHost_);
        // The stretch item stays last, so the cards keep their size at the top of the page.
        cardsLayout_->insertWidget(cardsLayout_->count() - 1, card);
        connect(card, &ReceiveCard::activateRequested, this, &ReceiveTab::activateRequested);
        connect(card, &ReceiveCard::stopRequested, this, &ReceiveTab::stopRequested);
        connect(card, &ReceiveCard::settingsEdited, this, &ReceiveTab::settingsEdited);
        card->setAudioDevices(renderDevices_);
        cards_.append(card);
    }
    for (int index = wanted; index < cards_.size(); ++index) {
        cards_.at(index)->setVisible(false);
    }
    for (int index = 0; index < wanted; ++index) {
        cards_.at(index)->setVisible(true);
    }
}

int ReceiveTab::cardCount() const
{
    return configuredCount_;
}

void ReceiveTab::setCardCount(int count)
{
    const int clamped = std::clamp(count, 0, receiver::ReceiveSettings::kMaxCardCount);
    configuredCount_ = clamped;
    if (countSpin_->value() != clamped) {
        // Do not recurse through valueChanged.
        const QSignalBlocker blocker(countSpin_);
        countSpin_->setValue(clamped);
    }
    ensureCards(clamped);
    updateCountWarning();
}

ReceiveCard *ReceiveTab::card(int index) const
{
    if (index < 0 || index >= cards_.size()) {
        return nullptr;
    }
    return cards_.at(index);
}

bool ReceiveTab::isMaxWarningVisible() const
{
    return warningLabel_ != nullptr && warningLabel_->isVisibleTo(const_cast<ReceiveTab *>(this)) &&
           !warningLabel_->text().isEmpty();
}

QString ReceiveTab::maxWarningText() const
{
    return warningLabel_ != nullptr ? warningLabel_->text() : QString();
}

void ReceiveTab::updateCountWarning()
{
    receiver::ReceiveSettings settings;
    // The warning follows the count on screen, not the stored one: a user dragging the spinner has
    // not saved anything yet.
    const bool above = configuredCount_ > receiver::ReceiveSettings::kDefaultCardCount;
    warningLabel_->setText(above
                               ? QStringLiteral("More than %1 receive cards: each one runs a worker "
                                                "process, a decoder and a Spout sender.")
                                     .arg(receiver::ReceiveSettings::kDefaultCardCount)
                               : QString());
    warningLabel_->setVisible(above);
}

QString ReceiveTab::workerExecutable() const {
    if (!workerExecutable_.isEmpty()) {
        return workerExecutable_;
    }
    return QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("spout-put-receiver.exe"));
}

void ReceiveTab::setWorkerExecutable(const QString &path) {
    workerExecutable_ = path;
}

void ReceiveTab::setSupervisorForTesting(versus::receiver::ReceiverSupervisor *supervisor) {
    supervisor_ = supervisor;
    connectSupervisor();
}

versus::receiver::ReceiverSupervisor *ReceiveTab::supervisor() const {
    return supervisor_;
}

void ReceiveTab::ensureSupervisor() {
    if (supervisor_ != nullptr) {
        return;
    }
    ownedSupervisor_ = std::make_unique<versus::receiver::ReceiverSupervisor>(workerExecutable());
    supervisor_ = ownedSupervisor_.get();
    connectSupervisor();
}

void ReceiveTab::connectSupervisor() {
    if (supervisor_ == nullptr || supervisorConnected_) {
        return;
    }
    supervisorConnected_ = true;
    connect(supervisor_, &versus::receiver::ReceiverSupervisor::cardStateChanged, this,
            [this](int index, versus::receiver::ReceiveCardState state, QString detail) {
                applySupervisorState(index, state, std::move(detail));
            });
    connect(supervisor_, &versus::receiver::ReceiverSupervisor::cardStats, this,
            [this](int index, versus::receiver::WorkerStats stats) {
                if (ReceiveCard *target = card(index)) {
                    target->setSupervisorDetails(supervisor_->restartCount(index), stats.fps,
                                                 stats.bitrateKbps);
                }
            });
}

void ReceiveTab::applySupervisorState(int index, versus::receiver::ReceiveCardState state,
                                      const QString &detail) {
    ReceiveCard *target = card(index);
    if (target == nullptr) {
        return;
    }
    QString text = detail;
    if (state == versus::receiver::ReceiveCardState::Live) {
        // Live without a detail would leave the status line with nothing to say about the stream.
        const auto config = runningConfigs_.find(index);
        if (text.isEmpty() && config != runningConfigs_.end() && !config->senderName.empty()) {
            text = QString::fromStdString(config->senderName);
        }
    }
    switch (state) {
        case versus::receiver::ReceiveCardState::Stopped:
            target->setState(ReceiveCardUiState::Stopped, text);
            break;
        case versus::receiver::ReceiveCardState::Starting:
            target->setState(ReceiveCardUiState::Starting, text);
            break;
        case versus::receiver::ReceiveCardState::Live:
            target->setState(ReceiveCardUiState::Live, text);
            break;
        case versus::receiver::ReceiveCardState::Failed:
            // The supervisor's words, never a generic "failed": the detail is what an operator acts on.
            target->setState(ReceiveCardUiState::Failed, text);
            break;
    }
    target->setSupervisorDetails(supervisor_ != nullptr ? supervisor_->restartCount(index) : 0, 0.0,
                                 0);
}

bool ReceiveTab::activateCard(int index) {
    ReceiveCard *target = card(index);
    if (target == nullptr) {
        return false;
    }
    const auto parsed = versus::receiver::parseReceiveUrl(target->link().toStdString());
    if (!parsed) {
        // A named failure on the card beats a worker that starts and exits: the operator typed the
        // link, so the link is what the message has to be about.
        target->setState(ReceiveCardUiState::Failed,
                         QStringLiteral("not a VDO.Ninja link: %1").arg(target->link()));
        return false;
    }

    ensureSupervisor();
    const receiver::ReceiveCardSettings settings = target->settings();
    versus::receiver::ReceiveCardConfig config;
    config.streamId = parsed->streamId;
    config.room = parsed->room;
    config.password = parsed->password;
    config.passwordDisabled = parsed->passwordDisabled;
    config.salt = parsed->salt;
    config.wss = parsed->wss;
    config.senderName = target->effectiveSpoutName().toStdString();
    config.audioDeviceId = settings.audioDeviceId;
    config.volume = settings.volume;
    config.mute = settings.mute;
    config.bufferMs = settings.bufferMs;

    // One supervisor card per UI card: reuse the slot if this card index already has one, so a stop and
    // a start again do not leak a second worker.
    int slot = runningConfigs_.contains(index) ? index : -1;
    if (slot < 0) {
        slot = supervisor_->addCard(config);
        if (slot < 0) {
            target->setState(ReceiveCardUiState::Failed, QStringLiteral("the supervisor refused the card"));
            return false;
        }
        runningConfigs_.insert(index, config);
        supervisorSlots_.insert(index, slot);
    }
    target->setState(ReceiveCardUiState::Starting, QString());
    supervisor_->activate(supervisorSlots_.value(index, slot));
    return true;
}

void ReceiveTab::deactivateCard(int index) {
    if (supervisor_ == nullptr) {
        if (ReceiveCard *target = card(index)) {
            target->setState(ReceiveCardUiState::Stopped, QString());
            target->setSupervisorDetails(0, 0.0, 0);
        }
        return;
    }
    const int slot = supervisorSlots_.value(index, -1);
    if (slot >= 0) {
        // The worker publishes its own clear frame on a user stop; the tab does not duplicate that.
        supervisor_->deactivate(slot);
    }
    if (ReceiveCard *target = card(index)) {
        target->setState(ReceiveCardUiState::Stopped, QString());
        target->setSupervisorDetails(0, 0.0, 0);
    }
}

void ReceiveTab::deactivateAll() {
    for (int index = 0; index < cards_.size(); ++index) {
        deactivateCard(index);
    }
}

void ReceiveTab::applyAutoStart() {
    if (autoStartApplied_) {
        return;
    }
    // The supervisor exists before the first activation: auto-start IS an activation, and a tab that
    // waited for a manual click would never honour the saved preference.
    ensureSupervisor();
    autoStartApplied_ = true;
    for (int index = 0; index < cards_.size(); ++index) {
        ReceiveCard *target = card(index);
        if (target != nullptr && target->isAutoStartEnabled()) {
            activateCard(index);
        }
    }
}
void ReceiveTab::loadFromSettings(const receiver::ReceiveSettings &settings)
{
    setCardCount(settings.cardCount());
    for (int index = 0; index < configuredCount_ && index < cards_.size(); ++index) {
        cards_.at(index)->applySettings(settings.card(index));
    }
}

void ReceiveTab::saveToSettings(receiver::ReceiveSettings *settings) const
{
    if (settings == nullptr) {
        return;
    }
    settings->setCardCount(configuredCount_);
    for (int index = 0; index < configuredCount_ && index < cards_.size(); ++index) {
        settings->setCard(index, cards_.at(index)->settings());
    }
}

int ReceiveTab::effectiveBufferMs(int index, int globalMs) const
{
    const ReceiveCard *target = card(index);
    if (target == nullptr) {
        return receiver::ReceiveSettings::effectiveBufferMs(globalMs, 0);
    }
    return receiver::ReceiveSettings::effectiveBufferMs(globalMs,
                                                        target->settings().bufferMs);
}

}  // namespace versus::ui

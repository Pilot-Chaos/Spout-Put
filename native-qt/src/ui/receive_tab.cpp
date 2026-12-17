#include "versus/ui/receive_tab.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QScrollArea>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDialog>
#include <QDir>
#include <QEvent>
#include <QGuiApplication>
#include <QHash>
#include <QKeyEvent>
#include <QMetaObject>
#include <QPointer>
#include <QPushButton>
#include <QShowEvent>
#include <QThread>

#include "versus/receiver/audio_renderer.h"
#include "versus/receiver/receive_url.h"
#include "versus/receiver/receiver_log.h"
#include "versus/ui/receive_card.h"

namespace versus::ui {

namespace {

class WheelIgnoreFilter final : public QObject {
  public:
    explicit WheelIgnoreFilter(QObject *parent) : QObject(parent) {}

  protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() != QEvent::Wheel) {
            return QObject::eventFilter(watched, event);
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
    widget->installEventFilter(new WheelIgnoreFilter(widget));
}

// The scene-setup worker cannot be cancelled; keep its dialog alive until the result arrives so an
// Esc or title-bar close cannot hide a running change or drop its success/failure message.
class SceneSetupDialog final : public QDialog {
  public:
    explicit SceneSetupDialog(QWidget *parent) : QDialog(parent) {}
    void setRunning(std::shared_ptr<bool> running) { running_ = std::move(running); }
    void reject() override
    {
        if (running_ != nullptr && *running_) {
            return;
        }
        QDialog::reject();
    }

  protected:
    void closeEvent(QCloseEvent *event) override
    {
        if (running_ != nullptr && *running_) {
            event->ignore();
            return;
        }
        QDialog::closeEvent(event);
    }
    void keyPressEvent(QKeyEvent *event) override
    {
        if (running_ != nullptr && *running_ && event->key() == Qt::Key_Escape) {
            event->ignore();
            return;
        }
        QDialog::keyPressEvent(event);
    }

  private:
    std::shared_ptr<bool> running_;
};

}  // namespace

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
    countSpin_->setAccessibleName(QStringLiteral("Receive card count"));
    countSpin_->setRange(0, receiver::ReceiveSettings::kMaxCardCount);
    countSpin_->setValue(std::min(receiver::ReceiveSettings::kDefaultCardCount,
                                  receiver::ReceiveSettings::kMaxCardCount));
    installWheelIgnore(countSpin_);
    headerRow->addWidget(countSpin_);
    headerRow->addSpacing(12);
    auto *bufferLabel = new QLabel(QStringLiteral("Global buffer"), this);
    headerRow->addWidget(bufferLabel);
    globalBufferSpin_ = new QSpinBox(this);
    globalBufferSpin_->setObjectName(QStringLiteral("receiveGlobalBuffer"));
    globalBufferSpin_->setAccessibleName(QStringLiteral("Global receive buffer"));
    globalBufferSpin_->setRange(0, receiver::ReceiveSettings::kMaxBufferMs);
    globalBufferSpin_->setSuffix(QStringLiteral(" ms"));
    globalBufferSpin_->setToolTip(
        QStringLiteral("Default buffer for cards set to Global. Setting a per-card buffer overrides this value."));
    headerRow->addWidget(globalBufferSpin_);
    headerRow->addStretch();
    sceneSetupAllButton_ = new QPushButton(QStringLiteral("Copy Spout names for Lua"), this);
    sceneSetupAllButton_->setObjectName(QStringLiteral("receiveSceneSetupAll"));
    headerRow->addWidget(sceneSetupAllButton_);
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

    connect(countSpin_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int count) {
        setCardCount(count);
        emit settingsEdited(-1);
    });
    connect(globalBufferSpin_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int ms) {
        Q_UNUSED(ms);
        // Push the updated global default immediately to every running card.
        for (int index = 0; index < configuredCount_; ++index) {
            applyRunningSettings(index);
        }
        // Through the same signal as every other setting: the window decides whether this run persists,
        // which is what keeps --temporary-settings from touching the saved buffer.
        emit settingsEdited(-1);
    });

    connect(sceneSetupAllButton_, &QPushButton::clicked, this, [this]() {
        if (sceneSetupConfig_.backend == receiver::SceneSetupBackend::None) {
            const int copied = copyLuaSenderNamesToClipboard();
            if (copied > 0) {
                sceneSetupAllButton_->setText(
                    QStringLiteral("Copied %1 Spout name%2").arg(copied).arg(copied == 1 ? "" : "s"));
                QTimer::singleShot(2000, this, [this]() { updateSceneSetupUi(); });
            }
            return;
        }
        QVector<int> configured;
        for (int i = 0; i < configuredCount_; ++i) {
            ReceiveCard *c = card(i);
            if (c != nullptr && c->hasValidLink()) {
                configured.append(i);
            }
        }
        triggerSceneSetup(configured);
    });

    refreshAudioDevices();
    ensureCards(countSpin_->value());
    updateCountWarning();
    updateSceneSetupUi();
}

ReceiveTab::~ReceiveTab()
{
    // The queued finished handler targets this object and cannot run during destruction; join the
    // worker so its transport teardown completes before the tab (and static state) goes away.
    if (sceneSetupWorker_ != nullptr) {
        sceneSetupWorker_->wait();
        delete sceneSetupWorker_;
        sceneSetupWorker_ = nullptr;
    }
}

void ReceiveTab::refreshAudioDevices()
{
    // One enumeration for the page; a card that is added later gets the same list.
    renderDevices_ = versus::receiver::enumerateRenderDevices();
    for (ReceiveCard *card : cards_) {
        card->setAudioDevices(renderDevices_);
    }
}

void ReceiveTab::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    // Pick up headsets/speakers plugged in after launch; preserveSelection keeps a saved endpoint.
    refreshAudioDevices();
}

void ReceiveTab::ensureCards(int count)
{
    const int wanted = std::clamp(count, 0, receiver::ReceiveSettings::kMaxCardCount);
    while (cards_.size() < wanted) {
        auto *card = new ReceiveCard(cards_.size(), cardsHost_);
        // The stretch item stays last, so the cards keep their size at the top of the page.
        cardsLayout_->insertWidget(cardsLayout_->count() - 1, card);
        connect(card, &ReceiveCard::activateRequested, this, [this](int index) {
            emit activateRequested(index);
            activateCard(index);
        });
        connect(card, &ReceiveCard::stopRequested, this, [this](int index) {
            emit stopRequested(index);
            deactivateCard(index);
        });
        connect(card, &ReceiveCard::settingsEdited, this, [this](int index) {
            emit settingsEdited(index);
            // A field that reaches the worker is pushed while the card runs; the rest is persisted by
            // MainWindow. A stale value must not come back on the next re-activation.
            applyRunningSettings(index);
            updateSceneSetupUi();
        });
        connect(card, &ReceiveCard::sceneSetupRequested, this, [this](int index) {
            triggerSceneSetup({index});
        });
        connect(card, &ReceiveCard::statusChanged, this, [this](int) {
            emit statusSummaryChanged();
        });
        card->setAudioDevices(renderDevices_);
        card->setSceneSetupBackend(sceneSetupConfig_.backend);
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
    const int previous = configuredCount_;
    configuredCount_ = clamped;
    if (countSpin_->value() != clamped) {
        // Do not recurse through valueChanged.
        const QSignalBlocker blocker(countSpin_);
        countSpin_->setValue(clamped);
    }
    // Hiding a card is not stopping it: a worker behind a hidden card kept publishing a sender nobody
    // could see, and no UI path could reach it again. Reducing the count stops those cards first.
    for (int index = clamped; index < previous && index < cards_.size(); ++index) {
        if (cards_.at(index) != nullptr) {
            deactivateCard(index);
        }
    }
    ensureCards(clamped);
    updateCountWarning();
    updateSceneSetupUi();
    emit statusSummaryChanged();
}

ReceiveCard *ReceiveTab::card(int index) const
{
    // Bounded by the configured count, not by the vector: hidden cards still exist (their widgets are
    // kept), and handing one out let a caller drive a card the operator cannot see.
    if (index < 0 || index >= configuredCount_ || index >= cards_.size()) {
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
            [this](int index, versus::receiver::ReceiveCardState state, const QString &detail) {
                applySupervisorState(index, state, detail);
            });
    connect(supervisor_, &versus::receiver::ReceiverSupervisor::cardStats, this,
            [this](int slot, const versus::receiver::WorkerStats &stats) {
                const int uiIndex = uiIndexForSlot_.value(slot, -1);
                if (uiIndex < 0) {
                    return;
                }
                if (ReceiveCard *target = card(uiIndex)) {
                    target->setSupervisorDetails(supervisor_->restartCount(slot), stats.fps,
                                                 stats.bitrateKbps, stats.rttMs);
                    if (stats.rttMs.has_value()) {
                        lastMeasuredRttMs_.insert(uiIndex, *stats.rttMs);
                    } else {
                        lastMeasuredRttMs_.remove(uiIndex);
                    }
                    updateBufferRttWarning(uiIndex);
                }
            });
}

void ReceiveTab::applySupervisorState(int index, versus::receiver::ReceiveCardState state,
                                      const QString &detail) {
    // `index` is the supervisor's slot; render on the UI card that owns it.
    const int uiIndex = uiIndexForSlot_.value(index, -1);
    if (uiIndex < 0) {
        return;
    }
    // Index cards_ directly: a card being lowered out of the configured count is already hidden,
    // so card(uiIndex) would be null and drop the Stopped transition that resets it.
    if (uiIndex < 0 || uiIndex >= cards_.size()) {
        return;
    }
    ReceiveCard *target = cards_.at(uiIndex);
    if (target == nullptr) {
        return;
    }
    QString text = detail;
    if (state == versus::receiver::ReceiveCardState::Live) {
        // Live without a detail would leave the status line with nothing to say about the stream.
        const auto config = runningConfigs_.find(uiIndex);
        if (text.isEmpty() && config != runningConfigs_.end() && !config->senderName.empty()) {
            text = QString::fromStdString(config->senderName);
        }
    }
    if (state != versus::receiver::ReceiveCardState::Live) {
        lastMeasuredRttMs_.remove(uiIndex);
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
        case versus::receiver::ReceiveCardState::Reconnecting:
            target->setState(ReceiveCardUiState::Reconnecting, text);
            break;
        case versus::receiver::ReceiveCardState::Failed:
            // The supervisor's words, never a generic "failed": the detail is what an operator acts on.
            target->setState(ReceiveCardUiState::Failed, text);
            break;
    }
    target->setSupervisorDetails(supervisor_ != nullptr ? supervisor_->restartCount(index) : 0, 0.0,
                                 0);
}

void ReceiveTab::applyRunningSettings(int index) {
    ReceiveCard *target = card(index);
    const int slot = supervisorSlots_.value(index, -1);
    if (target == nullptr || supervisor_ == nullptr || slot < 0) {
        return;
    }
    if (supervisor_->state(slot) != versus::receiver::ReceiveCardState::Live &&
        supervisor_->state(slot) != versus::receiver::ReceiveCardState::Reconnecting &&
        supervisor_->state(slot) != versus::receiver::ReceiveCardState::Starting) {
        return;
    }
    const receiver::ReceiveCardSettings settings = target->settings();
    // Live settings: the worker takes an endpoint, gain, mute and buffer without restarting.
    supervisor_->applyAudio(slot, settings.audioDeviceId, settings.volume, settings.mute);
    supervisor_->applyBuffer(slot, effectiveBufferMs(index, globalBufferMs()));
    // A live edit of a shader control reaches the worker without a restart where the supervisor
    // can reach it; the recorded config is refreshed below so a re-activation cannot resurrect the
    // previous values.
    supervisor_->applyUnpack(slot, settings.splitFraction, settings.limitedRange,
                             settings.alphaGain, settings.alphaLift);
    // Recorded so a re-activation builds the config from what the card says now, not from what it said
    // when the worker was started.
    if (auto entry = runningConfigs_.find(index); entry != runningConfigs_.end()) {
        entry->audioDeviceId = settings.audioDeviceId;
        entry->volume = settings.volume;
        entry->mute = settings.mute;
        entry->bufferMs = effectiveBufferMs(index, globalBufferMs());
        entry->senderName = target->effectiveSpoutName().toStdString();
        // Layout is fixed for a live session; recording it makes the next activation honest.
        entry->senderPacksSbs = settings.senderPacksSbs;
    }
    // The live worker keeps its layout, but the supervisor's stored config must carry the declaration
    // so a restart of the worker rebuilds Start from it instead of falling back to opaque.
    supervisor_->applySenderPacksSbs(slot, settings.senderPacksSbs);
    updateBufferRttWarning(index);
}
void ReceiveTab::ensureSupervisorCards() {
    if (supervisor_ == nullptr) {
        return;
    }
    // Only the cards the user configured: the vector grows to the maximum and the rest are hidden.
    for (int index = 0; index < configuredCount_; ++index) {
        if (supervisorSlots_.contains(index)) {
            continue;
        }
        ReceiveCard *target = card(index);
        if (target == nullptr) {
            continue;
        }
        const receiver::ReceiveCardSettings settings = target->settings();
        versus::receiver::ReceiveCardConfig config;
        if (const auto parsed = versus::receiver::parseReceiveUrl(target->link().toStdString())) {
            config.streamId = parsed->streamId;
            config.room = parsed->room;
            config.password = parsed->password;
            config.passwordDisabled = parsed->passwordDisabled;
            config.salt = parsed->salt;
            config.wss = parsed->wss;
        }
        config.senderName = target->effectiveSpoutName().toStdString();
        config.redactedUrl = versus::receiver::redactUrl(target->link().toStdString());
        config.audioDeviceId = settings.audioDeviceId;
        config.volume = settings.volume;
        config.mute = settings.mute;
        config.bufferMs = effectiveBufferMs(index, globalBufferMs());
        // The unpack shader controls are the card's, and travel with the config so Start carries them.
        config.splitFraction = settings.splitFraction;
        config.limitedRange = settings.limitedRange;
        config.alphaGain = settings.alphaGain;
        config.alphaLift = settings.alphaLift;
        config.senderPacksSbs = settings.senderPacksSbs;
        config.allowedVideoCodecs = allowedVideoCodecs_;
        // A refused addCard is not fatal here: the card stays at rest and activateCard() reports it.
        const int slot = supervisor_->addCard(config);
        if (slot >= 0) {
            supervisorSlots_.insert(index, slot);
            uiIndexForSlot_.insert(slot, index);
            runningConfigs_.insert(index, config);
        }
    }
}
bool ReceiveTab::activateCard(int index) {
    ReceiveCard *target = card(index);
    if (target == nullptr) {
        return false;
    }
    const auto parsed = versus::receiver::parseReceiveUrl(target->link().toStdString());
    if (!parsed) {
        // A named failure on the card beats a worker that starts and exits: the operator typed the
        // link, so the link is what the message has to be about, redacted so secrets never appear
        // on screen or on stream.
        const QString redacted =
            QString::fromStdString(versus::receiver::redactUrl(target->link().toStdString()));
        target->setState(ReceiveCardUiState::Failed,
                         QStringLiteral("not a VDO.Ninja link: %1").arg(redacted));
        return false;
    }
    if (parsed->streamId.empty()) {
        // Room-only playback is out of scope for 0.3.0: the CLI and the worker protocol already
        // refuse it by name, and a worker started without a stream id would only sit idle while the
        // card hung in Starting.
        const QString redacted =
            QString::fromStdString(versus::receiver::redactUrl(target->link().toStdString()));
        target->setState(ReceiveCardUiState::Failed,
                         QStringLiteral("%1 has no view= stream id (room-only links are not supported in 0.3.0)")
                             .arg(redacted));
        return false;
    }

    ensureSupervisor();
    ensureSupervisorCards();
    const receiver::ReceiveCardSettings settings = target->settings();
    versus::receiver::ReceiveCardConfig config;
    config.streamId = parsed->streamId;
    config.room = parsed->room;
    config.password = parsed->password;
    config.passwordDisabled = parsed->passwordDisabled;
    config.salt = parsed->salt;
    config.wss = parsed->wss;
    config.senderName = target->effectiveSpoutName().toStdString();
    config.redactedUrl = versus::receiver::redactUrl(target->link().toStdString());
    config.audioDeviceId = settings.audioDeviceId;
    config.volume = settings.volume;
    config.mute = settings.mute;
    config.bufferMs = effectiveBufferMs(index, globalBufferMs());
    // The unpack shader controls are the card's, and travel with the config so Start carries them.
    config.splitFraction = settings.splitFraction;
    config.limitedRange = settings.limitedRange;
    config.alphaGain = settings.alphaGain;
    config.alphaLift = settings.alphaLift;
    config.senderPacksSbs = settings.senderPacksSbs;
    config.allowedVideoCodecs = allowedVideoCodecs_;

    // One supervisor card per UI card: reuse the slot if this card index already has one, updating
    // its config in place when the link changed so editing a card never leaks ghost slots into
    // receiveDiagnostics().
    int slot = supervisorSlots_.value(index, -1);
    const auto previous = runningConfigs_.find(index);
    const bool linkChanged =
        previous != runningConfigs_.end() &&
        (previous->streamId != config.streamId || previous->room != config.room ||
         previous->password != config.password ||
         previous->passwordDisabled != config.passwordDisabled ||
         previous->salt != config.salt || previous->wss != config.wss ||
         previous->senderName != config.senderName);
    if (slot >= 0 && linkChanged) {
        supervisor_->deactivate(slot);
        supervisor_->updateCardConfig(slot, config);
    }
    if (slot < 0) {
        const int created = supervisor_->addCard(config);
        if (created < 0) {
            target->setState(ReceiveCardUiState::Failed, QStringLiteral("the supervisor refused the card"));
            return false;
        }
        supervisorSlots_.insert(index, created);
        uiIndexForSlot_.insert(created, index);
        slot = created;
    } else if (!linkChanged) {
        // The card already owns a slot: push the current config into the supervisor before activating
        // so edits made while stopped/failed are not lost. The layout opt-in is a Start-time fact, so
        // the stored config (which buildStartCommand() reads) must carry it now.
        supervisor_->updateCardConfig(slot, config);
        supervisor_->applyAudio(slot, config.audioDeviceId, config.volume, config.mute);
        supervisor_->applyBuffer(slot, config.bufferMs);
        supervisor_->applyUnpack(slot, config.splitFraction, config.limitedRange,
                                 config.alphaGain, config.alphaLift);
    }
    runningConfigs_.insert(index, config);
    target->setState(ReceiveCardUiState::Starting, QString());
    supervisor_->activate(slot);
    return true;
}

void ReceiveTab::deactivateCard(int index) {
    // Index cards_ directly: setCardCount() lowers configuredCount_ before deactivating the cards it
    // hides, so card(index) would be null and leave the hidden card stuck in its old state.
    auto cardAt = [this, index]() -> ReceiveCard * {
        if (index < 0 || index >= cards_.size()) {
            return nullptr;
        }
        return cards_.at(index);
    };
    if (supervisor_ == nullptr) {
        lastMeasuredRttMs_.remove(index);
        if (ReceiveCard *target = cardAt()) {
            target->setState(ReceiveCardUiState::Stopped, QString());
            target->setSupervisorDetails(0, 0.0, 0);
        }
        return;
    }
    const int slot = supervisorSlots_.value(index, -1);
    if (slot >= 0 && supervisor_->workerRunning(slot)) {
        // The worker publishes its own clear frame and the supervisor reports Stopped when it is gone;
        // painting Stopped here would hide a worker that is still holding the sender.
        supervisor_->deactivate(slot);
        return;
    }
    if (slot >= 0) {
        supervisor_->deactivate(slot);
    }
    lastMeasuredRttMs_.remove(index);
    if (ReceiveCard *target = cardAt()) {
        target->setState(ReceiveCardUiState::Stopped, QString());
        target->setSupervisorDetails(0, 0.0, 0);
    }
}

void ReceiveTab::updateBufferRttWarning(int uiIndex) {
    ReceiveCard *target = card(uiIndex);
    if (target == nullptr) {
        return;
    }
    if (target->state() != ReceiveCardUiState::Live) {
        target->setBufferRttWarning(0, 0);
        return;
    }
    const int rttMs = lastMeasuredRttMs_.value(uiIndex, 0);
    const int effectiveMs = effectiveBufferMs(uiIndex, globalBufferMs());
    const int recommended = ReceiveCard::recommendedBufferMsForRtt(rttMs, effectiveMs);
    target->setBufferRttWarning(recommended > 0 ? rttMs : 0, recommended);
}

ReceiveStatusSummary ReceiveTab::statusSummary() const {
    ReceiveStatusSummary summary;
    int firstFailed = -1;
    int firstWarned = -1;
    int firstConnecting = -1;
    QStringList tooltipLines;

    for (int i = 0; i < configuredCount_; ++i) {
        const ReceiveCard *c = card(i);
        if (c == nullptr) {
            continue;
        }
        const ReceiveCardUiState state = c->state();
        switch (state) {
            case ReceiveCardUiState::Live:
                ++summary.liveCount;
                if (c->hasBufferRttWarning()) {
                    ++summary.warningCount;
                    if (firstWarned < 0) {
                        firstWarned = i;
                    }
                }
                break;
            case ReceiveCardUiState::Starting:
            case ReceiveCardUiState::Reconnecting:
                ++summary.connectingCount;
                if (firstConnecting < 0) {
                    firstConnecting = i;
                }
                break;
            case ReceiveCardUiState::Failed:
                ++summary.failedCount;
                if (firstFailed < 0) {
                    firstFailed = i;
                }
                break;
            case ReceiveCardUiState::Stopped:
                break;
        }
        if (state != ReceiveCardUiState::Stopped) {
            tooltipLines << QStringLiteral("Card %1 (%2): %3")
                                .arg(i + 1)
                                .arg(c->derivedLabel(), c->statusText());
        }
    }

    summary.firstAttentionCard =
        firstFailed >= 0 ? firstFailed : (firstWarned >= 0 ? firstWarned : firstConnecting);

    if (summary.liveCount == 0 && summary.connectingCount == 0 && summary.failedCount == 0) {
        summary.text = QStringLiteral("Receive: Idle");
        summary.tooltip = QStringLiteral("No active receive cards. Click to open Receive.");
        return summary;
    }

    QStringList parts;
    if (summary.liveCount > 0) {
        parts << QStringLiteral("%1 LIVE").arg(summary.liveCount);
    }
    if (summary.warningCount > 0) {
        parts << QStringLiteral("%1 WARN").arg(summary.warningCount);
    }
    if (summary.connectingCount > 0) {
        parts << QStringLiteral("%1 CONNECTING").arg(summary.connectingCount);
    }
    if (summary.failedCount > 0) {
        parts << QStringLiteral("%1 FAILED").arg(summary.failedCount);
    }
    summary.text = QStringLiteral("Receive: %1").arg(parts.join(QStringLiteral(" \u00b7 ")));
    if (summary.firstAttentionCard >= 0) {
        tooltipLines << QStringLiteral("Click to jump to Card %1")
                            .arg(summary.firstAttentionCard + 1);
    }
    summary.tooltip = tooltipLines.join(QLatin1Char('\n'));
    return summary;
}

int ReceiveTab::focusAttentionCard() {
    const ReceiveStatusSummary summary = statusSummary();
    if (summary.firstAttentionCard < 0) {
        return -1;
    }
    ReceiveCard *target = card(summary.firstAttentionCard);
    if (target == nullptr) {
        return -1;
    }
    if (scrollArea_ != nullptr) {
        scrollArea_->ensureWidgetVisible(target, 0, 24);
        QTimer::singleShot(0, this, [this, targetPtr = QPointer<ReceiveCard>(target)]() {
            if (scrollArea_ != nullptr && targetPtr != nullptr && targetPtr->isVisible()) {
                scrollArea_->ensureWidgetVisible(targetPtr, 0, 24);
            }
        });
    }
    return summary.firstAttentionCard;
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
    // Configured cards only: a hidden card is deactivated by setCardCount(), and auto-starting it
    // would run a worker the user cannot see or stop.
    for (int index = 0; index < configuredCount_; ++index) {
        ReceiveCard *target = card(index);
        if (target != nullptr && target->isAutoStartEnabled()) {
            activateCard(index);
        }
    }
}
void ReceiveTab::loadFromSettings(const receiver::ReceiveSettings &settings)
{
    if (globalBufferSpin_ != nullptr) {
        const QSignalBlocker blocker(globalBufferSpin_);
        globalBufferSpin_->setValue(
            std::clamp(settings.globalBufferMs(), 0, receiver::ReceiveSettings::kMaxBufferMs));
    }
    setCardCount(settings.cardCount());
    for (int index = 0; index < configuredCount_ && index < cards_.size(); ++index) {
        cards_.at(index)->applySettings(settings.card(index));
    }
    updateSceneSetupUi();
}

void ReceiveTab::saveToSettings(receiver::ReceiveSettings *settings) const
{
    if (settings == nullptr) {
        return;
    }
    settings->setCardCount(configuredCount_);
    settings->setGlobalBufferMs(globalBufferMs());
    for (int index = 0; index < configuredCount_ && index < cards_.size(); ++index) {
        settings->setCard(index, cards_.at(index)->settings());
    }
}

int ReceiveTab::globalBufferMs() const
{
    return globalBufferSpin_ != nullptr ? globalBufferSpin_->value() : 0;
}

void ReceiveTab::setGlobalBufferMs(int ms)
{
    if (globalBufferSpin_ == nullptr) {
        return;
    }
    // Test and caller seam: clamped by the control's own range, and it goes through the same signal an
    // edit does, so persistence behaves identically.
    globalBufferSpin_->setValue(std::clamp(ms, 0, receiver::ReceiveSettings::kMaxBufferMs));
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

void ReceiveTab::setSceneSetupConfig(const receiver::SceneSetupConfig &config)
{
    sceneSetupConfig_ = config;
    for (ReceiveCard *c : cards_) {
        if (c != nullptr) {
            c->setSceneSetupBackend(sceneSetupConfig_.backend);
        }
    }
    updateSceneSetupUi();
}

void ReceiveTab::setAllowedVideoCodecs(std::vector<std::string> codecs)
{
    allowedVideoCodecs_ = std::move(codecs);
}

QStringList ReceiveTab::luaSenderNames() const
{
    QStringList names;
    for (int i = 0; i < configuredCount_; ++i) {
        ReceiveCard *c = card(i);
        if (c != nullptr && c->hasValidLink()) {
            names.append(c->effectiveSpoutName());
        }
    }
    return names;
}

QString ReceiveTab::formattedLuaSenderNames() const
{
    return luaSenderNames().join(QStringLiteral("\n"));
}

int ReceiveTab::copyLuaSenderNamesToClipboard()
{
    const QStringList names = luaSenderNames();
    if (names.isEmpty()) {
        return 0;
    }
    if (QClipboard *clipboard = QGuiApplication::clipboard()) {
        clipboard->setText(names.join(QStringLiteral("\n")));
    }
    return names.size();
}

void ReceiveTab::updateSceneSetupUi()
{
    if (sceneSetupAllButton_ == nullptr) {
        return;
    }
    int validCount = 0;
    for (int i = 0; i < configuredCount_; ++i) {
        ReceiveCard *c = card(i);
        if (c != nullptr && c->hasValidLink()) {
            ++validCount;
        }
    }

    switch (sceneSetupConfig_.backend) {
        case receiver::SceneSetupBackend::Obs:
            sceneSetupAllButton_->setText(QStringLiteral("Setup all in OBS"));
            sceneSetupAllButton_->setToolTip(
                QStringLiteral("Create or update OBS Spout sources for every configured receive card."));
            sceneSetupAllButton_->setEnabled(validCount > 0 && !sceneSetupInFlight_);
            break;
        case receiver::SceneSetupBackend::Streamlabs:
            sceneSetupAllButton_->setText(QStringLiteral("Setup all in Streamlabs"));
            sceneSetupAllButton_->setToolTip(QStringLiteral(
                "Create or update Streamlabs Desktop Spout sources for every configured receive card."));
            sceneSetupAllButton_->setEnabled(validCount > 0 && !sceneSetupInFlight_);
            break;
        case receiver::SceneSetupBackend::None:
            sceneSetupAllButton_->setText(QStringLiteral("Copy Spout names for Lua"));
            sceneSetupAllButton_->setToolTip(QStringLiteral(
                "Copy configured Spout sender names for the manual OBS Lua script, or enable OBS / "
                "Streamlabs in the Settings tab."));
            sceneSetupAllButton_->setEnabled(validCount > 0);
            break;
    }
}

void ReceiveTab::triggerSceneSetup(const QVector<int> &cardIndices)
{
    if (sceneSetupInFlight_ || sceneSetupConfig_.backend == receiver::SceneSetupBackend::None) {
        return;
    }

    std::vector<receiver::SceneSetupTarget> targets;
    QStringList previewLines;
    for (int index : cardIndices) {
        ReceiveCard *c = card(index);
        if (c == nullptr || !c->hasValidLink()) {
            continue;
        }
        receiver::SceneSetupTarget target;
        target.slot = index + 1;
        target.inputName = receiver::buildSourceName(sceneSetupConfig_.sourcePrefix, target.slot);
        target.spoutSender = c->effectiveSpoutName().toStdString();
        previewLines.append(QStringLiteral("• %1  →  %2")
                                .arg(QString::fromStdString(target.inputName),
                                     QString::fromStdString(target.spoutSender)));
        targets.push_back(std::move(target));
    }

    if (targets.empty()) {
        return;
    }

    const QString appName = (sceneSetupConfig_.backend == receiver::SceneSetupBackend::Obs)
                                ? QStringLiteral("OBS Studio")
                                : QStringLiteral("Streamlabs Desktop");
    const QString sceneName = sceneSetupConfig_.sceneName.empty()
                                  ? QStringLiteral("Spout Put Receiver")
                                  : QString::fromStdString(sceneSetupConfig_.sceneName);

    // Single dialog for both confirmation and inline result so the user always sees what is being
    // changed without clicking through a second popup for a one-line result.
    SceneSetupDialog dialog(this);
    dialog.setObjectName(QStringLiteral("sceneSetupDialog"));
    dialog.setWindowTitle(QStringLiteral("%1 Scene Setup").arg(appName));
    dialog.setMinimumWidth(460);

    auto *dialogLayout = new QVBoxLayout(&dialog);
    dialogLayout->setContentsMargins(16, 16, 16, 16);
    dialogLayout->setSpacing(10);

    auto *headerLabel = new QLabel(
        QStringLiteral("Create or update %1 Spout source%2 in %3\n\nScene: %4\n\n%5")
            .arg(targets.size())
            .arg(targets.size() == 1 ? QString() : QStringLiteral("s"))
            .arg(appName, sceneName, previewLines.join(QStringLiteral("\n"))),
        &dialog);
    headerLabel->setWordWrap(true);
    dialogLayout->addWidget(headerLabel);

    auto *noteLabel = new QLabel(
        QStringLiteral("Existing source positions, filters, and your active scene will not be changed."),
        &dialog);
    noteLabel->setWordWrap(true);
    noteLabel->setStyleSheet(QStringLiteral("color: #89a2ba;"));
    dialogLayout->addWidget(noteLabel);

    auto *statusLabel = new QLabel(&dialog);
    statusLabel->setObjectName(QStringLiteral("sceneSetupDialogStatus"));
    statusLabel->setWordWrap(true);
    statusLabel->setVisible(false);
    dialogLayout->addWidget(statusLabel);

    auto *skipConfirmCheck =
        new QCheckBox(QStringLiteral("Skip confirmation and run immediately next time"), &dialog);
    skipConfirmCheck->setObjectName(QStringLiteral("sceneSetupSkipConfirm"));
    skipConfirmCheck->setChecked(sceneSetupConfig_.skipConfirm);
    dialogLayout->addWidget(skipConfirmCheck);

    auto *buttonRow = new QHBoxLayout();
    buttonRow->addStretch(1);
    auto *runButton = new QPushButton(QStringLiteral("Run Setup"), &dialog);
    runButton->setObjectName(QStringLiteral("sceneSetupConfirmButton"));
    runButton->setDefault(true);
    auto *closeButton = new QPushButton(QStringLiteral("Cancel"), &dialog);
    closeButton->setObjectName(QStringLiteral("sceneSetupCloseButton"));
    buttonRow->addWidget(runButton);
    buttonRow->addWidget(closeButton);
    dialogLayout->addLayout(buttonRow);

    connect(skipConfirmCheck, &QCheckBox::toggled, this, [this](bool checked) {
        if (sceneSetupConfig_.skipConfirm != checked) {
            sceneSetupConfig_.skipConfirm = checked;
            emit sceneSetupConfigChanged(sceneSetupConfig_);
        }
    });

    auto running = std::make_shared<bool>(false);
    dialog.setRunning(running);
    connect(closeButton, &QPushButton::clicked, &dialog, [&dialog, running]() {
        if (!*running) {
            dialog.reject();
        }
    });

    auto startRun = [this, &dialog, targets, appName, statusLabel, runButton, closeButton,
                     running]() {
        if (*running) return;
        *running = true;
        sceneSetupInFlight_ = true;
        updateSceneSetupUi();
        runButton->setEnabled(false);
        closeButton->setEnabled(false);
        statusLabel->setStyleSheet(QStringLiteral("color: #89a2ba;"));
        statusLabel->setText(QStringLiteral("Applying changes to %1...").arg(appName));
        statusLabel->setVisible(true);

        const receiver::SceneSetupConfig snapshot = sceneSetupConfig_;
        // The result is written on the worker and read on the GUI thread only after finished: no
        // QPointer is touched from the background thread.
        auto result = std::make_shared<receiver::SceneSetupResult>();
        QThread *worker = QThread::create([snapshot, targets, result]() {
            *result = receiver::runSceneSetup(snapshot, targets);
        });
        // Context `this` queues the handler onto the GUI thread and Qt drops it when the tab is gone.
        connect(worker, &QThread::finished, this,
                [this, worker, result, dlg = QPointer<QDialog>(&dialog), statusLabel, runButton,
                 closeButton, running]() {
                    if (sceneSetupWorker_ == worker) {
                        sceneSetupWorker_ = nullptr;
                    }
                    worker->deleteLater();
                    *running = false;
                    sceneSetupInFlight_ = false;
                    updateSceneSetupUi();
                    if (!dlg) return;
                    runButton->setVisible(false);
                    closeButton->setText(QStringLiteral("Close"));
                    closeButton->setEnabled(true);
                    closeButton->setDefault(true);

                    const receiver::SceneSetupResult &res = *result;
                    if (!res.ok) {
                        statusLabel->setStyleSheet(QStringLiteral("color: #ff4d5a;"));
                        statusLabel->setText(QString::fromStdString(res.error));
                        return;
                    }
                    QString message = QString::fromStdString(res.summary);
                    if (!res.warnings.empty()) {
                        QStringList warnLines;
                        for (const auto &w : res.warnings) {
                            warnLines.append(QStringLiteral("• %1").arg(QString::fromStdString(w)));
                        }
                        message += QStringLiteral("\n\nWarnings:\n") +
                                   warnLines.join(QStringLiteral("\n"));
                        statusLabel->setStyleSheet(QStringLiteral("color: #f0b84d;"));
                    } else {
                        statusLabel->setStyleSheet(QStringLiteral("color: #00c2ff;"));
                    }
                    statusLabel->setText(message);
                });
        sceneSetupWorker_ = worker;
        worker->start();
    };

    connect(runButton, &QPushButton::clicked, &dialog, startRun);

    if (sceneSetupConfig_.skipConfirm) {
        QTimer::singleShot(0, &dialog, startRun);
    }

    dialog.exec();
}

}  // namespace versus::ui

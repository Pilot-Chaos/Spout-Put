#include "versus/ui/main_window.h"

#include "versus/diagnostics/parent_log_path.h"
#include "versus/receiver/receive_settings.h"
#include "versus/receiver/receiver_diagnostics.h"
#include "versus/receiver/receiver_log.h"
#include "versus/receiver/receiver_supervisor.h"
#include "versus/receiver/support_bundle.h"
#include "versus/ui/receive_card.h"
#include "versus/ui/receive_tab.h"
#include "versus/ui/settings_tab.h"
#include "versus/ui/source_enumerator.h"
#include "versus/ui/update_checker.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHelpEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequence>
#include <QLabel>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPainter>
#include <QPalette>
#include <QPixmap>
#include <QProcess>
#include <QPushButton>
#include <QSaveFile>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QShortcut>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QStyle>
#include <QStyleFactory>
#include <QStyleHints>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QToolTip>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include <chrono>
#include <spdlog/spdlog.h>

#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h>
#endif

#ifndef APP_VERSION
#define APP_VERSION "dev"
#endif

namespace versus::ui {

namespace {

const QString COLOR_BG = QStringLiteral("#0b1016");
const QString COLOR_INPUT = QStringLiteral("#101b27");
const QString COLOR_ACCENT = QStringLiteral("#00c2ff");
const QString COLOR_ACCENT_HOVER = QStringLiteral("#3dd8ff");
const QString COLOR_ACCENT_TEXT = QStringLiteral("#06131a");
const QString COLOR_TEXT = QStringLiteral("#eaf4ff");
const QString COLOR_TEXT_DIM = QStringLiteral("#89a2ba");
const QString COLOR_RED = QStringLiteral("#ff4d5a");
const QString COLOR_YELLOW = QStringLiteral("#f0b84d");

const QString APP_BRAND = QStringLiteral("Spout Put");
const QString APP_TRAY_IDLE = QStringLiteral("Spout Put - Idle");
const QString APP_TRAY_LIVE = QStringLiteral("Spout Put - LIVE");
const QString APP_VERSION_TEXT = QStringLiteral(APP_VERSION);

qint64 steadyNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

QIcon makeBrandTrayFallbackIcon()
{
    QPixmap pix(32, 32);
    pix.fill(Qt::transparent);
    QPainter painter(&pix);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setBrush(QColor(QStringLiteral("#0f2233")));
    painter.setPen(QPen(QColor(QStringLiteral("#00c2ff")), 2.0));
    painter.drawRoundedRect(2, 2, 28, 28, 6, 6);
    painter.setPen(QColor(QStringLiteral("#eaf4ff")));
    QFont font = painter.font();
    font.setBold(true);
    font.setPointSize(11);
    painter.setFont(font);
    painter.drawText(pix.rect(), Qt::AlignCenter, QStringLiteral("SP"));
    return QIcon(pix);
}

QIcon makeTrayLiveIcon(const QIcon &baseIcon, bool live)
{
    if (!live) {
        return baseIcon;
    }
    QPixmap pix = baseIcon.pixmap(32, 32);
    if (pix.isNull()) {
        pix = makeBrandTrayFallbackIcon().pixmap(32, 32);
    }
    QPainter painter(&pix);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setBrush(QColor(QStringLiteral("#ff4d5a")));
    painter.setPen(QPen(QColor(QStringLiteral("#06131a")), 1.5));
    painter.drawEllipse(pix.width() - 12, 2, 10, 10);
    return QIcon(pix);
}

bool isTestExecutable()
{
    const QString exeName = QFileInfo(QCoreApplication::applicationFilePath()).fileName();
    return exeName.startsWith(QStringLiteral("test_"), Qt::CaseInsensitive) ||
           exeName.startsWith(QStringLiteral("fake_"), Qt::CaseInsensitive);
}

QString normalizeFirewallAppPath(const QString &path)
{
    QString native = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
    return native.toLower();
}

bool hasInboundFirewallRuleForApp()
{
#if defined(_WIN32)
    const QString appPath = normalizeFirewallAppPath(QCoreApplication::applicationFilePath());
    QProcess proc;
    proc.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
    proc.start(QStringLiteral("netsh"),
               {QStringLiteral("advfirewall"),
                QStringLiteral("firewall"),
                QStringLiteral("show"),
                QStringLiteral("rule"),
                QStringLiteral("name=all"),
                QStringLiteral("dir=in")});
    if (!proc.waitForFinished(1500)) {
        proc.kill();
        return true;
    }
    const QString output = QString::fromLocal8Bit(proc.readAllStandardOutput()).toLower();
    if (output.isEmpty()) {
        return true;
    }
    if (output.contains(appPath)) {
        return true;
    }
    const QString exeName = QFileInfo(appPath).fileName().toLower();
    if (!exeName.isEmpty() && output.contains(exeName)) {
        return true;
    }
    return false;
#else
    return true;
#endif
}

QString openSlotsSettingsKey()
{
    return QStringLiteral("senders/openSlots");
}

}  // namespace

MainWindow::ParsedStreamTarget MainWindow::parseStreamTargetInput(const QString &input)
{
    return SendTab::parseStreamTargetInput(input);
}

QString MainWindow::sanitizeStreamTargetForUi(const QString &input)
{
    return SendTab::sanitizeStreamTargetForUi(input);
}

webrtc::IceMode MainWindow::iceModeFromUiValue(const QString &value)
{
    return SendTab::iceModeFromUiValue(value);
}

bool MainWindow::micFeedsPrimarySource(const QString &audioSourceMode, bool includeMicrophone)
{
    return SendTab::micFeedsPrimarySource(audioSourceMode, includeMicrophone);
}

MainWindow::MainWindow(app::VersusApp *testCore, QWidget *parent)
    : MainWindow(testCore, RuntimeOptions{}, parent)
{
}

MainWindow::MainWindow(app::VersusApp *testCore,
                       const RuntimeOptions &options,
                       QWidget *parent)
    : QMainWindow(parent),
      testCore_(testCore),
      runtimeOptions_(options),
      sources_(std::make_unique<SourceEnumerator>())
{
    if (testCore_ == nullptr) {
        senderSupervisor_ = std::make_unique<sender::SenderSupervisor>(
            QCoreApplication::applicationFilePath(),
            QStringList{QStringLiteral("--sender-worker")},
            this);
        connect(senderSupervisor_.get(), &sender::SenderSupervisor::slotStateChanged, this,
                &MainWindow::onSenderSlotStateChanged);
        connect(senderSupervisor_.get(), &sender::SenderSupervisor::slotStatsUpdated, this,
                &MainWindow::onSenderSlotStatsUpdated);
        connect(senderSupervisor_.get(), &sender::SenderSupervisor::slotRuntimeEvent, this,
                &MainWindow::onSenderSlotRuntimeEvent);
    }

    setWindowTitle(QStringLiteral("Spout Put - Powered by VDO.Ninja"));
    setMinimumSize(760, 520);
    resize(980, 720);
    if (qApp) {
        qApp->installEventFilter(this);
    }

    diagnosticsTimer_ = new QTimer(this);
    diagnosticsTimer_->setInterval(5000);
    connect(diagnosticsTimer_, &QTimer::timeout, this, [this]() {
        if (recordDiagnosticsJson_ && anySenderLiveOrTransitioning()) {
            if (senderSupervisor_) {
                for (SendTab *tab : senderTabs_) {
                    if (tab && tab->isLiveOrTransitioning()) {
                        senderSupervisor_->requestDiagnostics(tab->slot());
                    }
                }
            }
            writeDiagnosticsJsonSnapshot("periodic");
        }
    });

    applyDarkTheme();
    setupMenuBar();
    setupUI();
    setupKeyboardShortcuts();

    if (runtimeOptions_.systemIntegrationsEnabled) {
        setupTrayIcon();
        QTimer::singleShot(0, this, &MainWindow::showFirewallWarningIfNeeded);
    }

    // Apply the cached decoder allowlist before any saved receive card auto-starts.
    initializeCodecCompatibility();
    loadPersistedWindowSettings();
    updateSenderTabVisuals();
    updateSenderStatusStrip();
    updateGpuLoadWarningBanner();
    updateMinimumWindowWidth();
    updateActionStates();
    updateTrayLiveIndicator();
}

MainWindow::~MainWindow()
{
    if (qApp) {
        qApp->removeEventFilter(this);
    }
    if (codecProbeProcess_) {
        codecProbeProcess_->disconnect(this);
        if (codecProbeProcess_->state() != QProcess::NotRunning) {
            codecProbeProcess_->kill();
            codecProbeProcess_->waitForFinished(1000);
        }
        codecProbeProcess_->deleteLater();
        codecProbeProcess_ = nullptr;
    }
    if (diagnosticsTimer_) {
        diagnosticsTimer_->stop();
    }
    if (senderSupervisor_) {
        senderSupervisor_->stopAll();
    }
    if (receiveTab_) {
        receiveTab_->deactivateAll();
    }
}

void MainWindow::showFirewallWarningIfNeeded()
{
    if (!runtimeOptions_.systemIntegrationsEnabled || !runtimeOptions_.persistedSettingsEnabled ||
        isTestExecutable()) {
        return;
    }
    QSettings settings = presets::uiSettings();
    if (settings.value(QStringLiteral("ui/firewallPromptShown"), false).toBool()) {
        return;
    }
    if (hasInboundFirewallRuleForApp()) {
        return;
    }
    settings.setValue(QStringLiteral("ui/firewallPromptShown"), true);
    QMessageBox::information(
        this,
        QStringLiteral("Windows Firewall Notice"),
        QStringLiteral("If Windows Defender Firewall prompts when going live, allow Spout Put "
                       "on Private networks so peer WebRTC connections can negotiate."));
}

QString MainWindow::diagnosticsLogFolderPath() const
{
    if (!runtimeOptions_.diagnosticsLogFolderOverride.isEmpty()) {
        QDir().mkpath(runtimeOptions_.diagnosticsLogFolderOverride);
        return runtimeOptions_.diagnosticsLogFolderOverride;
    }
    const QString dir = QString::fromStdString(versus::diagnostics::parentLogDirectory());
    QDir().mkpath(dir);
    return dir;
}

QString MainWindow::startDiagnosticsJsonSessionPath()
{
    const QString folder = diagnosticsLogFolderPath();
    const QString stamp =
        QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz"));
    activeDiagnosticsJsonPath_ =
        QDir(folder).filePath(QStringLiteral("spout-put-diagnostics-%1.json").arg(stamp));
    return activeDiagnosticsJsonPath_;
}

bool MainWindow::writeDiagnosticsJsonSnapshot(const char *reason, bool startNewSession)
{
    if (!recordDiagnosticsJson_ && !startNewSession) {
        return false;
    }
    if (startNewSession || activeDiagnosticsJsonPath_.isEmpty()) {
        startDiagnosticsJsonSessionPath();
    }
    const QByteArray payload = buildCombinedDiagnosticsJson();
    QSaveFile out(activeDiagnosticsJsonPath_);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        spdlog::warn("[Diagnostics] Failed to record diagnostics JSON reason={} path={}",
                     reason ? reason : "unspecified",
                     activeDiagnosticsJsonPath_.toStdString());
        return false;
    }
    out.write(payload);
    if (!out.commit()) {
        spdlog::warn("[Diagnostics] Failed to record diagnostics JSON reason={} path={}",
                     reason ? reason : "unspecified",
                     activeDiagnosticsJsonPath_.toStdString());
        return false;
    }
    spdlog::info("[Diagnostics] Recorded diagnostics JSON reason={} path={}",
                 reason ? reason : "unspecified",
                 activeDiagnosticsJsonPath_.toStdString());
    return true;
}

void MainWindow::onRecordDiagnosticsJsonToggled(bool checked)
{
    if (checked) {
        recordDiagnosticsJson_ = true;
        writeDiagnosticsJsonSnapshot("menu-enable", /*startNewSession=*/true);
        if (anySenderLiveOrTransitioning() && diagnosticsTimer_) {
            diagnosticsTimer_->start();
        }
        return;
    }

    if (anySenderLiveOrTransitioning() && !activeDiagnosticsJsonPath_.isEmpty()) {
        writeDiagnosticsJsonSnapshot("menu-disabled", /*startNewSession=*/false);
    }
    recordDiagnosticsJson_ = false;
    activeDiagnosticsJsonPath_.clear();
    if (diagnosticsTimer_) {
        diagnosticsTimer_->stop();
    }
}

bool MainWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::ToolTip) {
        auto *help = static_cast<QHelpEvent *>(event);
        auto *widget = qobject_cast<QWidget *>(watched);
        if (help && widget) {
            const QString tip = widget->toolTip();
            if (tip.size() > 90 && !tip.contains(QLatin1Char('<'))) {
                const QString wrapped =
                    QStringLiteral("<div style=\"width: 420px; white-space: pre-wrap;\">%1</div>")
                        .arg(tip.toHtmlEscaped());
                QToolTip::showText(help->globalPos(), wrapped, widget, widget->rect());
                return true;
            }
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::requestQuit()
{
    saveWindowGeometry();
    saveReceiveSettings();
    saveSceneSetupSettings();
    if (recordDiagnosticsJson_ && !activeDiagnosticsJsonPath_.isEmpty()) {
        writeDiagnosticsJsonSnapshot("quit", /*startNewSession=*/false);
    }
    if (diagnosticsTimer_) {
        diagnosticsTimer_->stop();
    }
    stopAllSenders();
    stopReceiveWorkers();
    allowWindowClose_ = true;
    QApplication::quit();
}

void MainWindow::requestStop()
{
    if (liveOrTransitioningSenderCount() > 1) {
        stopAllSenders();
        return;
    }
    if (SendTab *tab = activeOrLastSendTab()) {
        tab->requestStop();
    }
}

void MainWindow::stopAllSenders()
{
    if (senderSupervisor_) {
        senderSupervisor_->stopAll();
    }
    for (SendTab *tab : senderTabs_) {
        if (tab && tab->isLiveOrTransitioning()) {
            tab->requestStop();
        }
    }
    updateSenderTabVisuals();
    updateSenderStatusStrip();
    updateActionStates();
    updateTrayLiveIndicator();
}

void MainWindow::loadPersistedWindowSettings()
{
    if (runtimeOptions_.persistedSettingsEnabled) {
        QSettings settings = presets::uiSettings();
        const QByteArray geometry = settings.value(QStringLiteral("window/geometry")).toByteArray();
        if (!geometry.isEmpty()) {
            restoreGeometry(geometry);
        }
        minimizeToTrayOnClose_ =
            settings.value(QStringLiteral("ui/minimizeToTrayOnClose"), false).toBool();
        if (minimizeToTrayOnCloseAction_ && minimizeToTrayOnCloseAction_->isEnabled()) {
            const QSignalBlocker blocker(minimizeToTrayOnCloseAction_);
            minimizeToTrayOnCloseAction_->setChecked(minimizeToTrayOnClose_);
        }
    }

    if (receiveTab_ != nullptr) {
        suppressReceiveSave_ = true;
        if (runtimeOptions_.persistedSettingsEnabled) {
            receiveTab_->loadFromSettings(receiveSettings_);
        } else {
            receiveTab_->setCardCount(receiver::ReceiveSettings::kDefaultCardCount);
            receiveTab_->setGlobalBufferMs(receiver::ReceiveSettings::kDefaultGlobalBufferMs);
        }
        suppressReceiveSave_ = false;
        if (runtimeOptions_.persistedSettingsEnabled && runtimeOptions_.systemIntegrationsEnabled) {
            receiveTab_->applyAutoStart();
        }
    }

    if (settingsTab_ != nullptr) {
        if (runtimeOptions_.persistedSettingsEnabled) {
            const receiver::SceneSetupConfig loadedScene = sceneSetupSettings_.load();
            settingsTab_->applyConfig(loadedScene);
            if (receiveTab_) {
                receiveTab_->setSceneSetupConfig(loadedScene);
            }
        } else if (receiveTab_) {
            receiveTab_->setSceneSetupConfig(settingsTab_->config());
        }
    }
}

void MainWindow::saveReceiveSettings()
{
    if (receiveSaveTimer_) {
        receiveSaveTimer_->stop();
    }
    if (!runtimeOptions_.persistedSettingsEnabled || suppressReceiveSave_ || receiveTab_ == nullptr) {
        return;
    }
    receiveTab_->saveToSettings(&receiveSettings_);
}

void MainWindow::scheduleReceiveSave()
{
    if (!runtimeOptions_.persistedSettingsEnabled || suppressReceiveSave_ || receiveTab_ == nullptr) {
        return;
    }
    if (receiveSaveTimer_ == nullptr) {
        receiveSaveTimer_ = new QTimer(this);
        receiveSaveTimer_->setSingleShot(true);
        receiveSaveTimer_->setInterval(250);
        connect(receiveSaveTimer_, &QTimer::timeout, this, &MainWindow::saveReceiveSettings);
    }
    receiveSaveTimer_->start();
}

void MainWindow::saveSceneSetupSettings()
{
    if (!runtimeOptions_.persistedSettingsEnabled || settingsTab_ == nullptr) {
        return;
    }
    sceneSetupSettings_.save(settingsTab_->config());
}

void MainWindow::stopReceiveWorkers()
{
    if (receiveTab_ != nullptr) {
        receiveTab_->deactivateAll();
    }
}

bool MainWindow::resetPersistedSettingsToDefaults()
{
    if (!runtimeOptions_.persistedSettingsEnabled || anySenderLiveOrTransitioning()) {
        return false;
    }

    {
        QSettings settings = presets::uiSettings();
        settings.clear();
        settings.sync();
        if (settings.status() != QSettings::NoError) {
            // Leave the running app untouched when the store could not be reset.
            return false;
        }
    }

    if (receiveSaveTimer_) {
        receiveSaveTimer_->stop();
    }
    if (diagnosticsTimer_) {
        diagnosticsTimer_->stop();
    }
    recordDiagnosticsJson_ = false;
    activeDiagnosticsJsonPath_.clear();
    if (recordDiagnosticsJsonAction_) {
        const QSignalBlocker blocker(recordDiagnosticsJsonAction_);
        recordDiagnosticsJsonAction_->setChecked(false);
    }

    receiveSettings_.clear();
    sceneSetupSettings_.clear();
    stopReceiveWorkers();

    minimizeToTrayOnClose_ = false;
    if (minimizeToTrayOnCloseAction_ && minimizeToTrayOnCloseAction_->isEnabled()) {
        const QSignalBlocker blocker(minimizeToTrayOnCloseAction_);
        minimizeToTrayOnCloseAction_->setChecked(false);
    }

    // Close extra sender tabs back down to primary slot 0 and reset its controls.
    QVector<int> extraSlots;
    for (SendTab *tab : senderTabs_) {
        if (tab && tab->slot() > 0) {
            extraSlots.push_back(tab->slot());
        }
    }
    resettingSettings_ = true;
    for (int extraSlot : extraSlots) {
        closeSenderTab(extraSlot, /*promptIfLive=*/false);
    }
    resettingSettings_ = false;
    if (SendTab *primary = primarySendTab()) {
        primary->resetUiAfterSettingsCleared();
    }
    persistOpenSenderSlots();

    if (receiveTab_ != nullptr) {
        suppressReceiveSave_ = true;
        receiveTab_->setCardCount(receiver::ReceiveSettings::kDefaultCardCount);
        receiveTab_->setGlobalBufferMs(receiver::ReceiveSettings::kDefaultGlobalBufferMs);
        receiveTab_->loadFromSettings(receiveSettings_);
        receiveTab_->setSceneSetupConfig(receiver::SceneSetupConfig{});
        suppressReceiveSave_ = false;
    }
    if (settingsTab_ != nullptr) {
        settingsTab_->applyConfig(receiver::SceneSetupConfig{});
    }

    updateSenderTabVisuals();
    updateSenderStatusStrip();
    updateGpuLoadWarningBanner();
    updateMinimumWindowWidth();
    updateActionStates();
    resize(std::max(980, minimumWidth()), 720);
    return true;
}

void MainWindow::onResetToDefaults()
{
    if (!runtimeOptions_.persistedSettingsEnabled) {
        QMessageBox::information(
            this,
            QStringLiteral("Reset Unavailable"),
            QStringLiteral("Persistent settings are disabled for this session."));
        return;
    }
    if (anySenderLiveOrTransitioning()) {
        QMessageBox::information(
            this,
            QStringLiteral("Stop All Streams First"),
            QStringLiteral("Stop all live sender streams before resetting settings to defaults."));
        return;
    }

    const auto reply = QMessageBox::question(
        this,
        QStringLiteral("Reset Settings to Defaults?"),
        QStringLiteral("Clear all saved sender tabs, stream IDs, passwords, presets, Receive cards, "
                       "and window settings back to their defaults?"),
        QMessageBox::Reset | QMessageBox::Cancel,
        QMessageBox::Cancel);
    if (reply != QMessageBox::Reset) {
        return;
    }

    if (!resetPersistedSettingsToDefaults()) {
        QMessageBox::warning(
            this,
            QStringLiteral("Reset Failed"),
            QStringLiteral("Saved settings could not be cleared. Nothing was reset; check that the "
                           "settings store is writable and try again."));
        return;
    }

    QMessageBox::information(
        this,
        QStringLiteral("Settings Reset"),
        QStringLiteral("All persisted Spout Put settings have been reset to defaults."));
}

void MainWindow::setupMenuBar()
{
    auto *fileMenu = menuBar()->addMenu(QStringLiteral("&File"));
    goLiveMenuAction_ = fileMenu->addAction(QStringLiteral("Go Live"));
    goLiveMenuAction_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_G));
    connect(goLiveMenuAction_, &QAction::triggered, this, [this]() {
        if (SendTab *tab = activeOrLastSendTab()) {
            tab->triggerGoLiveOrStop();
        }
    });

    stopAllSendersMenuAction_ = fileMenu->addAction(QStringLiteral("&Stop All Senders"));
    stopAllSendersMenuAction_->setObjectName(QStringLiteral("stopAllSendersAction"));
    connect(stopAllSendersMenuAction_, &QAction::triggered, this, &MainWindow::stopAllSenders);

    copyShareLinkAction_ = fileMenu->addAction(QStringLiteral("Copy Share Link"));
    connect(copyShareLinkAction_, &QAction::triggered, this, [this]() {
        if (SendTab *tab = activeOrLastSendTab()) {
            tab->copyShareLink();
        }
    });

    openShareLinkAction_ = fileMenu->addAction(QStringLiteral("Open Share Link"));
    connect(openShareLinkAction_, &QAction::triggered, this, [this]() {
        if (SendTab *tab = activeOrLastSendTab()) {
            if (!tab->confirmShareWhileLive()) {
                return;
            }
            const QString link = tab->candidateShareLink();
            if (!link.isEmpty()) {
                QDesktopServices::openUrl(QUrl(link));
            }
        }
    });

    fileMenu->addSeparator();
    resetDefaultsAction_ = fileMenu->addAction(QStringLiteral("&Reset to Defaults..."));
    resetDefaultsAction_->setObjectName(QStringLiteral("resetDefaultsAction"));
    resetDefaultsAction_->setEnabled(runtimeOptions_.persistedSettingsEnabled);
    connect(resetDefaultsAction_, &QAction::triggered, this, &MainWindow::onResetToDefaults);

    fileMenu->addSeparator();
    auto *quitAction = fileMenu->addAction(QStringLiteral("Quit"));
    quitAction->setShortcut(QKeySequence::Quit);
    connect(quitAction, &QAction::triggered, this, &MainWindow::requestQuit);

    auto *viewMenu = menuBar()->addMenu(QStringLiteral("&View"));
    auto *refreshAction = viewMenu->addAction(QStringLiteral("Refresh Windows"));
    refreshAction->setShortcut(QKeySequence::Refresh);
    connect(refreshAction, &QAction::triggered, this, [this]() {
        for (SendTab *tab : senderTabs_) {
            if (tab) {
                tab->refreshWindowsAndSources();
            }
        }
    });

    minimizeToTrayOnCloseAction_ = viewMenu->addAction(QStringLiteral("Minimize To Tray On Close"));
    minimizeToTrayOnCloseAction_->setCheckable(true);
    connect(minimizeToTrayOnCloseAction_, &QAction::toggled, this, [this](bool checked) {
        minimizeToTrayOnClose_ = checked;
        if (runtimeOptions_.persistedSettingsEnabled) {
            presets::uiSettings().setValue(QStringLiteral("ui/minimizeToTrayOnClose"), checked);
        }
    });

    auto *helpMenu = menuBar()->addMenu(QStringLiteral("&Help"));
    auto *aboutAction = helpMenu->addAction(QStringLiteral("About Spout Put"));
    connect(aboutAction, &QAction::triggered, this, [this]() {
        QMessageBox::about(
            this,
            QStringLiteral("About Spout Put"),
            QStringLiteral("%1\nVersion %2\nPowered by VDO.Ninja\nBased on Game Capture by Steve Seguin, AGPL-3.0")
                .arg(APP_BRAND, APP_VERSION_TEXT));
    });

    helpMenu->addSeparator();
    recordDiagnosticsJsonAction_ =
        helpMenu->addAction(QStringLiteral("Record Diagnostics JSON to Log Folder"));
    recordDiagnosticsJsonAction_->setObjectName(QStringLiteral("recordDiagnosticsJsonAction"));
    recordDiagnosticsJsonAction_->setCheckable(true);
    recordDiagnosticsJsonAction_->setChecked(recordDiagnosticsJson_);
    recordDiagnosticsJsonAction_->setStatusTip(QStringLiteral(
        "Session-only: writes live combined diagnostics JSON snapshots into the log folder."));
    connect(recordDiagnosticsJsonAction_, &QAction::toggled, this,
            &MainWindow::onRecordDiagnosticsJsonToggled);

    auto *exportBundleAction = helpMenu->addAction(QStringLiteral("&Export Support Bundle..."));
    connect(exportBundleAction, &QAction::triggered, this, [this]() {
        const QString defaultName = QStringLiteral("spout-put-support-%1.json")
                                        .arg(QDateTime::currentDateTimeUtc().toString(
                                            QStringLiteral("yyyyMMdd-HHmmss")));
        const QString path = QFileDialog::getSaveFileName(
            this, QStringLiteral("Export Support Bundle"), defaultName,
            QStringLiteral("JSON (*.json)"));
        if (path.isEmpty()) {
            return;
        }
        const QString parentLog = QString::fromStdString(versus::diagnostics::parentLogFilePath());
        const QByteArray bundle =
            versus::diagnostics::buildSupportBundle(buildCombinedDiagnosticsJson(), parentLog, 500);
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            QMessageBox::warning(this, QStringLiteral("Export Support Bundle"),
                                 QStringLiteral("Could not open %1 for writing.").arg(path));
            return;
        }
        if (file.write(bundle) != bundle.size() || !file.commit()) {
            QMessageBox::warning(this, QStringLiteral("Export Support Bundle"),
                                 QStringLiteral("Could not write the support bundle to %1.").arg(path));
        }
    });

    auto *openLogsAction = helpMenu->addAction(QStringLiteral("Open Log Folder"));
    connect(openLogsAction, &QAction::triggered, this, [this]() {
        QDesktopServices::openUrl(QUrl::fromLocalFile(diagnosticsLogFolderPath()));
    });

    helpMenu->addSeparator();
    auto *openVdoAction = helpMenu->addAction(QStringLiteral("Open VDO.Ninja"));
    connect(openVdoAction, &QAction::triggered, this, []() {
        QDesktopServices::openUrl(QUrl(QStringLiteral("https://vdo.ninja/")));
    });
}

void MainWindow::setupUI()
{
    auto *central = new QWidget(this);
    auto *outerLayout = new QVBoxLayout(central);
    outerLayout->setContentsMargins(0, 0, 0, 0);
    outerLayout->setSpacing(0);

    // Persistent cross-tab status strip (visible from Send, Receive, and Settings).
    senderStatusStrip_ = new QWidget(central);
    senderStatusStrip_->setObjectName(QStringLiteral("senderStatusStrip"));
    senderStatusStrip_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    senderStatusStrip_->setMinimumWidth(0);
    senderStatusStrip_->setFixedHeight(32);
    senderStatusStrip_->setStyleSheet(QStringLiteral(
        "QWidget#senderStatusStrip { background: #0f1a26; border-bottom: 1px solid #172432; }"));
    senderStatusLayout_ = new QHBoxLayout(senderStatusStrip_);
    senderStatusLayout_->setContentsMargins(10, 4, 10, 4);
    senderStatusLayout_->setSpacing(6);
    outerLayout->addWidget(senderStatusStrip_);

    // Soft non-blocking GPU load warning banner shown above 4 open sender tabs.
    gpuLoadWarningBanner_ = new QLabel(
        QStringLiteral("Running more than 4 simultaneous streams increases GPU encoder and D3D11 load."),
        central);
    gpuLoadWarningBanner_->setObjectName(QStringLiteral("gpuLoadWarningBanner"));
    gpuLoadWarningBanner_->setWordWrap(true);
    gpuLoadWarningBanner_->setStyleSheet(QStringLiteral(
        "QLabel#gpuLoadWarningBanner { background: #261f10; color: #f0b84d; "
        "border-bottom: 1px solid #594418; padding: 6px 12px; font-weight: 600; }"));
    gpuLoadWarningBanner_->setVisible(false);
    outerLayout->addWidget(gpuLoadWarningBanner_);

    mainTabs_ = new QTabWidget(central);
    mainTabs_->setObjectName(QStringLiteral("mainTabs"));
    mainTabs_->setMovable(false);
    mainTabs_->setTabsClosable(false);
    mainTabs_->setUsesScrollButtons(true);
    if (QTabBar *bar = mainTabs_->tabBar()) {
        bar->setUsesScrollButtons(true);
        bar->setExpanding(false);
    }

    // Build initial sender tabs (slot 0 guaranteed if persisted list is empty).
    QVector<int> initialSlots = loadPersistedOpenSenderSlots();
    if (initialSlots.isEmpty()) {
        initialSlots.push_back(0);
    }
    for (int slot : initialSlots) {
        if (senderTabs_.size() >= kMaxSenderTabs) {
            break;
        }
        if (sendTabForSlot(slot) != nullptr) {
            continue;
        }
        SendTab *tab = createSendTabForSlot(slot);
        senderTabs_.push_back(tab);
        mainTabs_->addTab(tab, QStringLiteral("Send"));
    }

    // Add "+ New sender" placeholder tab (hidden once senderTabs_.size() reaches kMaxSenderTabs).
    newSenderPlaceholder_ = new QWidget(mainTabs_);
    newSenderPlaceholder_->setObjectName(QStringLiteral("newSenderPlaceholder"));
    if (senderTabs_.size() < kMaxSenderTabs) {
        mainTabs_->addTab(newSenderPlaceholder_, QStringLiteral("+ New sender"));
    }

    receiveTab_ = new ReceiveTab(mainTabs_);
    receiveTab_->setWorkerExecutable(
        runtimeOptions_.receiverWorkerExecutable.isEmpty()
            ? QDir(QCoreApplication::applicationDirPath())
                  .filePath(QStringLiteral("spout-put-receiver.exe"))
            : runtimeOptions_.receiverWorkerExecutable);
    connect(receiveTab_, &ReceiveTab::settingsEdited, this, [this](int) { scheduleReceiveSave(); });
    connect(receiveTab_, &ReceiveTab::statusSummaryChanged, this,
            [this]() { updateSenderStatusStrip(); });
    connect(receiveTab_, &ReceiveTab::sceneSetupConfigChanged, this,
            [this](const receiver::SceneSetupConfig &cfg) {
                if (settingsTab_) {
                    settingsTab_->applyConfig(cfg);
                }
                if (receiveTab_) {
                    receiveTab_->setSceneSetupConfig(cfg);
                }
                saveSceneSetupSettings();
            });
    mainTabs_->addTab(receiveTab_, QStringLiteral("Receive"));

    settingsTab_ = new SettingsTab(mainTabs_);
    connect(settingsTab_, &SettingsTab::settingsChanged, this,
            [this](const receiver::SceneSetupConfig &cfg) {
                receiver::SceneSetupConfig merged = cfg;
                if (receiveTab_) {
                    receiveTab_->setSceneSetupConfig(merged);
                }
                saveSceneSetupSettings();
            });
    connect(settingsTab_, &SettingsTab::copyLuaNamesRequested, this, [this]() {
        if (receiveTab_ == nullptr || settingsTab_ == nullptr) {
            return;
        }
        const int count = receiveTab_->copyLuaSenderNamesToClipboard();
        if (count > 0) {
            settingsTab_->showLuaCopyFeedback(
                QStringLiteral("Copied %1 Spout source name%2 to clipboard.")
                    .arg(count)
                    .arg(count == 1 ? QString() : QStringLiteral("s")));
        } else {
            settingsTab_->showLuaCopyFeedback(QStringLiteral("No valid Receive cards to copy."));
        }
    });
    connect(settingsTab_, &SettingsTab::codecProbeRequested, this,
            [this]() { runCodecCompatibilityCheck(); });
    mainTabs_->addTab(settingsTab_, QStringLiteral("Settings"));

    mainTabs_->setCurrentIndex(0);
    connect(mainTabs_, &QTabWidget::currentChanged, this, [this](int index) {
        if (tabSyncInProgress_) {
            return;
        }
        QWidget *w = mainTabs_->widget(index);
        if (w == newSenderPlaceholder_) {
            addSenderTab(/*explicitSlot=*/-1, /*switchToNew=*/true);
            return;
        }
        if (auto *sendTab = qobject_cast<SendTab *>(w)) {
            lastFocusedSendSlot_ = sendTab->slot();
        }
        updateActionStates();
    });

    outerLayout->addWidget(mainTabs_, 1);

    // Footer status strip + UpdateChecker.
    auto *footerBar = new QHBoxLayout();
    footerBar->setContentsMargins(10, 4, 10, 4);
    updateStatusLabel_ = new QLabel(central);
    updateStatusLabel_->setObjectName(QStringLiteral("updateStatusLabel"));
    updateStatusLabel_->setStyleSheet(QStringLiteral("color: %1; font-size: 11px;").arg(COLOR_TEXT_DIM));
    updateStatusLabel_->setOpenExternalLinks(true);
    footerBar->addWidget(updateStatusLabel_);
    footerBar->addStretch(1);
    outerLayout->addLayout(footerBar);

    if (runtimeOptions_.systemIntegrationsEnabled && !isTestExecutable()) {
        const QString cacheDir =
            QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        const QString cachePath = QDir(cacheDir).filePath(QStringLiteral("update-check.json"));
        auto *checker = new UpdateChecker(APP_VERSION_TEXT, cachePath, this);
        auto refreshUpdateStatus = [this, checker]() {
            if (!updateStatusLabel_) {
                return;
            }
            const UpdateResult res = checker->result();
            if (res.status == UpdateStatus::Available && !res.version.isEmpty()) {
                updateStatusLabel_->setText(
                    QStringLiteral("<a href=\"%1\" style=\"color:#00c2ff;\">Update available: %2</a>")
                        .arg(QString::fromLatin1(ReleasesUrl), res.version));
            } else if (res.status == UpdateStatus::UpToDate) {
                updateStatusLabel_->setText(
                    QStringLiteral("Up to date (%1)").arg(APP_VERSION_TEXT));
            }
        };
        connect(checker, &UpdateChecker::statusChanged, this, refreshUpdateStatus);
        checker->checkForUpdates();
    }

    setCentralWidget(central);
}

void MainWindow::setupKeyboardShortcuts()
{
    for (int i = 0; i < 9; ++i) {
        auto *shortcut = new QShortcut(QKeySequence(Qt::CTRL | (Qt::Key_1 + i)), this);
        shortcut->setContext(Qt::WindowShortcut);
        connect(shortcut, &QShortcut::activated, this, [this, i]() {
            if (mainTabs_ == nullptr) {
                return;
            }
            int realIndex = 0;
            for (int tabIdx = 0; tabIdx < mainTabs_->count(); ++tabIdx) {
                if (mainTabs_->widget(tabIdx) == newSenderPlaceholder_) {
                    continue;
                }
                if (realIndex == i) {
                    mainTabs_->setCurrentIndex(tabIdx);
                    return;
                }
                ++realIndex;
            }
        });
        tabShortcuts_.push_back(shortcut);
    }
}

void MainWindow::setupTrayIcon()
{
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        spdlog::warn("[UI] System tray unavailable; disabling Minimize To Tray On Close");
        if (minimizeToTrayOnCloseAction_) {
            minimizeToTrayOnCloseAction_->setEnabled(false);
            minimizeToTrayOnCloseAction_->setChecked(false);
            minimizeToTrayOnCloseAction_->setToolTip(
                QStringLiteral("System tray is unavailable on this system"));
        }
        return;
    }

    trayIcon_ = new QSystemTrayIcon(this);
    trayBaseIcon_ = QIcon(QStringLiteral(":/icons/spout-put.png"));
    if (trayBaseIcon_.isNull()) {
        trayBaseIcon_ = QIcon(QStringLiteral(":/icons/spout-put.ico"));
    }
    if (trayBaseIcon_.isNull()) {
        trayBaseIcon_ = windowIcon();
    }
    if (trayBaseIcon_.isNull()) {
        trayBaseIcon_ = qApp->windowIcon();
    }
    if (trayBaseIcon_.isNull()) {
        trayBaseIcon_ = makeBrandTrayFallbackIcon();
    }
    trayIcon_->setIcon(trayBaseIcon_);
    trayIcon_->setToolTip(APP_TRAY_IDLE);

    trayMenu_ = new QMenu(this);
    showHideAction_ = trayMenu_->addAction(QStringLiteral("Hide"));
    connect(showHideAction_, &QAction::triggered, this, [this]() {
        if (isVisible()) {
            hide();
            showHideAction_->setText(QStringLiteral("Show"));
        } else {
            showNormal();
            raise();
            activateWindow();
            showHideAction_->setText(QStringLiteral("Hide"));
        }
    });

    trayMenu_->addSeparator();
    goLiveAction_ = trayMenu_->addAction(QStringLiteral("Go Live"));
    connect(goLiveAction_, &QAction::triggered, this, [this]() {
        if (SendTab *tab = activeOrLastSendTab()) {
            tab->triggerGoLiveOrStop();
        }
    });

    stopAllSendersTrayAction_ = trayMenu_->addAction(QStringLiteral("Stop All Senders"));
    connect(stopAllSendersTrayAction_, &QAction::triggered, this, &MainWindow::stopAllSenders);

    copyShareLinkTrayAction_ = trayMenu_->addAction(QStringLiteral("Copy Share Link"));
    connect(copyShareLinkTrayAction_, &QAction::triggered, this, [this]() {
        if (SendTab *tab = activeOrLastSendTab()) {
            tab->copyShareLink();
        }
    });

    openShareLinkTrayAction_ = trayMenu_->addAction(QStringLiteral("Open Share Link"));
    connect(openShareLinkTrayAction_, &QAction::triggered, this, [this]() {
        if (SendTab *tab = activeOrLastSendTab()) {
            if (!tab->confirmShareWhileLive()) {
                return;
            }
            const QString link = tab->candidateShareLink();
            if (!link.isEmpty()) {
                QDesktopServices::openUrl(QUrl(link));
            }
        }
    });

    trayMenu_->addSeparator();
    auto *quitAction = trayMenu_->addAction(QStringLiteral("Quit"));
    connect(quitAction, &QAction::triggered, this, &MainWindow::requestQuit);

    trayIcon_->setContextMenu(trayMenu_);
    connect(trayIcon_, &QSystemTrayIcon::activated, this, &MainWindow::onTrayIconActivated);
    trayIcon_->show();
    if (!trayIcon_->isVisible()) {
        spdlog::warn("[UI] Tray icon failed to show");
    }
}

void MainWindow::onTrayIconActivated(QSystemTrayIcon::ActivationReason reason)
{
    if (reason == QSystemTrayIcon::DoubleClick || reason == QSystemTrayIcon::Trigger) {
        if (isVisible() && !isMinimized()) {
            hide();
            if (showHideAction_) {
                showHideAction_->setText(QStringLiteral("Show"));
            }
        } else {
            showNormal();
            raise();
            activateWindow();
            if (showHideAction_) {
                showHideAction_->setText(QStringLiteral("Hide"));
            }
        }
    }
}

void MainWindow::applyDarkTheme()
{
    if (qApp != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
        if (QStyleHints *hints = QGuiApplication::styleHints()) {
            hints->setColorScheme(Qt::ColorScheme::Dark);
        }
#endif
        if (QStyleFactory::keys().contains(QStringLiteral("Fusion"), Qt::CaseInsensitive)) {
            qApp->setStyle(QStringLiteral("Fusion"));
        }

        const QColor bgColor(COLOR_BG);
        const QColor inputColor(COLOR_INPUT);
        const QColor textColor(COLOR_TEXT);
        const QColor dimTextColor(COLOR_TEXT_DIM);
        const QColor accentColor(COLOR_ACCENT);
        const QColor accentTextColor(COLOR_ACCENT_TEXT);
        const QColor disabledTextColor(QStringLiteral("#667b8f"));

        QPalette darkPalette;
        darkPalette.setColor(QPalette::Window, bgColor);
        darkPalette.setColor(QPalette::WindowText, textColor);
        darkPalette.setColor(QPalette::Base, inputColor);
        darkPalette.setColor(QPalette::AlternateBase, QColor(QStringLiteral("#13212e")));
        darkPalette.setColor(QPalette::ToolTipBase, QColor(QStringLiteral("#142332")));
        darkPalette.setColor(QPalette::ToolTipText, textColor);
        darkPalette.setColor(QPalette::Text, textColor);
        darkPalette.setColor(QPalette::Button, inputColor);
        darkPalette.setColor(QPalette::ButtonText, textColor);
        darkPalette.setColor(QPalette::BrightText, textColor);
        darkPalette.setColor(QPalette::Highlight, accentColor);
        darkPalette.setColor(QPalette::HighlightedText, accentTextColor);
        darkPalette.setColor(QPalette::PlaceholderText, dimTextColor);
        darkPalette.setColor(QPalette::Disabled, QPalette::WindowText, disabledTextColor);
        darkPalette.setColor(QPalette::Disabled, QPalette::Text, disabledTextColor);
        darkPalette.setColor(QPalette::Disabled, QPalette::ButtonText, disabledTextColor);
        darkPalette.setColor(QPalette::Disabled, QPalette::PlaceholderText, disabledTextColor);
        qApp->setPalette(darkPalette);
    }

    const QString styleSheet = QString(R"(
        QMainWindow, QWidget, QDialog, QMessageBox, QScrollArea {
            background-color: %1;
            color: %2;
        }
        QTabWidget::pane {
            border: 1px solid #26384a;
            background-color: %1;
            top: -1px;
        }
        QTabBar::tab {
            background-color: %3;
            color: #89a2ba;
            border: 1px solid #26384a;
            border-bottom: none;
            padding: 6px 12px;
            margin-right: 2px;
            border-top-left-radius: 4px;
            border-top-right-radius: 4px;
        }
        QTabBar::tab:selected {
            background-color: #162634;
            color: %2;
            border-color: #50667b;
            border-bottom: 2px solid %4;
        }
        QTabBar::tab:hover:!selected {
            background-color: #13212e;
            color: %2;
        }
        QTabBar::tab:disabled {
            background-color: #0d141b;
            color: #5f7285;
        }
        QTabBar::scroller, QTabBar QToolButton {
            background-color: %3;
            color: %2;
            border: 1px solid #26384a;
        }
        QGroupBox {
            border: 1px solid #2c3d4d;
            border-radius: 6px;
            margin-top: 12px;
            padding-top: 8px;
            background-color: %1;
            color: %2;
        }
        QGroupBox::title {
            subcontrol-origin: margin;
            subcontrol-position: top left;
            left: 10px;
            padding: 0 6px;
            color: %2;
            background-color: %1;
        }
        QHeaderView::section {
            background-color: #0e1822;
            color: #89a2ba;
            border: 1px solid #2c3d4d;
            padding: 4px 6px;
            font-weight: 600;
        }
        QTableWidget, QTableCornerButton::section {
            background-color: %3;
            color: %2;
            border: 1px solid #2c3d4d;
            gridline-color: #2c3d4d;
        }
        QLineEdit, QComboBox, QSpinBox {
            background-color: %3;
            color: %2;
            border: 1px solid #50667b;
            border-radius: 4px;
            padding: 6px 8px;
            min-height: 20px;
        }
        QLineEdit:focus, QComboBox:focus, QSpinBox:focus {
            border-color: %4;
        }
        QLineEdit:disabled, QComboBox:disabled, QSpinBox:disabled {
            background-color: #0d141b;
            color: #667b8f;
            border-color: #2c3d4d;
        }
        QCheckBox {
            color: %2;
            spacing: 8px;
            border: 1px solid transparent;
            border-radius: 3px;
            padding: 2px;
        }
        QCheckBox:focus {
            border-color: %4;
        }
        QCheckBox:disabled {
            color: #5f7285;
        }
        QCheckBox[locked="true"] {
            color: #5f7285;
        }
        QCheckBox::indicator {
            width: 14px;
            height: 14px;
        }
        QCheckBox::indicator:unchecked {
            border: 1px solid #70859a;
            background-color: #0d1620;
        }
        QCheckBox::indicator:disabled,
        QCheckBox[locked="true"]::indicator {
            border: 1px solid #3b4f62;
            background-color: #0b1520;
        }
        QCheckBox::indicator:checked {
            border: 1px solid %4;
            background-color: %4;
            image: url(:/icons/checkmark.xpm);
        }
        QCheckBox[locked="true"]::indicator:checked {
            border: 1px solid #3b4f62;
            background-color: #1d2f42;
        }
        QComboBox::drop-down {
            border: none;
            width: 20px;
        }
        QComboBox::down-arrow {
            image: url(:/icons/chevron-down.xpm);
            width: 12px;
            height: 8px;
        }
        QSpinBox::up-button, QSpinBox::down-button {
            subcontrol-origin: border;
            width: 24px;
            border-left: 1px solid #50667b;
        }
        QSpinBox::up-button {
            subcontrol-position: top right;
        }
        QSpinBox::down-button {
            subcontrol-position: bottom right;
        }
        QSpinBox::up-arrow {
            image: url(:/icons/chevron-up.xpm);
            width: 12px;
            height: 8px;
        }
        QSpinBox::down-arrow {
            image: url(:/icons/chevron-down.xpm);
            width: 12px;
            height: 8px;
        }
        QComboBox QAbstractItemView {
            background-color: %3;
            color: %2;
            selection-background-color: %4;
            selection-color: %6;
        }
        QListWidget {
            background-color: %3;
            color: %2;
            border: 1px solid #50667b;
            border-radius: 4px;
        }
        QListWidget::item {
            padding: 4px;
            border-radius: 4px;
        }
        QListWidget::item:selected {
            background-color: #16435a;
            color: %2;
            border: 2px solid %4;
        }
        QListWidget::item:hover {
            background-color: #162634;
        }
        QWidget#itemWidget {
            background-color: transparent;
            border: 2px solid transparent;
            border-radius: 4px;
        }
        QWidget#itemWidget[selectedSource="true"] {
            background-color: #16435a;
            border-color: %4;
        }
        QWidget#itemWidget QLabel {
            background-color: transparent;
        }
        QPushButton {
            background-color: %4;
            color: %6;
            border: 1px solid #56dcff;
            border-radius: 4px;
            padding: 8px 16px;
            font-weight: bold;
        }
        QPushButton:hover:enabled {
            background-color: %5;
        }
        QPushButton:focus {
            border: 2px solid %6;
            padding: 7px 15px;
        }
        QPushButton:disabled {
            background-color: #1c2630;
            color: #708399;
            border: 1px solid #3c4c5b;
        }
        QPushButton#goLiveButton {
            font-size: 14px;
        }
        QFrame#previewFrame {
            border: 1px solid #50667b;
            border-radius: 8px;
            background-color: #0e1822;
        }
        QLabel {
            color: %2;
        }
        QScrollBar:vertical {
            background-color: %3;
            width: 12px;
            border-radius: 6px;
        }
        QScrollBar::handle:vertical {
            background-color: #667d92;
            border-radius: 6px;
            min-height: 20px;
        }
        QScrollBar::handle:vertical:hover {
            background-color: #89a2ba;
        }
        QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical {
            height: 0px;
        }
        QScrollBar:horizontal {
            background-color: %3;
            height: 12px;
            border-radius: 6px;
        }
        QScrollBar::handle:horizontal {
            background-color: #667d92;
            border-radius: 6px;
            min-width: 20px;
        }
        QScrollBar::handle:horizontal:hover {
            background-color: #89a2ba;
        }
        QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal {
            width: 0px;
        }
        QMenu {
            background-color: %3;
            color: %2;
            border: 1px solid #50667b;
        }
        QMenu::item {
            padding: 4px 24px 4px 24px;
        }
        QMenu::item:selected {
            background-color: %4;
            color: %6;
        }
        QMenu::item:disabled {
            color: #667b8f;
        }
        QMenuBar {
            background-color: #0d151f;
        }
        QMenuBar::item {
            background-color: #0d151f;
            padding: 4px 10px;
        }
        QMenuBar::item:selected {
            background-color: #162634;
        }
        QToolTip {
            background-color: #142332;
            color: %2;
            border: 1px solid #6e879e;
            padding: 4px;
        }
    )").arg(
        COLOR_BG,
        COLOR_TEXT,
        COLOR_INPUT,
        COLOR_ACCENT,
        COLOR_ACCENT_HOVER,
        COLOR_ACCENT_TEXT);

    if (qApp) {
        qApp->setStyleSheet(styleSheet);
    } else {
        setStyleSheet(styleSheet);
    }
}

SendTab *MainWindow::createSendTabForSlot(int slot)
{
    SendTab::Dependencies deps;
    deps.slot = slot;
    deps.persistedSettingsEnabled = runtimeOptions_.persistedSettingsEnabled;
    deps.systemIntegrationsEnabled = runtimeOptions_.systemIntegrationsEnabled;
    deps.sources = isTestExecutable() ? nullptr : sources_.get();
    deps.supervisor = senderSupervisor_.get();
    deps.testCore = (slot == 0) ? testCore_ : nullptr;
    deps.destinationValidator = [this](int s, const QString &key) {
        return validateUniqueDestination(s, key);
    };

    auto *tab = new SendTab(deps, mainTabs_);
    connect(tab, &SendTab::stateChanged, this, [this](int) {
        updateSenderTabVisuals();
        updateSenderStatusStrip();
        updateActionStates();
        updateTrayLiveIndicator();
    });
    connect(tab, &SendTab::statusChanged, this, [this](int, const QString &, const QString &) {
        updateSenderStatusStrip();
    });
    connect(tab, &SendTab::shareLinkStateChanged, this, [this](int) { updateActionStates(); });
    connect(tab, &SendTab::titleContextChanged, this, [this](int) {
        updateSenderTabVisuals();
        updateSenderStatusStrip();
    });
    connect(tab, &SendTab::presetsChanged, this, [this, tab]() {
        if (tabSyncInProgress_) {
            return;
        }
        tabSyncInProgress_ = true;
        for (SendTab *other : senderTabs_) {
            if (other != nullptr && other != tab) {
                other->refreshPresetsFromStore();
            }
        }
        tabSyncInProgress_ = false;
        updateMinimumWindowWidth();
    });

    return tab;
}

void MainWindow::insertSendTabSorted(SendTab *tab, bool switchToNew)
{
    const QSignalBlocker blocker(mainTabs_);
    tabSyncInProgress_ = true;

    // Insert among sender tabs ordered by slot ascending, before "+ New sender" / Receive / Settings.
    int insertPos = 0;
    while (insertPos < senderTabs_.size() && senderTabs_[insertPos]->slot() < tab->slot()) {
        ++insertPos;
    }
    senderTabs_.insert(insertPos, tab);
    mainTabs_->insertTab(insertPos, tab, QStringLiteral("Send %1").arg(tab->slot() + 1));

    // Hide "+ New sender" once kMaxSenderTabs is reached.
    if (senderTabs_.size() >= kMaxSenderTabs) {
        const int plusIdx = mainTabs_->indexOf(newSenderPlaceholder_);
        if (plusIdx >= 0) {
            mainTabs_->removeTab(plusIdx);
        }
    }

    tabSyncInProgress_ = false;

    if (switchToNew) {
        mainTabs_->setCurrentWidget(tab);
        lastFocusedSendSlot_ = tab->slot();
    }

    updateSenderTabVisuals();
    updateSenderStatusStrip();
    updateGpuLoadWarningBanner();
    updateMinimumWindowWidth();
    updateActionStates();
    persistOpenSenderSlots();
}

int MainWindow::firstAvailableSenderSlot() const
{
    for (int slot = 0; slot < kMaxSenderTabs; ++slot) {
        if (sendTabForSlot(slot) == nullptr) {
            return slot;
        }
    }
    return -1;
}

SendTab *MainWindow::addSenderTab(int explicitSlot, bool switchToNew)
{
    if (senderTabs_.size() >= kMaxSenderTabs) {
        return nullptr;
    }
    const int slot = (explicitSlot >= 0 && explicitSlot < kMaxSenderTabs && !sendTabForSlot(explicitSlot))
                         ? explicitSlot
                         : firstAvailableSenderSlot();
    if (slot < 0) {
        return nullptr;
    }
    SendTab *tab = createSendTabForSlot(slot);
    insertSendTabSorted(tab, switchToNew);
    return tab;
}

bool MainWindow::closeSenderTab(int slot, bool promptIfLive)
{
    if (slot == 0 && senderTabs_.size() <= 1) {
        return false;
    }
    SendTab *target = sendTabForSlot(slot);
    if (target == nullptr || senderTabs_.size() <= 1) {
        return false;
    }
    // Slot 0 is the primary sender and never gets a close button; guard programmatic closes too.
    if (slot == 0) {
        return false;
    }

    if (promptIfLive && target->isLiveOrTransitioning()) {
        const auto reply = QMessageBox::question(
            this,
            QStringLiteral("Close Live Sender Tab?"),
            QStringLiteral("Send %1 is currently active. Stop its worker and close the tab? "
                           "Saved settings for this slot will be kept.")
                .arg(slot + 1),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No);
        if (reply != QMessageBox::Yes) {
            return false;
        }
    }

    if (!resettingSettings_) {
        target->savePersistedSettings();
    }
    if (senderSupervisor_) {
        senderSupervisor_->stop(slot);
    } else if (target->isLiveOrTransitioning()) {
        target->requestStop();
    }

    const int tabIdx = mainTabs_->indexOf(target);
    tabSyncInProgress_ = true;
    {
        const QSignalBlocker blocker(mainTabs_);
        if (tabIdx >= 0) {
            mainTabs_->removeTab(tabIdx);
        }
        senderTabs_.removeOne(target);
        if (senderTabs_.size() < kMaxSenderTabs && mainTabs_->indexOf(newSenderPlaceholder_) < 0) {
            const int receiveIdx = mainTabs_->indexOf(receiveTab_);
            if (receiveIdx >= 0) {
                mainTabs_->insertTab(receiveIdx, newSenderPlaceholder_, QStringLiteral("+ New sender"));
            }
        }
        if (lastFocusedSendSlot_ == slot && !senderTabs_.isEmpty()) {
            lastFocusedSendSlot_ = senderTabs_.first()->slot();
        }
    }
    tabSyncInProgress_ = false;
    target->deleteLater();

    if (mainTabs_->currentWidget() == nullptr || mainTabs_->currentWidget() == newSenderPlaceholder_) {
        if (!senderTabs_.isEmpty()) {
            mainTabs_->setCurrentWidget(senderTabs_.first());
        }
    }

    updateSenderTabVisuals();
    updateSenderStatusStrip();
    updateGpuLoadWarningBanner();
    updateMinimumWindowWidth();
    updateActionStates();
    updateTrayLiveIndicator();
    if (!resettingSettings_) {
        persistOpenSenderSlots();
    }
    return true;
}

SendTab *MainWindow::primarySendTab() const
{
    if (SendTab *zero = sendTabForSlot(0)) {
        return zero;
    }
    return senderTabs_.isEmpty() ? nullptr : senderTabs_.first();
}

SendTab *MainWindow::sendTabForSlot(int slot) const
{
    for (SendTab *tab : senderTabs_) {
        if (tab != nullptr && tab->slot() == slot) {
            return tab;
        }
    }
    return nullptr;
}

SendTab *MainWindow::activeOrLastSendTab() const
{
    if (mainTabs_) {
        if (auto *current = qobject_cast<SendTab *>(mainTabs_->currentWidget())) {
            return current;
        }
    }
    if (SendTab *last = sendTabForSlot(lastFocusedSendSlot_)) {
        return last;
    }
    return primarySendTab();
}

QString MainWindow::validateUniqueDestination(int slot, const QString &destinationKey) const
{
    if (destinationKey.isEmpty()) {
        return {};
    }
    for (SendTab *other : senderTabs_) {
        if (other == nullptr || other->slot() == slot) {
            continue;
        }
        if (!other->isLiveOrTransitioning()) {
            continue;
        }
        if (other->normalizedLiveDestinationKey() == destinationKey) {
            return QStringLiteral("Destination already live on Send %1.").arg(other->slot() + 1);
        }
    }
    return {};
}

void MainWindow::updateSenderTabVisuals()
{
    if (mainTabs_ == nullptr) {
        return;
    }
    QTabBar *bar = mainTabs_->tabBar();
    const bool singleTab = (senderTabs_.size() == 1);

    for (SendTab *tab : senderTabs_) {
        if (tab == nullptr) {
            continue;
        }
        const int idx = mainTabs_->indexOf(tab);
        if (idx < 0) {
            continue;
        }

        const int slot = tab->slot();
        const QString hint = tab->tabLabelHint();
        const QString statusClass = tab->currentStatusClass();
        QString prefix;
        if (tab->isLive()) {
            prefix = QStringLiteral("● ");
        } else if (tab->isRestarting() || statusClass == QStringLiteral("error")) {
            prefix = QStringLiteral("⚠ ");
        }

        QString text;
        if (singleTab && prefix.isEmpty() && hint.isEmpty()) {
            text = QStringLiteral("Send");
        } else if (hint.isEmpty()) {
            text = QStringLiteral("%1Send %2").arg(prefix).arg(slot + 1);
        } else {
            text = QStringLiteral("%1Send %2 · %3").arg(prefix).arg(slot + 1).arg(hint);
        }
        if (mainTabs_->tabText(idx) != text) {
            mainTabs_->setTabText(idx, text);
        }

        // Close button only on Send 2+ tabs (slot > 0).
        if (bar != nullptr) {
            if (slot > 0) {
                QWidget *existing = bar->tabButton(idx, QTabBar::LeftSide);
                if (existing == nullptr) {
                    auto *closeBtn = new QToolButton(bar);
                    closeBtn->setObjectName(QStringLiteral("closeSenderTab_%1").arg(slot));
                    closeBtn->setAccessibleName(QStringLiteral("Close Send %1").arg(slot + 1));
                    closeBtn->setText(QStringLiteral("×"));
                    closeBtn->setToolTip(QStringLiteral("Close Send %1").arg(slot + 1));
                    closeBtn->setAutoRaise(true);
                    closeBtn->setFixedSize(16, 16);
                    closeBtn->setCursor(Qt::PointingHandCursor);
                    closeBtn->setStyleSheet(QStringLiteral(
                        "QToolButton { background-color: transparent; border: none; color: #89a2ba; "
                        "font-weight: 700; padding: 0; }"
                        "QToolButton:hover { background-color: transparent; color: #ff4d5a; }"));
                    connect(closeBtn, &QToolButton::clicked, this,
                            [this, slot]() { closeSenderTab(slot, /*promptIfLive=*/true); });
                    bar->setTabButton(idx, QTabBar::LeftSide, closeBtn);
                }
            } else if (bar->tabButton(idx, QTabBar::LeftSide) != nullptr) {
                bar->setTabButton(idx, QTabBar::LeftSide, nullptr);
            }
        }
    }
}

void MainWindow::updateSenderStatusStrip()
{
    if (senderStatusLayout_ == nullptr || senderStatusStrip_ == nullptr) {
        return;
    }

    QVector<int> activeSlots;
    activeSlots.reserve(senderTabs_.size());
    for (SendTab *tab : senderTabs_) {
        if (tab != nullptr) {
            activeSlots.push_back(tab->slot());
        }
    }

    // Remove closed slots without calling setParent(nullptr), which would promote a live child
    // into a transient top-level stub window if QEvent::Show is still queued.
    for (auto it = senderStatusChips_.begin(); it != senderStatusChips_.end();) {
        if (!activeSlots.contains(it.key())) {
            QPushButton *chip = it.value();
            if (chip != nullptr) {
                senderStatusLayout_->removeWidget(chip);
                chip->hide();
                delete chip;
            }
            it = senderStatusChips_.erase(it);
        } else {
            ++it;
        }
    }

    // Keep a single trailing stretch spacer instead of deleting/recreating on every stats tick.
    const int lastIdx = senderStatusLayout_->count() - 1;
    for (int idx = lastIdx - 1; idx >= 0; --idx) {
        if (senderStatusLayout_->itemAt(idx)->spacerItem() != nullptr) {
            delete senderStatusLayout_->takeAt(idx);
        }
    }
    const bool hasTrailingSpacer =
        senderStatusLayout_->count() > 0 &&
        senderStatusLayout_->itemAt(senderStatusLayout_->count() - 1)->spacerItem() != nullptr;

    auto makeChipStyle = [](const QString &fg, const QString &border) {
        return QStringLiteral(
                   "QPushButton { background: #101b27; color: %1; border: 1px solid %2; "
                   "border-radius: 4px; padding: 3px 8px; font-size: 11px; }"
                   "QPushButton:hover:enabled { background: #162634; border-color: #eaf4ff; color: #eaf4ff; }")
            .arg(fg, border);
    };

    int layoutPos = 0;
    for (SendTab *tab : senderTabs_) {
        if (tab == nullptr) {
            continue;
        }
        const int slot = tab->slot();
        QPushButton *chip = senderStatusChips_.value(slot, nullptr);
        if (chip == nullptr) {
            chip = new QPushButton(senderStatusStrip_);
            chip->setObjectName(QStringLiteral("senderStatusChip_%1").arg(slot));
            chip->setFlat(true);
            chip->setCursor(Qt::PointingHandCursor);
            connect(chip, &QPushButton::clicked, this, [this, slot]() {
                if (SendTab *target = sendTabForSlot(slot)) {
                    if (mainTabs_) {
                        mainTabs_->setCurrentWidget(target);
                    }
                }
            });
            senderStatusChips_.insert(slot, chip);
            senderStatusLayout_->insertWidget(layoutPos, chip);
        } else if (senderStatusLayout_->indexOf(chip) != layoutPos) {
            senderStatusLayout_->removeWidget(chip);
            senderStatusLayout_->insertWidget(layoutPos, chip);
        }
        ++layoutPos;

        const QString summary = tab->oneLineStatusSummary();
        if (chip->text() != summary) {
            chip->setText(summary);
        }

        const QString cls = tab->currentStatusClass();
        const bool isLiveWarning = tab->isLive() && cls == QStringLiteral("connecting");
        const bool isLive = !isLiveWarning && (tab->isLive() || cls == QStringLiteral("live"));
        const bool isError = !tab->isLive() && cls == QStringLiteral("error");
        const QString border = isLiveWarning
                                   ? COLOR_YELLOW
                                   : (isLive ? COLOR_ACCENT : (isError ? COLOR_RED : QStringLiteral("#263443")));
        const QString fg = isLiveWarning
                               ? COLOR_YELLOW
                               : (isLive ? COLOR_ACCENT : (isError ? COLOR_RED : COLOR_TEXT_DIM));
        const QString style = makeChipStyle(fg, border);
        if (chip->styleSheet() != style) {
            chip->setStyleSheet(style);
        }
    }

    if (receiveStatusChip_ == nullptr) {
        receiveStatusChip_ = new QPushButton(senderStatusStrip_);
        receiveStatusChip_->setObjectName(QStringLiteral("receiveStatusChip"));
        receiveStatusChip_->setFlat(true);
        receiveStatusChip_->setCursor(Qt::PointingHandCursor);
        connect(receiveStatusChip_, &QPushButton::clicked, this, [this]() {
            if (mainTabs_ != nullptr && receiveTab_ != nullptr) {
                mainTabs_->setCurrentWidget(receiveTab_);
                receiveTab_->focusAttentionCard();
            }
        });
        senderStatusLayout_->insertWidget(layoutPos, receiveStatusChip_);
    } else if (senderStatusLayout_->indexOf(receiveStatusChip_) != layoutPos) {
        senderStatusLayout_->removeWidget(receiveStatusChip_);
        senderStatusLayout_->insertWidget(layoutPos, receiveStatusChip_);
    }
    ++layoutPos;

    const ReceiveStatusSummary rxSummary =
        receiveTab_ != nullptr ? receiveTab_->statusSummary() : ReceiveStatusSummary{};
    const QString rxText =
        rxSummary.text.isEmpty() ? QStringLiteral("Receive: Idle") : rxSummary.text;
    if (receiveStatusChip_->text() != rxText) {
        receiveStatusChip_->setText(rxText);
    }
    if (receiveStatusChip_->toolTip() != rxSummary.tooltip) {
        receiveStatusChip_->setToolTip(rxSummary.tooltip);
    }
    const bool rxFailed = rxSummary.failedCount > 0;
    const bool rxWarn = !rxFailed && (rxSummary.warningCount > 0 || rxSummary.connectingCount > 0);
    const bool rxLive = !rxFailed && !rxWarn && rxSummary.liveCount > 0;
    const QString rxBorder = rxFailed
                                 ? COLOR_RED
                                 : (rxWarn ? COLOR_YELLOW
                                           : (rxLive ? COLOR_ACCENT : QStringLiteral("#263443")));
    const QString rxFg = rxFailed
                             ? COLOR_RED
                             : (rxWarn ? COLOR_YELLOW : (rxLive ? COLOR_ACCENT : COLOR_TEXT_DIM));
    const QString rxStyle = makeChipStyle(rxFg, rxBorder);
    if (receiveStatusChip_->styleSheet() != rxStyle) {
        receiveStatusChip_->setStyleSheet(rxStyle);
    }

    if (!hasTrailingSpacer) {
        senderStatusLayout_->addStretch(1);
    }
}

void MainWindow::saveWindowGeometry() const
{
    if (!runtimeOptions_.persistedSettingsEnabled) {
        return;
    }
    presets::uiSettings().setValue(QStringLiteral("window/geometry"), saveGeometry());
}

void MainWindow::updateMinimumWindowWidth()
{
    int minWidth = 760;
    for (SendTab *tab : senderTabs_) {
        if (tab != nullptr) {
            minWidth = std::max(minWidth, tab->requiredContentWidth() + 16);
        }
    }
    int maxReasonableMinWidth = 1280;
    if (QScreen *scr = screen() ? screen() : QGuiApplication::primaryScreen()) {
        const int avail = scr->availableGeometry().width();
        if (avail > 0) {
            maxReasonableMinWidth = std::min(maxReasonableMinWidth, std::max(760, avail - 40));
        }
    }
    minWidth = std::min(minWidth, maxReasonableMinWidth);
    setMinimumSize(minWidth, 520);
    if (width() < minWidth) {
        resize(minWidth, height());
    }
}

void MainWindow::updateGpuLoadWarningBanner()
{
    if (gpuLoadWarningBanner_ != nullptr) {
        gpuLoadWarningBanner_->setVisible(senderTabs_.size() > kGpuWarningSenderThreshold);
    }
}

void MainWindow::updateActionStates()
{
    SendTab *active = activeOrLastSendTab();
    if (goLiveMenuAction_) {
        goLiveMenuAction_->setText(active ? active->goLiveActionLabel() : QStringLiteral("Go Live"));
        goLiveMenuAction_->setEnabled(active != nullptr && active->goLiveButtonEnabled());
    }
    if (goLiveAction_) {
        goLiveAction_->setText(active ? active->goLiveActionLabel() : QStringLiteral("Go Live"));
        goLiveAction_->setEnabled(active != nullptr && active->goLiveButtonEnabled());
    }

    const int liveCount = liveOrTransitioningSenderCount();
    const bool enableStopAll = (liveCount >= 2);
    if (stopAllSendersMenuAction_) {
        stopAllSendersMenuAction_->setEnabled(enableStopAll);
    }
    if (stopAllSendersTrayAction_) {
        stopAllSendersTrayAction_->setEnabled(enableStopAll);
    }

    const bool hasLink = active != nullptr && !active->isExternalOutput() &&
                           !active->candidateShareLink().isEmpty();
    if (copyShareLinkAction_) {
        copyShareLinkAction_->setEnabled(hasLink);
    }
    if (openShareLinkAction_) {
        openShareLinkAction_->setEnabled(hasLink);
    }
    if (copyShareLinkTrayAction_) {
        copyShareLinkTrayAction_->setEnabled(hasLink);
    }
    if (openShareLinkTrayAction_) {
        openShareLinkTrayAction_->setEnabled(hasLink);
    }
}

void MainWindow::updateTrayLiveIndicator()
{
    if (!trayIcon_) {
        return;
    }
    const int liveCount = liveOrTransitioningSenderCount();
    if (liveCount == lastTrayLiveCount_) {
        return;
    }
    lastTrayLiveCount_ = liveCount;
    const bool anyLive = (liveCount > 0);
    trayIcon_->setIcon(makeTrayLiveIcon(trayBaseIcon_, anyLive));
    if (liveCount > 1) {
        trayIcon_->setToolTip(QStringLiteral("%1 - %2 LIVE").arg(APP_BRAND).arg(liveCount));
    } else if (liveCount == 1) {
        trayIcon_->setToolTip(APP_TRAY_LIVE);
    } else {
        trayIcon_->setToolTip(APP_TRAY_IDLE);
    }
}

void MainWindow::persistOpenSenderSlots() const
{
    if (!runtimeOptions_.persistedSettingsEnabled) {
        return;
    }
    QStringList openSlotStrings;
    for (SendTab *tab : senderTabs_) {
        if (tab != nullptr) {
            openSlotStrings.append(QString::number(tab->slot()));
        }
    }
    presets::uiSettings().setValue(openSlotsSettingsKey(), openSlotStrings);
}

QVector<int> MainWindow::loadPersistedOpenSenderSlots() const
{
    QVector<int> result;
    if (!runtimeOptions_.persistedSettingsEnabled) {
        result.push_back(0);
        return result;
    }
    const QStringList raw = presets::uiSettings().value(openSlotsSettingsKey()).toStringList();
    for (const QString &item : raw) {
        bool ok = false;
        const int slot = item.toInt(&ok);
        if (ok && slot >= 0 && slot < kMaxSenderTabs && !result.contains(slot)) {
            result.push_back(slot);
        }
    }
    if (result.isEmpty()) {
        result.push_back(0);
    }
    if (!result.contains(0)) {
        result.prepend(0);
    }
    return result;
}

bool MainWindow::anySenderLiveOrTransitioning() const
{
    for (SendTab *tab : senderTabs_) {
        if (tab != nullptr && tab->isLiveOrTransitioning()) {
            return true;
        }
    }
    return false;
}

int MainWindow::liveOrTransitioningSenderCount() const
{
    int count = 0;
    for (SendTab *tab : senderTabs_) {
        if (tab != nullptr && tab->isLiveOrTransitioning()) {
            ++count;
        }
    }
    return count;
}

void MainWindow::onSenderSlotStateChanged(int slot,
                                          versus::sender::SenderSlotState state,
                                          const QString &detail)
{
    if (SendTab *tab = sendTabForSlot(slot)) {
        tab->syncWithSupervisorState(state, detail);
    }
    if (recordDiagnosticsJson_ && diagnosticsTimer_) {
        if (anySenderLiveOrTransitioning() && !diagnosticsTimer_->isActive()) {
            diagnosticsTimer_->start();
        } else if (!anySenderLiveOrTransitioning() && diagnosticsTimer_->isActive()) {
            diagnosticsTimer_->stop();
        }
    }
    updateSenderTabVisuals();
    updateSenderStatusStrip();
    updateActionStates();
    updateTrayLiveIndicator();
}

void MainWindow::onSenderSlotStatsUpdated(int slot, const versus::sender::SenderWorkerStats &stats)
{
    if (SendTab *tab = sendTabForSlot(slot)) {
        tab->applySupervisorStats(stats);
    }
}

void MainWindow::onSenderSlotRuntimeEvent(int slot, const QString &message, bool fatal)
{
    if (SendTab *tab = sendTabForSlot(slot)) {
        tab->handleSupervisorRuntimeEvent(message, fatal);
    }
}

QByteArray MainWindow::buildCombinedDiagnosticsJson() const
{
    QJsonObject root;
    if (testCore_ != nullptr) {
        root = QJsonDocument::fromJson(QByteArray::fromStdString(testCore_->buildDiagnosticsJson()))
                   .object();
    } else if (senderSupervisor_) {
        const QByteArray primaryWorkerJson = senderSupervisor_->lastDiagnosticsJson(0);
        if (!primaryWorkerJson.isEmpty()) {
            const QJsonDocument parsed = QJsonDocument::fromJson(primaryWorkerJson);
            if (parsed.isObject()) {
                root = parsed.object();
            }
        }
    }

    if (root.isEmpty()) {
        if (SendTab *primary = primarySendTab()) {
            root = primary->fallbackDiagnosticsSnapshot();
        }
    }
    if (!root.contains(QStringLiteral("schema"))) {
        root.insert(QStringLiteral("schema"), QStringLiteral("spout-put-diagnostics-v1"));
    }
    root.insert(QStringLiteral("generated_steady_ms"), static_cast<qint64>(steadyNowMs()));

    // Additive senders[] array covering all open sender slots.
    QHash<int, QJsonObject> workerEntries;
    if (senderSupervisor_) {
        const nlohmann::json supervisorArray = senderSupervisor_->senderDiagnostics();
        if (supervisorArray.is_array()) {
            const QByteArray raw = QByteArray::fromStdString(supervisorArray.dump());
            const QJsonArray arr = QJsonDocument::fromJson(raw).array();
            for (const QJsonValue &val : arr) {
                const QJsonObject obj = val.toObject();
                workerEntries.insert(obj.value(QStringLiteral("slot")).toInt(-1), obj);
            }
        }
    }

    QJsonArray senders;
    for (SendTab *tab : senderTabs_) {
        if (tab == nullptr) {
            continue;
        }
        const int slot = tab->slot();
        if (workerEntries.contains(slot)) {
            senders.append(workerEntries.value(slot));
        } else {
            senders.append(tab->fallbackDiagnosticsSnapshot());
        }
    }
    root.insert(QStringLiteral("senders"), senders);

    // Hardware + Receive card diagnostics.
    const nlohmann::json hwJson = versus::receiver::hardwareReport();
    root.insert(QStringLiteral("hardware"),
                QJsonDocument::fromJson(QByteArray::fromStdString(hwJson.dump())).object());

    if (receiveTab_ != nullptr && receiveTab_->supervisor() != nullptr) {
        const nlohmann::json recvArr = receiveTab_->supervisor()->receiveDiagnostics();
        root.insert(QStringLiteral("receive"),
                    QJsonDocument::fromJson(QByteArray::fromStdString(recvArr.dump())).array());
    } else if (!root.contains(QStringLiteral("receive"))) {
        root.insert(QStringLiteral("receive"), QJsonArray{});
    }

    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

void MainWindow::refreshPeerTransportsAll()
{
    if (senderSupervisor_) {
        senderSupervisor_->refreshPeerTransportsAll();
    }
    if (testCore_ != nullptr) {
        testCore_->refreshPeerTransportsForLocalControl();
    }
}

void MainWindow::initializeCodecCompatibility()
{
    bool cacheValid = false;
    QString cachedFingerprint;

    if (runtimeOptions_.persistedSettingsEnabled) {
        QSettings settings = presets::uiSettings();
        cachedFingerprint =
            settings.value(QStringLiteral("diagnostics/codecCompatibilityFingerprint")).toString();
        const QString jsonText =
            settings.value(QStringLiteral("diagnostics/codecCompatibilityJson")).toString();
        if (!jsonText.isEmpty()) {
            if (const auto decoded = diag::decodeCodecCompatibilityReportJson(jsonText.toStdString())) {
                cacheValid = true;
                applyCodecCompatibilityReport(*decoded, /*persistResult=*/false);
            }
        }
    }

    if (!runtimeOptions_.systemIntegrationsEnabled || isTestExecutable()) {
        return;
    }

    const QString currentFingerprint = QString::fromStdString(diag::currentHardwareCodecFingerprint());
    if (!cacheValid || cachedFingerprint != currentFingerprint) {
        runCodecCompatibilityCheck();
    }
}

void MainWindow::runCodecCompatibilityCheck()
{
    if (codecProbeProcess_ != nullptr && codecProbeProcess_->state() != QProcess::NotRunning) {
        return;
    }
    if (codecProbeProcess_ == nullptr) {
        codecProbeProcess_ = new QProcess(this);
        codecProbeProcess_->setProcessChannelMode(QProcess::SeparateChannels);
#ifdef _WIN32
        codecProbeProcess_->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
            args->flags |= CREATE_NO_WINDOW;
        });
#endif
        connect(codecProbeProcess_, &QProcess::finished, this,
                [this](int exitCode, QProcess::ExitStatus exitStatus) {
                    codecProbeStdoutBuffer_.append(codecProbeProcess_->readAllStandardOutput());
                    const QString raw = QString::fromUtf8(codecProbeStdoutBuffer_).trimmed();
                    codecProbeStdoutBuffer_.clear();

                    std::optional<diag::CodecCompatibilityReport> report;
                    std::string parseError;
                    if (!raw.isEmpty()) {
                        report = diag::decodeCodecCompatibilityReportJson(raw.toStdString(),
                                                                          &parseError);
                    }
                    if (!report.has_value()) {
                        diag::CodecCompatibilityReport failed;
                        failed.error = parseError.empty()
                                           ? QStringLiteral("codec probe failed (exit %1)")
                                                 .arg(exitCode)
                                                 .toStdString()
                                           : parseError;
                        if (exitStatus == QProcess::CrashExit) {
                            failed.error = "codec probe worker crashed";
                        }
                        applyCodecCompatibilityReport(failed, /*persistResult=*/false);
                        return;
                    }
                    applyCodecCompatibilityReport(*report, /*persistResult=*/true);
                });
        connect(codecProbeProcess_, &QProcess::errorOccurred, this,
                [this](QProcess::ProcessError err) {
                    if (err != QProcess::FailedToStart) {
                        return;
                    }
                    diag::CodecCompatibilityReport failed;
                    failed.error = "failed to start codec compatibility worker";
                    applyCodecCompatibilityReport(failed, /*persistResult=*/false);
                });
    }

    if (settingsTab_) {
        settingsTab_->setCodecProbeRunning(true);
    }
    codecProbeStdoutBuffer_.clear();
    codecProbeProcess_->setProgram(QCoreApplication::applicationFilePath());
    codecProbeProcess_->setArguments({QStringLiteral("--codec-probe")});
    codecProbeProcess_->start();
}

void MainWindow::applyCodecCompatibilityReport(const diag::CodecCompatibilityReport &report,
                                               bool persistResult)
{
    codecCompatReport_ = report;
    if (settingsTab_) {
        settingsTab_->applyCodecCompatibilityReport(report);
    }
    if (receiveTab_) {
        receiveTab_->setAllowedVideoCodecs(report.allowedDecodeCodecs());
    }
    if (persistResult && runtimeOptions_.persistedSettingsEnabled && report.error.empty()) {
        QSettings settings = presets::uiSettings();
        settings.setValue(QStringLiteral("diagnostics/codecCompatibilityFingerprint"),
                          QString::fromStdString(report.fingerprint));
        settings.setValue(QStringLiteral("diagnostics/codecCompatibilityJson"),
                          QString::fromStdString(diag::encodeCodecCompatibilityReportJson(report)));
    }
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    saveWindowGeometry();
    saveReceiveSettings();
    saveSceneSetupSettings();
    for (SendTab *tab : senderTabs_) {
        if (tab) {
            tab->savePersistedSettings();
        }
    }

    if (allowWindowClose_) {
        stopAllSenders();
        stopReceiveWorkers();
        QMainWindow::closeEvent(event);
        return;
    }

    if (minimizeToTrayOnClose_ && runtimeOptions_.systemIntegrationsEnabled) {
        if (!forceTrayUnavailableForTesting_ && !trayIcon_ &&
            QSystemTrayIcon::isSystemTrayAvailable()) {
            setupTrayIcon();
        }
        if (!forceTrayUnavailableForTesting_ && trayIcon_ && !trayIcon_->isVisible()) {
            trayIcon_->show();
        }
        if (!forceTrayUnavailableForTesting_ && trayIcon_ && trayIcon_->isVisible()) {
            hide();
            if (showHideAction_) {
                showHideAction_->setText(QStringLiteral("Show"));
            }
            event->ignore();
            return;
        }

        // Refuse to close when the requested minimise cannot be honoured: closing here would stop
        // live send/receive workers and exit while the user expected the streams to keep running.
        spdlog::warn("[UI] Close-to-tray requested but the tray icon is unavailable; keeping window open");
        event->ignore();
        showNormal();
        raise();
        activateWindow();
        QMessageBox *notice = findChild<QMessageBox *>(QStringLiteral("trayUnavailableNotice"));
        if (notice == nullptr) {
            notice = new QMessageBox(
                QMessageBox::Warning,
                QStringLiteral("System Tray Unavailable"),
                QStringLiteral("Minimize to tray is unavailable, so Spout Put will stay open. "
                               "Use File > Quit to exit."),
                QMessageBox::Ok,
                this);
            notice->setObjectName(QStringLiteral("trayUnavailableNotice"));
            notice->setAttribute(Qt::WA_DeleteOnClose);
            notice->setModal(false);
        }
        notice->show();
        notice->raise();
        return;
    }

    stopAllSenders();
    stopReceiveWorkers();
    QMainWindow::closeEvent(event);
}

// ---------------------------------------------------------------------------
// Forwarding helpers for MainWindowTestAccess compatibility on slot 0
// ---------------------------------------------------------------------------

versus::video::EncoderConfig MainWindow::buildEncoderConfigFromUi(
    int width, int height, int fps, int bitrate) const
{
    if (SendTab *tab = primarySendTab()) {
        return tab->buildEncoderConfigFromUi(width, height, fps, bitrate);
    }
    return {};
}

versus::app::StartOptions MainWindow::buildStartOptionsFromUi() const
{
    if (SendTab *tab = primarySendTab()) {
        return tab->buildStartOptionsFromUi();
    }
    return {};
}

void MainWindow::setConfigControlsEnabled(bool enabled)
{
    if (SendTab *tab = primarySendTab()) {
        tab->setConfigControlsEnabled(enabled);
    }
}

void MainWindow::syncCodecUiState()
{
    if (SendTab *tab = primarySendTab()) {
        tab->syncCodecUiState();
    }
}

void MainWindow::applyQualityPreset(int presetSlot)
{
    if (SendTab *tab = primarySendTab()) {
        tab->applyQualityPreset(presetSlot);
    }
}

void MainWindow::applyConnectionPreset(int presetSlot)
{
    if (SendTab *tab = primarySendTab()) {
        tab->applyConnectionPreset(presetSlot);
    }
}

void MainWindow::saveConnectionPresetAs(int presetSlot, const QString &name)
{
    if (SendTab *tab = primarySendTab()) {
        tab->saveConnectionPresetAs(presetSlot, name);
    }
}

void MainWindow::saveQualityPresetAs(int presetSlot, const QString &name)
{
    if (SendTab *tab = primarySendTab()) {
        tab->saveQualityPresetAs(presetSlot, name);
    }
}

void MainWindow::resetQualityToPreset()
{
    if (SendTab *tab = primarySendTab()) {
        tab->resetQualityToPreset();
    }
}

void MainWindow::removeEmptyTrailingSlots()
{
    if (SendTab *tab = primarySendTab()) {
        tab->removeEmptyTrailingSlots();
    }
}

void MainWindow::applyQualityToUi(const presets::QualitySettings &quality)
{
    if (SendTab *tab = primarySendTab()) {
        tab->applyQualityToUi(quality);
    }
}

void MainWindow::updateShareLinkState()
{
    if (SendTab *tab = primarySendTab()) {
        tab->updateShareLinkState();
    }
}

void MainWindow::updateOperatorHealthUi(const versus::app::ConnectionHealth &health)
{
    if (SendTab *tab = primarySendTab()) {
        tab->updateOperatorHealthUi(health);
    }
}

void MainWindow::applyLiveBitrate(int kbps)
{
    if (SendTab *tab = primarySendTab()) {
        tab->applyLiveBitrate(kbps);
    }
}

void MainWindow::refreshMuteButtons()
{
    if (SendTab *tab = primarySendTab()) {
        tab->refreshMuteButtons();
    }
}

void MainWindow::refreshLiveTweaks()
{
    if (SendTab *tab = primarySendTab()) {
        tab->refreshLiveTweaks();
    }
}

int MainWindow::selectedBitrateKbps() const
{
    if (SendTab *tab = primarySendTab()) {
        return tab->selectedBitrateKbps();
    }
    return 0;
}

int MainWindow::chooseSaveSlot(presets::StoreKind kind)
{
    if (SendTab *tab = primarySendTab()) {
        return tab->chooseSaveSlot(kind);
    }
    return 0;
}

}  // namespace versus::ui

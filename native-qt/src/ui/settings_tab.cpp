#include "versus/ui/settings_tab.h"

#include <QCheckBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMetaObject>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QThread>
#include <QUrl>
#include <QVBoxLayout>

namespace versus::ui {

namespace {

constexpr const char *kStatusOkStyle = "color: #00c2ff;";
constexpr const char *kStatusErrStyle = "color: #ff4d5a;";
constexpr const char *kStatusDimStyle = "color: #89a2ba;";
constexpr const char *kWarningNoteStyle = "color: #f0b84d; font-size: 12px;";

}  // namespace

SettingsTab::SettingsTab(QWidget *parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("settingsPage"));

    auto *outerLayout = new QVBoxLayout(this);
    outerLayout->setContentsMargins(0, 0, 0, 0);

    auto *scrollArea = new QScrollArea(this);
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::NoFrame);

    auto *content = new QWidget(scrollArea);
    auto *layout = new QVBoxLayout(content);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->setSpacing(12);

    // --------------------------------------------------------- Shared Scene Setup settings --
    auto *sceneGroup = new QGroupBox(QStringLiteral("Automatic Scene Setup"), content);
    sceneGroup->setObjectName(QStringLiteral("sceneSetupGroup"));
    auto *sceneLayout = new QVBoxLayout(sceneGroup);
    sceneLayout->setSpacing(8);

    safetyNoticeLabel_ = new QLabel(
        QStringLiteral(
            "Spout Put cannot delete scenes or sources in OBS Studio or Streamlabs Desktop. "
            "It only creates or updates its own Spout sources inside the scene below, never "
            "switches your active scene, and never moves sources you have already positioned."),
        sceneGroup);
    safetyNoticeLabel_->setObjectName(QStringLiteral("sceneSetupSafetyNotice"));
    safetyNoticeLabel_->setWordWrap(true);
    safetyNoticeLabel_->setStyleSheet(QString::fromLatin1(kWarningNoteStyle));
    sceneLayout->addWidget(safetyNoticeLabel_);

    auto *sceneForm = new QFormLayout();
    sceneForm->setSpacing(8);
    sceneNameEdit_ = new QLineEdit(QStringLiteral("Spout Put Receiver"), sceneGroup);
    sceneNameEdit_->setObjectName(QStringLiteral("sceneSetupSceneName"));
    sceneNameEdit_->setPlaceholderText(QStringLiteral("Spout Put Receiver"));
    sceneForm->addRow(QStringLiteral("Dedicated scene name"), sceneNameEdit_);

    sourcePrefixEdit_ = new QLineEdit(QStringLiteral("Spout Put Receiver"), sceneGroup);
    sourcePrefixEdit_->setObjectName(QStringLiteral("sceneSetupSourcePrefix"));
    sourcePrefixEdit_->setPlaceholderText(QStringLiteral("Spout Put Receiver"));
    sourcePrefixEdit_->setToolTip(
        QStringLiteral("Sources are numbered stably by receive card slot (e.g. 'Spout Put Receiver 1')."));
    sceneForm->addRow(QStringLiteral("Source name prefix"), sourcePrefixEdit_);
    sceneLayout->addLayout(sceneForm);
    layout->addWidget(sceneGroup);

    // ------------------------------------------------------------------ OBS Studio card --
    obsCard_ = new QGroupBox(QStringLiteral("OBS Studio (WebSocket)"), content);
    obsCard_->setObjectName(QStringLiteral("obsSettingsCard"));
    auto *obsLayout = new QVBoxLayout(obsCard_);
    obsLayout->setSpacing(8);

    obsEnableCheck_ = new QCheckBox(QStringLiteral("Enable OBS Studio scene setup"), obsCard_);
    obsEnableCheck_->setObjectName(QStringLiteral("obsEnableCheck"));
    obsEnableCheck_->setChecked(false);
    obsLayout->addWidget(obsEnableCheck_);

    obsFieldsHost_ = new QWidget(obsCard_);
    obsFieldsHost_->setObjectName(QStringLiteral("obsFieldsHost"));
    auto *obsFieldsLayout = new QVBoxLayout(obsFieldsHost_);
    obsFieldsLayout->setContentsMargins(16, 4, 0, 0);
    obsFieldsLayout->setSpacing(8);

    obsAutoConfigCheck_ = new QCheckBox(
        QStringLiteral("Auto-read port & password from OBS WebSocket config (%APPDATA%)"),
        obsFieldsHost_);
    obsAutoConfigCheck_->setObjectName(QStringLiteral("obsAutoConfigCheck"));
    obsAutoConfigCheck_->setChecked(true);
    obsFieldsLayout->addWidget(obsAutoConfigCheck_);

    obsManualHost_ = new QWidget(obsFieldsHost_);
    obsManualHost_->setObjectName(QStringLiteral("obsManualHost"));
    auto *obsForm = new QFormLayout(obsManualHost_);
    obsForm->setContentsMargins(0, 0, 0, 0);
    obsForm->setSpacing(6);

    obsHostEdit_ = new QLineEdit(QStringLiteral("127.0.0.1"), obsManualHost_);
    obsHostEdit_->setObjectName(QStringLiteral("obsHostEdit"));
    obsForm->addRow(QStringLiteral("Host"), obsHostEdit_);

    obsPortSpin_ = new QSpinBox(obsManualHost_);
    obsPortSpin_->setObjectName(QStringLiteral("obsPortSpin"));
    obsPortSpin_->setRange(1, 65535);
    obsPortSpin_->setValue(4455);
    obsForm->addRow(QStringLiteral("Port"), obsPortSpin_);

    obsPasswordEdit_ = new QLineEdit(obsManualHost_);
    obsPasswordEdit_->setObjectName(QStringLiteral("obsPasswordEdit"));
    obsPasswordEdit_->setEchoMode(QLineEdit::Password);
    obsPasswordEdit_->setPlaceholderText(QStringLiteral("Leave empty if OBS auth is disabled"));
    obsForm->addRow(QStringLiteral("Password"), obsPasswordEdit_);
    obsFieldsLayout->addWidget(obsManualHost_);

    auto *obsTestRow = new QHBoxLayout();
    obsTestButton_ = new QPushButton(QStringLiteral("Test OBS Connection"), obsFieldsHost_);
    obsTestButton_->setObjectName(QStringLiteral("obsTestButton"));
    obsTestStatus_ = new QLabel(obsFieldsHost_);
    obsTestStatus_->setObjectName(QStringLiteral("obsTestStatus"));
    obsTestStatus_->setWordWrap(true);
    obsTestRow->addWidget(obsTestButton_);
    obsTestRow->addWidget(obsTestStatus_, 1);
    obsFieldsLayout->addLayout(obsTestRow);

    obsLayout->addWidget(obsFieldsHost_);
    layout->addWidget(obsCard_);

    // ------------------------------------------------------------ Streamlabs Desktop card --
    streamlabsCard_ = new QGroupBox(QStringLiteral("Streamlabs Desktop (Local Control API)"), content);
    streamlabsCard_->setObjectName(QStringLiteral("streamlabsSettingsCard"));
    auto *slLayout = new QVBoxLayout(streamlabsCard_);
    slLayout->setSpacing(8);

    streamlabsEnableCheck_ =
        new QCheckBox(QStringLiteral("Enable Streamlabs Desktop scene setup"), streamlabsCard_);
    streamlabsEnableCheck_->setObjectName(QStringLiteral("streamlabsEnableCheck"));
    streamlabsEnableCheck_->setChecked(false);
    slLayout->addWidget(streamlabsEnableCheck_);

    streamlabsFieldsHost_ = new QWidget(streamlabsCard_);
    streamlabsFieldsHost_->setObjectName(QStringLiteral("streamlabsFieldsHost"));
    auto *slFieldsLayout = new QVBoxLayout(streamlabsFieldsHost_);
    slFieldsLayout->setContentsMargins(16, 4, 0, 0);
    slFieldsLayout->setSpacing(8);

    auto *slNote = new QLabel(
        QStringLiteral(
            "In Streamlabs Desktop, open Settings -> Mobile -> Third Party Connections, turn on "
            "\"Allow third party connections\", and copy the API token here. Note: Streamlabs "
            "listens on 0.0.0.0:59650 (LAN-accessible) when enabled."),
        streamlabsFieldsHost_);
    slNote->setWordWrap(true);
    slNote->setStyleSheet(QString::fromLatin1(kStatusDimStyle));
    slFieldsLayout->addWidget(slNote);

    auto *slForm = new QFormLayout();
    slForm->setContentsMargins(0, 0, 0, 0);
    slForm->setSpacing(6);

    streamlabsHostEdit_ = new QLineEdit(QStringLiteral("127.0.0.1"), streamlabsFieldsHost_);
    streamlabsHostEdit_->setObjectName(QStringLiteral("streamlabsHostEdit"));
    slForm->addRow(QStringLiteral("Host"), streamlabsHostEdit_);

    streamlabsPortSpin_ = new QSpinBox(streamlabsFieldsHost_);
    streamlabsPortSpin_->setObjectName(QStringLiteral("streamlabsPortSpin"));
    streamlabsPortSpin_->setRange(1, 65535);
    streamlabsPortSpin_->setValue(59650);
    slForm->addRow(QStringLiteral("Port"), streamlabsPortSpin_);

    streamlabsTokenEdit_ = new QLineEdit(streamlabsFieldsHost_);
    streamlabsTokenEdit_->setObjectName(QStringLiteral("streamlabsTokenEdit"));
    streamlabsTokenEdit_->setEchoMode(QLineEdit::Password);
    streamlabsTokenEdit_->setPlaceholderText(QStringLiteral("API token (encrypted at rest)"));
    slForm->addRow(QStringLiteral("API Token"), streamlabsTokenEdit_);
    slFieldsLayout->addLayout(slForm);

    auto *slTestRow = new QHBoxLayout();
    streamlabsTestButton_ =
        new QPushButton(QStringLiteral("Test Streamlabs Connection"), streamlabsFieldsHost_);
    streamlabsTestButton_->setObjectName(QStringLiteral("streamlabsTestButton"));
    streamlabsTestStatus_ = new QLabel(streamlabsFieldsHost_);
    streamlabsTestStatus_->setObjectName(QStringLiteral("streamlabsTestStatus"));
    streamlabsTestStatus_->setWordWrap(true);
    slTestRow->addWidget(streamlabsTestButton_);
    slTestRow->addWidget(streamlabsTestStatus_, 1);
    slFieldsLayout->addLayout(slTestRow);

    slLayout->addWidget(streamlabsFieldsHost_);
    layout->addWidget(streamlabsCard_);

    // --------------------------------------------------- Low-trust Manual Lua Script card --
    luaCard_ = new QGroupBox(QStringLiteral("Manual OBS Lua Script (No Network Access)"), content);
    luaCard_->setObjectName(QStringLiteral("luaScriptCard"));
    auto *luaLayout = new QVBoxLayout(luaCard_);
    luaLayout->setSpacing(8);

    auto *luaDesc = new QLabel(
        QStringLiteral(
            "Prefer not to let Spout Put connect to OBS over WebSocket? Leave both options above "
            "off and use the bundled static Lua script inside OBS:\n"
            "1. In OBS, open Tools -> Scripts -> \"+\" and select setup-receiver-spout.lua.\n"
            "2. Click \"Copy Spout Sender Names\" below (or on the Receive tab) and paste them "
            "into the script's sender list.\n"
            "3. Press \"Create / update Spout sources\" inside OBS."),
        luaCard_);
    luaDesc->setWordWrap(true);
    luaDesc->setStyleSheet(QString::fromLatin1(kStatusDimStyle));
    luaLayout->addWidget(luaDesc);

    auto *luaButtonRow = new QHBoxLayout();
    luaCopyNamesButton_ = new QPushButton(QStringLiteral("Copy Spout Sender Names"), luaCard_);
    luaCopyNamesButton_->setObjectName(QStringLiteral("luaCopyNamesButton"));
    luaOpenFolderButton_ = new QPushButton(QStringLiteral("Open Script Folder"), luaCard_);
    luaOpenFolderButton_->setObjectName(QStringLiteral("luaOpenFolderButton"));
    luaFeedbackLabel_ = new QLabel(luaCard_);
    luaFeedbackLabel_->setObjectName(QStringLiteral("luaFeedbackLabel"));
    luaFeedbackLabel_->setWordWrap(true);
    luaButtonRow->addWidget(luaCopyNamesButton_);
    luaButtonRow->addWidget(luaOpenFolderButton_);
    luaButtonRow->addWidget(luaFeedbackLabel_, 1);
    luaLayout->addLayout(luaButtonRow);

    layout->addWidget(luaCard_);
    layout->addStretch(1);

    scrollArea->setWidget(content);
    outerLayout->addWidget(scrollArea);

    // ------------------------------------------------------------------------ Connections --
    connect(obsEnableCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (checked && streamlabsEnableCheck_->isChecked()) {
            const QSignalBlocker blocker(streamlabsEnableCheck_);
            streamlabsEnableCheck_->setChecked(false);
        }
        syncCardEnabledStates();
        emitConfigChanged();
    });

    connect(streamlabsEnableCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (checked && obsEnableCheck_->isChecked()) {
            const QSignalBlocker blocker(obsEnableCheck_);
            obsEnableCheck_->setChecked(false);
        }
        syncCardEnabledStates();
        emitConfigChanged();
    });

    connect(obsAutoConfigCheck_, &QCheckBox::toggled, this, [this](bool) {
        syncCardEnabledStates();
        emitConfigChanged();
    });

    for (QLineEdit *edit : {sceneNameEdit_, sourcePrefixEdit_, obsHostEdit_, obsPasswordEdit_,
                            streamlabsHostEdit_, streamlabsTokenEdit_}) {
        connect(edit, &QLineEdit::textEdited, this, [this]() { emitConfigChanged(); });
    }
    for (QSpinBox *spin : {obsPortSpin_, streamlabsPortSpin_}) {
        connect(spin, QOverload<int>::of(&QSpinBox::valueChanged), this,
                [this]() { emitConfigChanged(); });
    }

    connect(obsTestButton_, &QPushButton::clicked, this,
            [this]() { runConnectionTest(receiver::SceneSetupBackend::Obs); });
    connect(streamlabsTestButton_, &QPushButton::clicked, this,
            [this]() { runConnectionTest(receiver::SceneSetupBackend::Streamlabs); });
    connect(luaCopyNamesButton_, &QPushButton::clicked, this,
            [this]() { emit copyLuaNamesRequested(); });
    connect(luaOpenFolderButton_, &QPushButton::clicked, this,
            [this]() { openLuaScriptFolder(); });

    syncCardEnabledStates();
}

receiver::SceneSetupConfig SettingsTab::config() const
{
    receiver::SceneSetupConfig cfg;
    if (obsEnableCheck_->isChecked()) {
        cfg.backend = receiver::SceneSetupBackend::Obs;
    } else if (streamlabsEnableCheck_->isChecked()) {
        cfg.backend = receiver::SceneSetupBackend::Streamlabs;
    } else {
        cfg.backend = receiver::SceneSetupBackend::None;
    }

    cfg.sceneName = sceneNameEdit_->text().trimmed().toStdString();
    if (cfg.sceneName.empty()) {
        cfg.sceneName = "Spout Put Receiver";
    }
    cfg.sourcePrefix = sourcePrefixEdit_->text().trimmed().toStdString();
    if (cfg.sourcePrefix.empty()) {
        cfg.sourcePrefix = "Spout Put Receiver";
    }

    cfg.obs.autoReadConfig = obsAutoConfigCheck_->isChecked();
    cfg.obs.host = obsHostEdit_->text().trimmed().toStdString();
    cfg.obs.port = obsPortSpin_->value();
    cfg.obs.password = obsPasswordEdit_->text().toStdString();

    cfg.streamlabs.host = streamlabsHostEdit_->text().trimmed().toStdString();
    cfg.streamlabs.port = streamlabsPortSpin_->value();
    cfg.streamlabs.token = streamlabsTokenEdit_->text().toStdString();
    return cfg;
}

void SettingsTab::applyConfig(const receiver::SceneSetupConfig &cfg)
{
    const QSignalBlocker bScene(sceneNameEdit_);
    const QSignalBlocker bPrefix(sourcePrefixEdit_);
    const QSignalBlocker bObsEn(obsEnableCheck_);
    const QSignalBlocker bObsAuto(obsAutoConfigCheck_);
    const QSignalBlocker bObsHost(obsHostEdit_);
    const QSignalBlocker bObsPort(obsPortSpin_);
    const QSignalBlocker bObsPass(obsPasswordEdit_);
    const QSignalBlocker bSlEn(streamlabsEnableCheck_);
    const QSignalBlocker bSlHost(streamlabsHostEdit_);
    const QSignalBlocker bSlPort(streamlabsPortSpin_);
    const QSignalBlocker bSlToken(streamlabsTokenEdit_);

    sceneNameEdit_->setText(QString::fromStdString(cfg.sceneName));
    sourcePrefixEdit_->setText(QString::fromStdString(cfg.sourcePrefix));

    obsEnableCheck_->setChecked(cfg.backend == receiver::SceneSetupBackend::Obs);
    obsAutoConfigCheck_->setChecked(cfg.obs.autoReadConfig);
    obsHostEdit_->setText(QString::fromStdString(cfg.obs.host));
    obsPortSpin_->setValue(cfg.obs.port);
    obsPasswordEdit_->setText(QString::fromStdString(cfg.obs.password));

    streamlabsEnableCheck_->setChecked(cfg.backend == receiver::SceneSetupBackend::Streamlabs);
    streamlabsHostEdit_->setText(QString::fromStdString(cfg.streamlabs.host));
    streamlabsPortSpin_->setValue(cfg.streamlabs.port);
    streamlabsTokenEdit_->setText(QString::fromStdString(cfg.streamlabs.token));

    syncCardEnabledStates();
}

void SettingsTab::showLuaCopyFeedback(const QString &message)
{
    luaFeedbackLabel_->setStyleSheet(QString::fromLatin1(kStatusOkStyle));
    luaFeedbackLabel_->setText(message);
}

QString SettingsTab::resolveLuaScriptPath()
{
    const QDir appDir(QCoreApplication::applicationDirPath());
    const QStringList candidates = {
        appDir.filePath(QStringLiteral("obs-scripts/setup-receiver-spout.lua")),
        appDir.filePath(QStringLiteral("setup-receiver-spout.lua")),
        appDir.filePath(QStringLiteral("../receiver/obs/setup-receiver-spout.lua")),
        appDir.filePath(QStringLiteral("../../receiver/obs/setup-receiver-spout.lua")),
        appDir.filePath(QStringLiteral("../../../receiver/obs/setup-receiver-spout.lua")),
    };
    for (const QString &candidate : candidates) {
        const QFileInfo info(candidate);
        if (info.exists() && info.isFile()) {
            return info.absoluteFilePath();
        }
    }
    return {};
}

void SettingsTab::syncCardEnabledStates()
{
    const bool obsOn = obsEnableCheck_->isChecked();
    const bool slOn = streamlabsEnableCheck_->isChecked();

    // Mutually exclusive: enabling one greys out the other card's inputs (and its checkbox stays
    // clickable so the user can switch over in one click without unchecking first).
    obsFieldsHost_->setEnabled(obsOn && !testInFlight_);
    obsManualHost_->setEnabled(obsOn && !obsAutoConfigCheck_->isChecked() && !testInFlight_);
    streamlabsFieldsHost_->setEnabled(slOn && !testInFlight_);

    obsCard_->setProperty("inactivePeer", slOn);
    streamlabsCard_->setProperty("inactivePeer", obsOn);
}

void SettingsTab::emitConfigChanged()
{
    emit settingsChanged(config());
}

void SettingsTab::runConnectionTest(receiver::SceneSetupBackend backend)
{
    if (testInFlight_) return;
    testInFlight_ = true;
    syncCardEnabledStates();

    QLabel *statusLabel =
        (backend == receiver::SceneSetupBackend::Obs) ? obsTestStatus_ : streamlabsTestStatus_;
    statusLabel->setStyleSheet(QString::fromLatin1(kStatusDimStyle));
    statusLabel->setText(QStringLiteral("Testing connection..."));

    receiver::SceneSetupConfig snapshot = config();
    snapshot.backend = backend;

    QPointer<SettingsTab> self(this);
    QThread *worker = QThread::create([self, snapshot, backend]() {
        const receiver::SceneSetupResult res = receiver::testSceneConnection(snapshot);
        QMetaObject::invokeMethod(
            self,
            [self, res, backend]() {
                if (!self) return;
                self->testInFlight_ = false;
                self->syncCardEnabledStates();
                QLabel *label = (backend == receiver::SceneSetupBackend::Obs)
                                    ? self->obsTestStatus_
                                    : self->streamlabsTestStatus_;
                if (res.ok) {
                    label->setStyleSheet(QString::fromLatin1(kStatusOkStyle));
                    label->setText(QString::fromStdString(res.summary));
                } else {
                    label->setStyleSheet(QString::fromLatin1(kStatusErrStyle));
                    label->setText(QString::fromStdString(res.error));
                }
            },
            Qt::QueuedConnection);
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

void SettingsTab::openLuaScriptFolder()
{
    const QString scriptPath = resolveLuaScriptPath();
    if (scriptPath.isEmpty()) {
        luaFeedbackLabel_->setStyleSheet(QString::fromLatin1(kStatusErrStyle));
        luaFeedbackLabel_->setText(
            QStringLiteral("Could not locate setup-receiver-spout.lua beside the app."));
        return;
    }
    const QString folder = QFileInfo(scriptPath).absolutePath();
    QDesktopServices::openUrl(QUrl::fromLocalFile(folder));
    luaFeedbackLabel_->setStyleSheet(QString::fromLatin1(kStatusOkStyle));
    luaFeedbackLabel_->setText(QStringLiteral("Opened %1").arg(QDir::toNativeSeparators(folder)));
}

}  // namespace versus::ui

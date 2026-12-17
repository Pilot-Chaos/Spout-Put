#include "versus/ui/settings_tab.h"

#include <QCheckBox>
#include <QColor>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMetaObject>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStringList>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QThread>
#include <QUrl>
#include <QVBoxLayout>

#include <memory>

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
            "switches your active scene, and never moves sources you have already positioned. "
            "Connections are loopback-only unless LAN mode is enabled below."),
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

    allowLanCheck_ = new QCheckBox(
        QStringLiteral("Allow non-loopback (LAN) connections to OBS/Streamlabs"), sceneGroup);
    allowLanCheck_->setObjectName(QStringLiteral("sceneAllowLanCheck"));
    allowLanCheck_->setAccessibleName(
        QStringLiteral("Allow non-loopback (LAN) connections to OBS or Streamlabs"));
    allowLanCheck_->setToolTip(QStringLiteral(
        "Off by default: OBS and Streamlabs hosts must be loopback (127.0.0.1, ::1 or localhost). "
        "When enabled, the Streamlabs API token is sent to the chosen host over ws:// without TLS."));
    sceneLayout->addWidget(allowLanCheck_);
    allowLanWarningLabel_ = new QLabel(
        QStringLiteral(
            "LAN mode: traffic to OBS/Streamlabs is not protected by loopback, and the Streamlabs "
            "API token is sent without TLS. Use only a host you trust."),
        sceneGroup);
    allowLanWarningLabel_->setObjectName(QStringLiteral("sceneAllowLanWarning"));
    allowLanWarningLabel_->setAccessibleName(QStringLiteral("Non-loopback LAN mode warning"));
    allowLanWarningLabel_->setWordWrap(true);
    allowLanWarningLabel_->setStyleSheet(QString::fromLatin1(kWarningNoteStyle));
    allowLanWarningLabel_->setVisible(false);
    sceneLayout->addWidget(allowLanWarningLabel_);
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
        QStringLiteral("Auto-read port && password from OBS WebSocket config (%APPDATA%)"),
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

    // --------------------------------------------------- Hardware Codec Compatibility --
    codecCompatGroup_ = new QGroupBox(QStringLiteral("Hardware Codec Compatibility"), content);
    codecCompatGroup_->setObjectName(QStringLiteral("codecCompatGroup"));
    auto *compatLayout = new QVBoxLayout(codecCompatGroup_);
    compatLayout->setSpacing(8);

    codecCompatSummary_ = new QLabel(
        QStringLiteral("Not checked yet. Click Run Compatibility Check to test hardware encode "
                       "and decode across H.264, HEVC, and AV1."),
        codecCompatGroup_);
    codecCompatSummary_->setObjectName(QStringLiteral("codecCompatSummary"));
    codecCompatSummary_->setWordWrap(true);
    codecCompatSummary_->setStyleSheet(QString::fromLatin1(kStatusDimStyle));
    compatLayout->addWidget(codecCompatSummary_);

    codecCompatTable_ = new QTableWidget(3, 3, codecCompatGroup_);
    codecCompatTable_->setObjectName(QStringLiteral("codecCompatTable"));
    codecCompatTable_->setStyleSheet(QStringLiteral(
        "QTableWidget { background-color: #101b27; color: #eaf4ff; border: 1px solid #50667b; "
        "border-radius: 4px; gridline-color: #2c3d4d; }"
        "QHeaderView::section { background-color: #0e1822; color: #89a2ba; "
        "border: 1px solid #2c3d4d; padding: 4px 6px; font-weight: 600; }"));
    codecCompatTable_->setHorizontalHeaderLabels(
        {QStringLiteral("Codec"), QStringLiteral("HW Encode"), QStringLiteral("HW Decode")});
    codecCompatTable_->verticalHeader()->setVisible(false);
    codecCompatTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    codecCompatTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    codecCompatTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    codecCompatTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    codecCompatTable_->setSelectionMode(QAbstractItemView::NoSelection);
    codecCompatTable_->setFocusPolicy(Qt::NoFocus);
    codecCompatTable_->setFixedHeight(124);

    const QStringList defaultLabels = {
        QStringLiteral("H.264"),
        QStringLiteral("HEVC (H.265)"),
        QStringLiteral("AV1"),
    };
    for (int row = 0; row < defaultLabels.size(); ++row) {
        auto *codecItem = new QTableWidgetItem(defaultLabels[row]);
        auto *encItem = new QTableWidgetItem(QStringLiteral("Pending"));
        auto *decItem = new QTableWidgetItem(QStringLiteral("Pending"));
        codecCompatTable_->setItem(row, 0, codecItem);
        codecCompatTable_->setItem(row, 1, encItem);
        codecCompatTable_->setItem(row, 2, decItem);
    }
    compatLayout->addWidget(codecCompatTable_);

    auto *compatButtonRow = new QHBoxLayout();
    compatButtonRow->setSpacing(8);
    codecCompatRunButton_ = new QPushButton(QStringLiteral("Run Compatibility Check"), codecCompatGroup_);
    codecCompatRunButton_->setObjectName(QStringLiteral("codecCompatRunButton"));
    compatButtonRow->addWidget(codecCompatRunButton_);
    compatButtonRow->addStretch(1);
    compatLayout->addLayout(compatButtonRow);

    layout->addWidget(codecCompatGroup_);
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

    connect(allowLanCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (allowLanWarningLabel_ != nullptr) {
            allowLanWarningLabel_->setVisible(checked);
        }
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
    connect(codecCompatRunButton_, &QPushButton::clicked, this,
            [this]() { emit codecProbeRequested(); });

    // Accessible names for controls whose visible label is not programmatically associated
    // (QFormLayout rows set label buddies; these cover the checkboxes, buttons and status rows).
    sceneNameEdit_->setAccessibleName(QStringLiteral("Dedicated scene name"));
    sourcePrefixEdit_->setAccessibleName(QStringLiteral("Source name prefix"));
    obsEnableCheck_->setAccessibleName(QStringLiteral("Enable OBS Studio scene setup"));
    obsAutoConfigCheck_->setAccessibleName(
        QStringLiteral("Auto-read OBS WebSocket port and password"));
    obsHostEdit_->setAccessibleName(QStringLiteral("OBS WebSocket host"));
    obsPortSpin_->setAccessibleName(QStringLiteral("OBS WebSocket port"));
    obsPasswordEdit_->setAccessibleName(QStringLiteral("OBS WebSocket password"));
    obsTestButton_->setAccessibleName(QStringLiteral("Test OBS connection"));
    obsTestStatus_->setAccessibleName(QStringLiteral("OBS connection test status"));
    streamlabsEnableCheck_->setAccessibleName(
        QStringLiteral("Enable Streamlabs Desktop scene setup"));
    streamlabsHostEdit_->setAccessibleName(QStringLiteral("Streamlabs API host"));
    streamlabsPortSpin_->setAccessibleName(QStringLiteral("Streamlabs API port"));
    streamlabsTokenEdit_->setAccessibleName(QStringLiteral("Streamlabs API token"));
    streamlabsTestButton_->setAccessibleName(QStringLiteral("Test Streamlabs connection"));
    streamlabsTestStatus_->setAccessibleName(QStringLiteral("Streamlabs connection test status"));
    luaCopyNamesButton_->setAccessibleName(QStringLiteral("Copy Spout sender names for Lua"));
    luaOpenFolderButton_->setAccessibleName(QStringLiteral("Open OBS Lua script folder"));
    luaFeedbackLabel_->setAccessibleName(QStringLiteral("Lua script feedback"));
    codecCompatRunButton_->setAccessibleName(QStringLiteral("Run codec compatibility check"));
    codecCompatSummary_->setAccessibleName(QStringLiteral("Codec compatibility summary"));
    codecCompatTable_->setAccessibleName(QStringLiteral("Codec compatibility results"));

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
    cfg.skipConfirm = skipConfirm_;
    cfg.allowLan = allowLanCheck_ != nullptr && allowLanCheck_->isChecked();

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
    const QSignalBlocker bAllowLan(allowLanCheck_);

    sceneNameEdit_->setText(QString::fromStdString(cfg.sceneName));
    sourcePrefixEdit_->setText(QString::fromStdString(cfg.sourcePrefix));
    skipConfirm_ = cfg.skipConfirm;
    if (allowLanCheck_ != nullptr) {
        allowLanCheck_->setChecked(cfg.allowLan);
    }
    if (allowLanWarningLabel_ != nullptr) {
        allowLanWarningLabel_->setVisible(cfg.allowLan);
    }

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
}

void SettingsTab::emitConfigChanged()
{
    emit settingsChanged(config());
}

SettingsTab::~SettingsTab()
{
    // The queued finished handler targets this object and cannot run during destruction; join the
    // worker so its transport teardown completes before the tab (and static state) goes away.
    if (testWorker_ != nullptr) {
        testWorker_->wait();
        delete testWorker_;
        testWorker_ = nullptr;
    }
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

    // The result is written on the worker and read on the GUI thread only after finished: no QPointer
    // is touched from the background thread.
    auto result = std::make_shared<receiver::SceneSetupResult>();
    QThread *worker = QThread::create([snapshot, result]() {
        *result = receiver::testSceneConnection(snapshot);
    });
    // Context `this` queues the handler onto the GUI thread and Qt drops it when the tab is gone.
    connect(worker, &QThread::finished, this, [this, worker, result, backend]() {
        if (testWorker_ == worker) {
            testWorker_ = nullptr;
        }
        worker->deleteLater();
        testInFlight_ = false;
        syncCardEnabledStates();
        QLabel *label = (backend == receiver::SceneSetupBackend::Obs) ? obsTestStatus_
                                                                      : streamlabsTestStatus_;
        const receiver::SceneSetupResult &res = *result;
        if (res.ok) {
            QString text = QString::fromStdString(res.summary);
            if (!res.warnings.empty()) {
                QStringList lines;
                for (const auto &warning : res.warnings) {
                    lines.append(QStringLiteral("• %1").arg(QString::fromStdString(warning)));
                }
                text += QStringLiteral("\n\nWarnings:\n") + lines.join(QStringLiteral("\n"));
                label->setStyleSheet(QString::fromLatin1(kWarningNoteStyle));
            } else {
                label->setStyleSheet(QString::fromLatin1(kStatusOkStyle));
            }
            label->setText(text);
        } else {
            label->setStyleSheet(QString::fromLatin1(kStatusErrStyle));
            label->setText(QString::fromStdString(res.error));
        }
    });
    testWorker_ = worker;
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

void SettingsTab::setCodecProbeRunning(bool running)
{
    if (codecCompatRunButton_) {
        codecCompatRunButton_->setEnabled(!running);
        codecCompatRunButton_->setText(running ? QStringLiteral("Checking Codecs...")
                                             : QStringLiteral("Run Compatibility Check"));
    }
    if (running && codecCompatSummary_) {
        codecCompatSummary_->setStyleSheet(QString::fromLatin1(kStatusDimStyle));
        codecCompatSummary_->setText(QStringLiteral("Testing hardware encode & decode..."));
    }
}

void SettingsTab::applyCodecCompatibilityReport(const diag::CodecCompatibilityReport &report)
{
    setCodecProbeRunning(false);

    if (codecCompatSummary_) {
        if (!report.error.empty()) {
            codecCompatSummary_->setStyleSheet(QString::fromLatin1(kStatusErrStyle));
            codecCompatSummary_->setText(QString::fromStdString(report.error));
        } else {
            const QString gpu = report.gpuDevice.empty()
                                    ? QStringLiteral("Unknown GPU")
                                    : QString::fromStdString(report.gpuDevice);
            const QString driver = report.gpuDriver.empty()
                                       ? QStringLiteral("unknown driver")
                                       : QString::fromStdString(report.gpuDriver);
            const QString checked = report.checkedAtUtc.empty()
                                        ? QStringLiteral("just now")
                                        : QString::fromStdString(report.checkedAtUtc);
            codecCompatSummary_->setStyleSheet(QString::fromLatin1(kStatusOkStyle));
            codecCompatSummary_->setText(
                QStringLiteral("%1 (driver %2) · Checked %3").arg(gpu, driver, checked));
        }
    }

    if (!codecCompatTable_) {
        return;
    }

    auto findEntry = [&](const char *key) -> const diag::CodecProbeEntry * {
        for (const auto &entry : report.entries) {
            if (entry.codec == key) {
                return &entry;
            }
        }
        return nullptr;
    };

    const struct {
        const char *key;
        const char *label;
    } rows[] = {
        {"H264", "H.264"},
        {"H265", "HEVC (H.265)"},
        {"AV1", "AV1"},
    };

    for (int row = 0; row < 3; ++row) {
        const auto *entry = findEntry(rows[row].key);
        codecCompatTable_->item(row, 0)->setText(QString::fromLatin1(rows[row].label));

        auto *encItem = codecCompatTable_->item(row, 1);
        auto *decItem = codecCompatTable_->item(row, 2);
        if (!entry) {
            encItem->setText(QStringLiteral("Not tested"));
            encItem->setForeground(QColor(QStringLiteral("#89a2ba")));
            decItem->setText(QStringLiteral("Not tested"));
            decItem->setForeground(QColor(QStringLiteral("#89a2ba")));
            continue;
        }

        if (entry->hwEncode) {
            const QString backend = QString::fromStdString(entry->encodeBackend);
            encItem->setText(backend.isEmpty() ? QStringLiteral("Yes")
                                               : QStringLiteral("Yes (%1)").arg(backend));
            encItem->setForeground(QColor(QStringLiteral("#00c2ff")));
        } else {
            const QString note = QString::fromStdString(entry->encodeNote);
            encItem->setText(note.isEmpty() ? QStringLiteral("No")
                                            : QStringLiteral("No (%1)").arg(note));
            encItem->setForeground(QColor(QStringLiteral("#ff4d5a")));
        }

        if (entry->hwDecode) {
            const QString backend = QString::fromStdString(entry->decodeBackend);
            decItem->setText(backend.isEmpty() ? QStringLiteral("Yes")
                                               : QStringLiteral("Yes (%1)").arg(backend));
            decItem->setForeground(QColor(QStringLiteral("#00c2ff")));
        } else {
            const QString note = QString::fromStdString(entry->decodeNote);
            decItem->setText(note.isEmpty() ? QStringLiteral("No")
                                            : QStringLiteral("No (%1)").arg(note));
            decItem->setForeground(QColor(QStringLiteral("#ff4d5a")));
        }
    }
}

}  // namespace versus::ui

#include "versus/ui/send_tab.h"

#include "versus/ui/collapsible_section.h"
#include "versus/ui/preset_store.h"
#include "versus/ui/share_link.h"
#include "versus/ui/source_enumerator.h"
#include "versus/ui/window_list_widget.h"
#include "versus/video/encoder_output_config.h"
#include "versus/video/encoder_selection.h"
#include "versus/webrtc/pacing_policy.h"

#include <QAbstractItemView>
#include <QAccessible>
#include <QCheckBox>
#include <QClipboard>
#include <QColorDialog>
#include <QComboBox>
#include <QDesktopServices>
#include <QEvent>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QStandardItemModel>
#include <QStyle>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QtConcurrent/QtConcurrentRun>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace versus::ui {

namespace {

const QString COLOR_INPUT = "#101b27";
const QString COLOR_ACCENT = "#00c2ff";
const QString COLOR_ACCENT_TEXT = "#06131a";
const QString COLOR_TEXT = "#eaf4ff";
const QString COLOR_TEXT_DIM = "#89a2ba";
const QString COLOR_RED = "#ff4d5a";
const QString COLOR_YELLOW = "#f0b84d";

void applyStyleSheetIfChanged(QWidget *widget, const QString &style) {
    if (widget && widget->styleSheet() != style) {
        widget->setStyleSheet(style);
    }
}

QString canonicalResolution(const QString &text) {
    static const QRegularExpression pattern(QStringLiteral("^\\s*([0-9]{1,4})\\s*[xX\\x{00d7}]\\s*([0-9]{1,4})\\s*$"));
    const auto match = pattern.match(text);
    if (!match.hasMatch()) return {};
    const int width = match.captured(1).toInt(), height = match.captured(2).toInt();
    if (width < 160 || width > 3840 || height < 90 || height > 2160 || width % 2 || height % 2) return {};
    return QString::number(width) + 'x' + QString::number(height);
}

const QStringList &sendResolutionPresets() {
    static const QStringList presets = {
        QStringLiteral("3840x2160"), QStringLiteral("2560x1440"), QStringLiteral("1920x1080"),
        QStringLiteral("1280x720"),  QStringLiteral("960x540"),  QStringLiteral("1080x1920"),
        QStringLiteral("720x1280")};
    return presets;
}

QString resolutionPresetFor(const QString &text) {
    return sendResolutionPresets().contains(text) ? text : QString();
}

void setFormRowVisible(QFormLayout *form, QWidget *field, bool visible) {
    if (!form || !field) return;
    for (int row = 0; row < form->rowCount(); ++row) {
        auto *item = form->itemAt(row, QFormLayout::FieldRole);
        if (!item) item = form->itemAt(row, QFormLayout::SpanningRole);
        auto *widget = item ? item->widget() : nullptr;
        if (widget && (widget == field || widget->isAncestorOf(field))) {
            form->setRowVisible(row, visible);
            return;
        }
    }
}

QString percentText(double value) {
    if (value < 0.0) {
        return QStringLiteral("-");
    }
    return QString("%1%").arg(std::clamp(value, 0.0, 100.0), 0, 'f', 0);
}

QString systemResourceColor(double cpuPercent, double memoryPercent) {
    const double highestUsage = std::max(cpuPercent, memoryPercent);
    if (highestUsage >= 90.0) return COLOR_RED;
    if (highestUsage >= 75.0) return COLOR_YELLOW;
    return COLOR_TEXT_DIM;
}

versus::video::VideoCodec codecFromUiValue(const QString &value) {
    if (value == "h265") return versus::video::VideoCodec::H265;
    if (value == "av1") return versus::video::VideoCodec::AV1;
    if (value == "vp9") return versus::video::VideoCodec::VP9;
    if (value == "vp8") return versus::video::VideoCodec::VP8;
    return versus::video::VideoCodec::H264;
}

bool codecUsesExternalFfmpeg(versus::video::VideoCodec codec) {
    return codec != versus::video::VideoCodec::H264;
}

bool codecSupportsAlphaWorkflow(versus::video::VideoCodec codec) {
    return codec == versus::video::VideoCodec::H264 ||
           codec == versus::video::VideoCodec::AV1 ||
           codec == versus::video::VideoCodec::VP9;
}

QString codecTooltipFor(versus::video::VideoCodec codec) {
    if (codec == versus::video::VideoCodec::H265) {
        return "H.265 encodes with NVENC, AMF, QuickSync or software libkvazaar, but OBS Studio's Browser Source "
               "only accepts H.265 from OBS 33.0 onwards (CEF 150). Before that the viewer rejects the video and "
               "Spout Put falls back to H.264 automatically.";
    }
    if (codec == versus::video::VideoCodec::AV1) {
        return "AV1 publish is experimental. Hardware AV1 encoding on AMD requires VCN 4.0 (RX 7000) or newer; "
               "VCN 3.x (RX 6000) can decode but not encode AV1. Spout Put will try the selected encoder "
               "preference and fall back to HEVC or H.264 if startup or viewer decode compatibility requires it.";
    }
    if (codec == versus::video::VideoCodec::VP9) {
        return "VP9 publish is experimental and software-heavy (legacy). Transparency in OBS requires the VDO.Ninja "
               "OBS plugin native receiver; browser viewers stay standard color video.";
    }
    if (codec == versus::video::VideoCodec::H264) {
        return "H.264 supports hardware encoding. With alpha workflow enabled, Spout Put sends H.264 color plus a "
               "separate CPU-encoded VP9 alpha mask for the OBS native receiver.";
    }
    return QString();
}

QString alphaWorkflowTextFor(versus::video::VideoCodec codec) {
    if (codec == versus::video::VideoCodec::H264) return "Enable OBS alpha workflow (H.264 + VP9 mask)";
    if (codec == versus::video::VideoCodec::VP9) return "Enable OBS alpha workflow (preview)";
    if (codec == versus::video::VideoCodec::AV1) return "Enable alpha-preserving encode (experimental)";
    return "Enable alpha workflow (experimental)";
}

QString alphaWorkflowTooltipFor(versus::video::VideoCodec codec) {
    if (codec == versus::video::VideoCodec::H264) {
        return "Requires the VDO.Ninja OBS plugin with Native Receiver enabled. Color uses the selected H.264 encoder "
               "and transparency uses a separate CPU-encoded VP9 alpha mask, so bundled FFmpeg/libvpx is still required.";
    }
    if (codec == versus::video::VideoCodec::VP9) {
        return "Requires the VDO.Ninja OBS plugin with Native Receiver enabled. Browser Sources and normal browser "
               "viewers do not composite this alpha track. VP9 alpha uses software libvpx in realtime mode with the "
               "fastest cpu-used setting; lower resolution/FPS if CPU load is high.";
    }
    if (codec == versus::video::VideoCodec::AV1) {
        return "AV1 alpha is experimental and viewer support varies. For the current OBS VDO.Ninja transparency "
               "workflow, use VP9 with alpha enabled.";
    }
    return "Alpha workflow is only available with codecs that preserve alpha data.";
}

versus::video::AlphaBackgroundMode alphaBackgroundModeFromUiValue(const QString &value) {
    if (value == "chroma") return versus::video::AlphaBackgroundMode::Chroma;
    if (value == "opaque") return versus::video::AlphaBackgroundMode::Opaque;
    return versus::video::AlphaBackgroundMode::None;
}

versus::video::AlphaPacking alphaPackingFromUiValue(const QString &value) {
    if (value == "side-by-side-horizontal") return versus::video::AlphaPacking::SideBySideHorizontal;
    return versus::video::AlphaPacking::None;
}

QString alphaPackingTooltipFor(bool alphaWorkflowChecked) {
    QString tooltip =
        "Packs colour and alpha into one frame of double width (2x width, so a 1920x1080 source encodes as "
        "3840x1080), which carries transparency through any codec an ordinary browser can decode. The packed "
        "image is what every viewer of the stream receives until the receiver unpacks it with the OBS shader "
        "filter, so viewers that do not unpack it see the mask beside the colour.";
    if (alphaWorkflowChecked) {
        tooltip +=
            " The alpha workflow checkbox is also on, and the two are mutually exclusive: packed mode carries "
            "alpha as pixels in the frame itself and does not use the dual-track VP9 alpha workflow, so one of "
            "the two must be cleared.";
    }
    return tooltip;
}

QString alphaPackingUnsupportedSourceTooltip() {
    return "Alpha packing is only available for Spout2 sources (window and camera captures do not carry transparency). "
           "Your Spout2 packing preference is preserved.";
}

QString packedModeAlphaWorkflowTooltip() {
    return "Disabled while Alpha Packing is on: packed mode carries alpha as pixels in the frame itself and does "
           "not use the dual-track alpha workflow.";
}

QString packedModeAlphaBackgroundTooltip() {
    return "Disabled while Alpha Packing is on: packed mode carries alpha as pixels in the frame itself, so there "
           "is no separate background compositing step.";
}

QString packedModeBackgroundColorTooltip() {
    return "Disabled while Alpha Packing is on: packed mode carries alpha as pixels in the frame itself, so no "
           "background colour is composited.";
}

QString alphaBackgroundColorTooltip() {
    return "Choose the solid background color used for chroma or opaque alpha background mode.";
}

QString packedBitrateAutoScaleTooltip() {
    return "Packing encodes roughly twice the pixels, so 1.5x restores comparable per-pixel quality. It stays off "
           "by default because the risk is asymmetric: overshooting a capped upload link degrades everything "
           "sharing that link as congestion and packet loss, while undershooting only softens the avatar. The "
           "effective bitrate is written to the log and reported in diagnostics whenever this is on.";
}

QString sendPacingTooltip() {
    return "Delays outgoing video slightly so each frame's packets are spread over time instead of leaving in "
           "one burst. That smooths the spikes that show up as jitter on long-haul links. It does not reduce "
           "the bitrate or the quality setting, and audio is never affected.";
}

QString sendPacingQueueTooltip() {
    const int defaultMs = static_cast<int>(versus::webrtc::kSendPacingMaxQueueSeconds * 1000.0);
    return QString(
               "How long the pacer may hold video while spreading a burst, as a delay at the configured "
               "bitrate. %1 ms is the default and changes nothing for existing sessions: it smooths jitter "
               "shorter than that and releases anything larger immediately and unpaced, so a keyframe burst "
               "still leaves in one go. Raising it smooths those bursts too, and costs their transmission "
               "time as added latency for every packet -- roughly 160 ms for a 300 kB keyframe at 15 Mbps. "
               "Lower values add less delay and smooth less. Audio is never affected.")
        .arg(defaultMs);
}

QString sendPacingUnsupportedTooltip() {
    return "VP9 is never paced: it has no packetizer chain to attach the pacer to, so this setting does nothing "
           "while VP9 is selected. Your choice is kept and takes effect on a codec that supports pacing, such "
           "as H.264.";
}

QString colorToHex(const QColor &color) {
    return color.isValid() ? color.name(QColor::HexRgb).toUpper() : QStringLiteral("#00FF00");
}

double relativeLuminance(const QColor &color) {
    const auto linearChannel = [](double channel) {
        return channel <= 0.04045 ? channel / 12.92 : std::pow((channel + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linearChannel(color.redF()) +
           0.7152 * linearChannel(color.greenF()) +
           0.0722 * linearChannel(color.blueF());
}

double contrastRatio(const QColor &first, const QColor &second) {
    const double firstLum = relativeLuminance(first);
    const double secondLum = relativeLuminance(second);
    return (std::max(firstLum, secondLum) + 0.05) / (std::min(firstLum, secondLum) + 0.05);
}

QString readableTextColor(const QColor &background) {
    const QColor darkText(COLOR_ACCENT_TEXT);
    const QColor lightText(COLOR_TEXT);
    return contrastRatio(background, darkText) >= contrastRatio(background, lightText)
        ? COLOR_ACCENT_TEXT
        : COLOR_TEXT;
}

versus::app::AudioSourceMode audioSourceModeFromUiValue(const QString &value) {
    if (value == "default-output") return versus::app::AudioSourceMode::DefaultOutput;
    if (value == "communications-output") return versus::app::AudioSourceMode::CommunicationsOutput;
    if (value == "default-microphone") return versus::app::AudioSourceMode::DefaultMicrophone;
    if (value == "none") return versus::app::AudioSourceMode::None;
    return versus::app::AudioSourceMode::SelectedWindow;
}

versus::app::VideoSourceMode videoSourceModeFromUiValue(const QString &value) {
    if (value == "camera") return versus::app::VideoSourceMode::Camera;
    if (value == "spout") return versus::app::VideoSourceMode::Spout;
    return versus::app::VideoSourceMode::Window;
}

class ComboWheelGuard final : public QObject {
  public:
    explicit ComboWheelGuard(QObject *parent) : QObject(parent) {}

  protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (event->type() != QEvent::Wheel) return QObject::eventFilter(watched, event);
        auto *combo = qobject_cast<QComboBox *>(watched);
        if (!combo || (combo->view() && combo->view()->isVisible())) {
            return QObject::eventFilter(watched, event);
        }
        event->ignore();
        return true;
    }
};

class SpinWheelGuard final : public QObject {
  public:
    explicit SpinWheelGuard(QObject *parent) : QObject(parent) {}

  protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (event->type() != QEvent::Wheel) return QObject::eventFilter(watched, event);
        auto *spin = qobject_cast<QSpinBox *>(watched);
        if (!spin || spin->hasFocus()) return QObject::eventFilter(watched, event);
        event->ignore();
        return true;
    }
};

void restoreComboByData(QComboBox *combo, const QVariant &data) {
    if (!combo || !data.isValid()) return;
    const int index = combo->findData(data);
    if (index >= 0) combo->setCurrentIndex(index);
}

void installComboWheelGuard(QComboBox *combo) {
    if (!combo) return;
    combo->setFocusPolicy(Qt::StrongFocus);
    combo->installEventFilter(new ComboWheelGuard(combo));
}

void installSpinWheelGuard(QSpinBox *spin) {
    if (!spin) return;
    spin->setFocusPolicy(Qt::StrongFocus);
    spin->installEventFilter(new SpinWheelGuard(spin));
}

void setSensitiveFieldVisible(QLineEdit *input, QPushButton *toggle, bool visible, const QString &label) {
    if (!input || !toggle) return;
    input->setEchoMode(visible ? QLineEdit::Normal : QLineEdit::Password);
    toggle->setText(visible ? "Hide" : "Show");
    toggle->setToolTip(QString("%1 %2").arg(visible ? "Hide" : "Show", label));
}

void setSensitiveRevealEnabled(QLineEdit *input, QPushButton *toggle, bool enabled, const QString &label) {
    if (!input || !toggle) return;
    toggle->setEnabled(enabled);
    if (!enabled && toggle->isChecked()) {
        QSignalBlocker blocker(toggle);
        toggle->setChecked(false);
        setSensitiveFieldVisible(input, toggle, false, label);
    }
}

QWidget *wrapSensitiveLineEdit(QLineEdit *input,
                               QPushButton **toggleOut,
                               const QString &label,
                               QWidget *parent) {
    if (!input) return nullptr;
    input->setEchoMode(QLineEdit::Password);

    auto *wrapper = new QWidget(parent);
    auto *layout = new QHBoxLayout(wrapper);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);
    layout->addWidget(input, 1);

    auto *toggle = new QPushButton("Show", wrapper);
    toggle->setCheckable(true);
    toggle->setFixedWidth(58);
    toggle->setStyleSheet("QPushButton { padding: 6px; } QPushButton:focus { padding: 5px; }");
    toggle->setCursor(Qt::PointingHandCursor);
    toggle->setToolTip(QString("Show %1").arg(label));
    QObject::connect(toggle, &QPushButton::toggled, input, [input, toggle, label](bool checked) {
        setSensitiveFieldVisible(input, toggle, checked, label);
    });

    layout->addWidget(toggle);
    if (toggleOut) *toggleOut = toggle;
    return wrapper;
}

QString audioDeviceLabel(const versus::audio::AudioDeviceInfo &device) {
    QString label = QString::fromStdString(device.name.empty() ? std::string("Microphone/input device") : device.name);
    if (device.isDefault) label += " (Default)";
    if (device.sampleRate > 0 && device.channels > 0) {
        label += QString(" - %1 kHz, %2 ch")
            .arg(device.sampleRate / 1000.0, 0, 'f', device.sampleRate % 1000 == 0 ? 0 : 1)
            .arg(device.channels);
        if (device.bitsPerSample > 0) {
            label += QString(", %1-bit").arg(device.validBitsPerSample > 0
                ? device.validBitsPerSample
                : device.bitsPerSample);
        }
    }
    return label;
}

}  // namespace

SendTab::ParsedStreamTarget SendTab::parseStreamTargetInput(const QString &input) {
    ParsedStreamTarget parsed;
    const QString trimmed = input.trimmed();
    if (trimmed.isEmpty()) return parsed;

    const bool looksLikeUrl = trimmed.startsWith("http://", Qt::CaseInsensitive) ||
                              trimmed.startsWith("https://", Qt::CaseInsensitive) ||
                              trimmed.contains("vdo.ninja/", Qt::CaseInsensitive);
    if (!looksLikeUrl) {
        parsed.streamId = trimmed;
        parsed.valid = true;
        return parsed;
    }

    QUrl url(trimmed);
    if (!url.isValid()) return parsed;

    parsed.isUrl = true;
    QUrlQuery query(url.query(QUrl::FullyEncoded).replace('+', QStringLiteral("%20")));
    parsed.streamId = query.queryItemValue("push", QUrl::FullyDecoded).trimmed();
    if (parsed.streamId.isEmpty()) parsed.streamId = query.queryItemValue("view", QUrl::FullyDecoded).trimmed();
    if (parsed.streamId.isEmpty()) parsed.streamId = query.queryItemValue("streamid", QUrl::FullyDecoded).trimmed();
    parsed.room = query.queryItemValue("room", QUrl::FullyDecoded).trimmed();
    parsed.password = query.queryItemValue("password", QUrl::FullyDecoded).trimmed();
    parsed.valid = !parsed.streamId.isEmpty();
    return parsed;
}

QString SendTab::sanitizeStreamTargetForUi(const QString &input) {
    const QString trimmed = input.trimmed();
    if (trimmed.isEmpty()) return {};
    const bool looksLikeUrl = trimmed.startsWith("http://", Qt::CaseInsensitive) ||
                              trimmed.startsWith("https://", Qt::CaseInsensitive) ||
                              trimmed.contains("vdo.ninja/", Qt::CaseInsensitive);
    return looksLikeUrl ? trimmed : share::sanitizeStreamId(trimmed);
}

versus::webrtc::IceMode SendTab::iceModeFromUiValue(const QString &value) {
    if (value == "host-only") return versus::webrtc::IceMode::HostOnly;
    if (value == "relay") return versus::webrtc::IceMode::Relay;
    if (value == "stun-only") return versus::webrtc::IceMode::StunOnly;
    return versus::webrtc::IceMode::All;
}

bool SendTab::micFeedsPrimarySource(const QString &audioSourceMode, bool includeMicrophone) {
    if (audioSourceMode == QStringLiteral("default-microphone")) return true;
    return audioSourceMode == QStringLiteral("none") && includeMicrophone;
}

SendTab::SendTab(const Dependencies &deps, QWidget *parent)
    : QScrollArea(parent), deps_(deps)
{
    setObjectName(deps_.slot == 0 ? QStringLiteral("mainScrollArea")
                                  : QStringLiteral("mainScrollArea%1").arg(deps_.slot));
    setupUI();

    if (deps_.persistedSettingsEnabled) {
        loadPersistedSettings();
        connectPersistedSettingSignals();
    }

    previewTimer_ = new QTimer(this);
    previewTimer_->setInterval(3000);
    connect(previewTimer_, &QTimer::timeout, this, &SendTab::refreshSelectedWindowPreview);
    previewTimer_->start();

    refreshWindowList();
    refreshSelectedWindowPreview();
}

SendTab::~SendTab() = default;

void SendTab::showEvent(QShowEvent *event) {
    QScrollArea::showEvent(event);
    if (event != nullptr && !event->spontaneous() && !isLive_ && !startInProgress_ &&
        !stopInProgress_ && windowListWidget_ != nullptr) {
        refreshWindowList();
        refreshSelectedWindowPreview();
    }
}

QString SendTab::settingsKey(const QString &key) const {
    if (deps_.slot <= 0) {
        return key;
    }
    return QStringLiteral("senders/%1/%2").arg(deps_.slot).arg(key);
}

QVariant SendTab::readSetting(const QString &key, const QVariant &defaultValue) const {
    QSettings settings = presets::uiSettings();
    return settings.value(settingsKey(key), defaultValue);
}

void SendTab::writeSetting(const QString &key, const QVariant &value) const {
    QSettings settings = presets::uiSettings();
    settings.setValue(settingsKey(key), value);
}

bool SendTab::containsSetting(const QString &key) const {
    QSettings settings = presets::uiSettings();
    return settings.contains(settingsKey(key));
}

void SendTab::normalizeStreamIdInput() {
    if (!streamIdInput_) return;
    const QString normalized = sanitizeStreamTargetForUi(streamIdInput_->text());
    if (streamIdInput_->text() != normalized) {
        streamIdInput_->setText(normalized);
    }
}

void SendTab::setupUI() {
    auto *content = new QWidget(this);
    auto *layout = new QVBoxLayout(content);
    layout->setSpacing(12);
    layout->setContentsMargins(16, 16, 16, 16);

    auto *sourceTitle = new QLabel("Source", content);
    sourceTitle->setObjectName("sourceSectionTitle");
    sourceTitle->setStyleSheet(
        QString("color: %1; font-size: 18px; font-weight: 700;").arg(COLOR_TEXT));
    layout->addWidget(sourceTitle);

    auto *sourceLayout = new QHBoxLayout();
    auto *sourceLabel = new QLabel("Type", content);
    sourceLabel->setStyleSheet(QString("color: %1; font-weight: 600;").arg(COLOR_TEXT_DIM));
    sourceModeSelect_ = new QComboBox(content);
    sourceModeSelect_->setObjectName("sourceModeSelect");
    sourceModeSelect_->setAccessibleName("Video source type");
    sourceModeSelect_->addItem("Window", QVariant("window"));
    sourceModeSelect_->addItem("Camera / Webcam", QVariant("camera"));
    sourceModeSelect_->addItem("Spout2 (avatar apps)", QVariant("spout"));
    sourceModeSelect_->setToolTip(
        "Window captures visible app/game windows. Camera / Webcam captures a Windows video input device. "
        "Spout2 is for local avatar/alpha senders such as VTube Studio, Warudo, VSeeFace, and VNyan. "
        "Start or enable Spout output in that app first. For transparency, use VP9 with OBS alpha workflow. "
        "If Spout frames are black, run both apps on the same GPU.");
    installComboWheelGuard(sourceModeSelect_);
    sourceLabel->setBuddy(sourceModeSelect_);
    connect(sourceModeSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        const QString sourceMode = sourceModeSelect_
            ? sourceModeSelect_->currentData().toString()
            : QStringLiteral("window");
        if (cameraOptionsPanel_) {
            cameraOptionsPanel_->setVisible(sourceMode == "camera");
        }
        if (audioSourceSelect_) {
            QString audioMode = audioSourceSelect_->currentData().toString();
            if (!loadingPersistedSettings_) {
                if (previousSourceMode_ == "window" && sourceMode != "window") {
                    preferredWindowAudioSource_ = audioMode;
                } else if (previousSourceMode_ != "window" && sourceMode == "window") {
                    const int preferredIndex =
                        audioSourceSelect_->findData(preferredWindowAudioSource_);
                    if (preferredIndex >= 0) {
                        audioSourceSelect_->setCurrentIndex(preferredIndex);
                        audioMode = audioSourceSelect_->currentData().toString();
                    }
                }
            }
            if (sourceMode == "spout" && audioMode == "selected-window") {
                const int noAudioIndex = audioSourceSelect_->findData("none");
                if (noAudioIndex >= 0) audioSourceSelect_->setCurrentIndex(noAudioIndex);
            } else if (sourceMode == "camera" &&
                       (audioMode == "selected-window" || audioMode == "none")) {
                const int microphoneIndex = audioSourceSelect_->findData("none");
                if (microphoneIndex >= 0) audioSourceSelect_->setCurrentIndex(microphoneIndex);
            }
        }
        previousSourceMode_ = sourceMode;
        selectedWindowId_.clear();
        if (windowListWidget_) {
            windowListWidget_->clearSelection();
            windowListWidget_->requestThumbnailRefresh();
        }
        updateStatus(
            sourceMode == "spout"
                ? "Select a Spout2 sender"
                : (sourceMode == "camera"
                    ? "Select a camera"
                    : "Select a window to capture"),
            "idle");
        refreshWindowList();
        refreshSelectedWindowPreview();
        syncCodecUiState();
        updateResolutionGating();
        updateGoLiveButton();
        savePersistedSettings();
    });
    sourceLayout->addWidget(sourceLabel);
    sourceLayout->addWidget(sourceModeSelect_, 1);
    layout->addLayout(sourceLayout);

    cameraOptionsPanel_ = new QWidget(content);
    cameraOptionsPanel_->setObjectName("cameraOptionsPanel");
    auto *cameraOptionsLayout = new QHBoxLayout(cameraOptionsPanel_);
    cameraOptionsLayout->setContentsMargins(0, 0, 0, 0);
    cameraOptionsLayout->setSpacing(8);

    auto *cameraResolutionLabel = new QLabel("Camera Resolution", cameraOptionsPanel_);
    cameraResolutionLabel->setStyleSheet(QString("color: %1; font-weight: 600;").arg(COLOR_TEXT_DIM));
    cameraResolutionSelect_ = new QComboBox(cameraOptionsPanel_);
    cameraResolutionSelect_->setObjectName("cameraResolutionSelect");
    cameraResolutionSelect_->setAccessibleName("Camera resolution");
    cameraResolutionSelect_->addItem("3840x2160", QVariant("3840x2160"));
    cameraResolutionSelect_->addItem("2560x1440", QVariant("2560x1440"));
    cameraResolutionSelect_->addItem("1920x1080", QVariant("1920x1080"));
    cameraResolutionSelect_->addItem("1280x720", QVariant("1280x720"));
    cameraResolutionSelect_->addItem("960x540", QVariant("960x540"));
    cameraResolutionSelect_->addItem("640x480", QVariant("640x480"));
    cameraResolutionSelect_->setCurrentIndex(cameraResolutionSelect_->findData("1920x1080"));
    cameraResolutionSelect_->setToolTip(
        "Requested camera capture resolution. If the camera does not offer this exact mode, Spout Put uses the closest supported mode.");
    installComboWheelGuard(cameraResolutionSelect_);
    cameraResolutionLabel->setBuddy(cameraResolutionSelect_);

    auto *cameraFpsLabel = new QLabel("Frame Rate", cameraOptionsPanel_);
    cameraFpsLabel->setStyleSheet(QString("color: %1; font-weight: 600;").arg(COLOR_TEXT_DIM));
    cameraFpsSelect_ = new QComboBox(cameraOptionsPanel_);
    cameraFpsSelect_->setObjectName("cameraFpsSelect");
    cameraFpsSelect_->setAccessibleName("Camera frame rate");
    cameraFpsSelect_->addItem("60 fps", QVariant(60));
    cameraFpsSelect_->addItem("30 fps", QVariant(30));
    cameraFpsSelect_->addItem("24 fps", QVariant(24));
    cameraFpsSelect_->setCurrentIndex(1);
    cameraFpsSelect_->setToolTip(
        "Requested camera frame rate. If the camera does not offer this exact rate, Spout Put uses the closest supported rate.");
    installComboWheelGuard(cameraFpsSelect_);
    cameraFpsLabel->setBuddy(cameraFpsSelect_);

    cameraOptionsLayout->addWidget(cameraResolutionLabel);
    cameraOptionsLayout->addWidget(cameraResolutionSelect_, 1);
    cameraOptionsLayout->addWidget(cameraFpsLabel);
    cameraOptionsLayout->addWidget(cameraFpsSelect_, 1);
    cameraOptionsPanel_->setVisible(false);
    layout->addWidget(cameraOptionsPanel_);

    auto *microphoneLayout = new QHBoxLayout();
    auto *microphoneLabel = new QLabel("Microphone / Input", content);
    microphoneLabel->setStyleSheet(QString("color: %1; font-weight: 600;").arg(COLOR_TEXT_DIM));
    microphoneDeviceSelect_ = new QComboBox(content);
    microphoneDeviceSelect_->setObjectName("microphoneDeviceSelect");
    microphoneDeviceSelect_->setAccessibleName("Microphone or input device");
    microphoneDeviceSelect_->setToolTip(
        "No microphone is captured by default. Select an input to add it to your audio; mute it live from the Mute column beside the audio levels.");
    refreshMicrophoneDevices();
    installComboWheelGuard(microphoneDeviceSelect_);
    microphoneLabel->setBuddy(microphoneDeviceSelect_);
    microphoneLayout->addWidget(microphoneLabel);
    microphoneLayout->addWidget(microphoneDeviceSelect_, 1);
    microphoneMuteButton_ = new QPushButton("Mute", content);
    microphoneMuteButton_->setObjectName("microphoneMuteButton");
    microphoneMuteButton_->setAccessibleName("Mute microphone");
    microphoneMuteButton_->setCheckable(true);
    microphoneMuteButton_->setEnabled(false);
    microphoneMuteButton_->setFixedWidth(78);
    microphoneMuteButton_->setToolTip("Mute or unmute only the microphone while live. Game/app audio continues.");
    connect(microphoneMuteButton_, &QPushButton::toggled, this, [this](bool muted) {
        const bool primaryMuted = primaryMuteButton_ && primaryMuteButton_->isChecked();
        if (deps_.supervisor && deps_.supervisor->workerRunning(deps_.slot)) {
            deps_.supervisor->setMutes(deps_.slot, primaryMuted, muted);
        }
        if (deps_.testCore) {
            deps_.testCore->setMicrophoneMuted(muted);
        }
        savePersistedSettings();
        refreshMuteButtons();
    });
    primaryMuteButton_ = new QPushButton("Mute", content);
    primaryMuteButton_->setObjectName("primaryMuteButton");
    primaryMuteButton_->setAccessibleName("Mute primary audio");
    primaryMuteButton_->setCheckable(true);
    primaryMuteButton_->setFixedWidth(78);
    primaryMuteButton_->setToolTip(
        "Mute or unmute only the game/app audio while live. The microphone continues.");
    primaryMuteButton_->hide();
    connect(primaryMuteButton_, &QPushButton::toggled, this, [this](bool muted) {
        const bool micMuted = microphoneMuteButton_ && microphoneMuteButton_->isChecked();
        if (deps_.supervisor && deps_.supervisor->workerRunning(deps_.slot)) {
            deps_.supervisor->setMutes(deps_.slot, muted, micMuted);
        }
        if (deps_.testCore) {
            deps_.testCore->setPrimaryAudioMuted(muted);
        }
        savePersistedSettings();
        refreshMuteButtons();
    });
    layout->addLayout(microphoneLayout);

    auto *captureSplitter = new QSplitter(Qt::Horizontal, content);
    captureSplitter->setChildrenCollapsible(false);

    windowListWidget_ = new WindowListWidget(captureSplitter);
    windowListWidget_->setMinimumWidth(300);
    connect(windowListWidget_, &WindowListWidget::windowSelected, this, &SendTab::onWindowSelected);
    connect(windowListWidget_, &WindowListWidget::refreshRequested, this, &SendTab::onRefreshWindows);
    connect(windowListWidget_, &WindowListWidget::autoRefreshRequested, this, &SendTab::onAutoRefreshWindows);
    captureSplitter->addWidget(windowListWidget_);

    auto *previewFrame = new QFrame(captureSplitter);
    previewFrame->setObjectName("previewFrame");
    previewFrame->setMinimumWidth(280);
    auto *previewLayout = new QVBoxLayout(previewFrame);
    previewLayout->setContentsMargins(8, 8, 8, 8);
    previewLayout->setSpacing(4);
    auto *previewTitle = new QLabel("Selected Source Preview", previewFrame);
    previewTitle->setStyleSheet(QString("color: %1; font-weight: bold;").arg(COLOR_TEXT_DIM));
    previewLayout->addWidget(previewTitle);

    previewLabel_ = new QLabel("Select a window to see live preview", previewFrame);
    previewLabel_->setObjectName("selectedPreview");
    previewLabel_->setAccessibleName("Selected source preview");
    previewLabel_->setAlignment(Qt::AlignCenter);
    previewLabel_->setMinimumHeight(150);
    previewLabel_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    previewLabel_->setStyleSheet("background-color: #0a141e; border: 1px solid #263443; border-radius: 6px;");
    previewLayout->addWidget(previewLabel_);
    captureSplitter->addWidget(previewFrame);

    captureSplitter->setStretchFactor(0, 5);
    captureSplitter->setStretchFactor(1, 4);
    captureSplitter->setSizes({540, 420});
    layout->addWidget(captureSplitter);

    auto *sep1 = new QFrame(content);
    sep1->setFrameShape(QFrame::HLine);
    sep1->setStyleSheet("background-color: #333;");
    layout->addWidget(sep1);

    auto *heroTitle = new QLabel("Presets", content);
    heroTitle->setObjectName("presetsTitle");
    heroTitle->setStyleSheet(QString("color: %1; font-size: 18px; font-weight: 700;").arg(COLOR_TEXT));
    layout->addWidget(heroTitle);

    auto *heroSubTitle = heroSubtitle_ = new QLabel("Right click on an existing preset to rename/overwrite", content);
    heroSubtitle_->setObjectName("presetsHint");
    heroSubTitle->setStyleSheet(QString("color: %1;").arg(COLOR_TEXT_DIM));
    heroSubtitle_->setWordWrap(true);
    layout->addWidget(heroSubTitle);

    buildConnectionPresetBar(layout);

    vdoTargetPanel_ = new QWidget(content);
    auto *vdoTargetLayout = new QVBoxLayout(vdoTargetPanel_);
    vdoTargetLayout->setContentsMargins(0, 0, 0, 0);
    auto *basicForm = new QFormLayout();
    basicForm->setSpacing(8);

    streamIdInput_ = new QLineEdit(vdoTargetPanel_);
    streamIdInput_->setObjectName("streamIdInput");
    streamIdInput_->setAccessibleName("Stream ID or VDO.Ninja URL");
    streamIdInput_->setPlaceholderText("Stream ID or VDO.Ninja URL (push/view)");
    streamIdInput_->setToolTip(
        "Stream IDs use letters, numbers, and underscores (other characters normalize to '_'), "
        "or paste a VDO.Ninja push/view URL.");
    basicForm->addRow("Stream / URL", streamIdInput_);

    passwordInput_ = new QLineEdit(vdoTargetPanel_);
    passwordInput_->setObjectName("passwordInput");
    passwordInput_->setAccessibleName("Stream password");
    passwordInput_->setPlaceholderText("Password (leave blank for default, 'false' to disable)");
    if (auto *passwordRow = wrapSensitiveLineEdit(passwordInput_, &passwordRevealButton_, "password", vdoTargetPanel_)) {
        if (passwordRevealButton_) passwordRevealButton_->setObjectName("passwordRevealButton");
        basicForm->addRow("Password", passwordRow);
    } else {
        basicForm->addRow("Password", passwordInput_);
    }
    vdoTargetLayout->addLayout(basicForm);

    auto *urlHint = new QLabel("Tip: paste a full VDO URL and Spout Put auto-uses stream/room/password.", vdoTargetPanel_);
    urlHint->setStyleSheet(QString("color: %1; font-size: 11px;").arg(COLOR_TEXT_DIM));
    urlHint->setWordWrap(true);
    vdoTargetLayout->addWidget(urlHint);
    layout->addWidget(vdoTargetPanel_);

    outputSummaryLabel_ = new QLabel(content);
    outputSummaryLabel_->setObjectName("outputSummaryLabel");
    outputSummaryLabel_->setTextFormat(Qt::PlainText);
    outputSummaryLabel_->setWordWrap(true);
    outputSummaryLabel_->hide();
    layout->addWidget(outputSummaryLabel_);

    auto *roomContent = new QWidget(content);
    roomForm_ = new QFormLayout(roomContent);
    roomForm_->setSpacing(8);
    roomSection_ = new CollapsibleSection(QStringLiteral("room"), QStringLiteral("Room settings"),
                                          roomContent, true, content);
    layout->addWidget(roomSection_);

    auto *audioContent = new QWidget(content);
    audioForm_ = new QFormLayout(audioContent);
    audioForm_->setSpacing(8);
    audioSection_ = new CollapsibleSection(QStringLiteral("audio"), QStringLiteral("Audio"),
                                           audioContent, false, content);
    layout->addWidget(audioSection_);

    auto *encodingContent = new QWidget(content);
    encodingForm_ = new QFormLayout(encodingContent);
    encodingForm_->setSpacing(8);
    encodingSection_ = new CollapsibleSection(QStringLiteral("encoding"),
                                              QStringLiteral("Encoding"), encodingContent, true,
                                              content);
    layout->addWidget(encodingSection_);
    buildQualityChipRow(encodingContent, encodingForm_);

    auto *advancedContent = new QWidget(content);
    auto *advancedForm = advancedForm_ = new QFormLayout(advancedContent);
    advancedForm->setSpacing(8);
    advancedSection_ = new CollapsibleSection(QStringLiteral("advanced"),
                                              QStringLiteral("Advanced"), advancedContent, false,
                                              content);
    layout->addWidget(advancedSection_);

    auto *liveTweaksContent = new QWidget(content);
    liveTweaksForm_ = new QFormLayout(liveTweaksContent);
    liveTweaksForm_->setSpacing(8);
    liveTweaksForm_->setFieldGrowthPolicy(QFormLayout::FieldsStayAtSizeHint);
    liveTweaksSection_ = new CollapsibleSection(QStringLiteral("liveTweaks"),
                                                QStringLiteral("Live Tweaks"), liveTweaksContent,
                                                true, content);
    layout->addWidget(liveTweaksSection_);

    outputSelect_ = new QComboBox(advancedContent);
    outputSelect_->setObjectName("outputSelect");
    outputSelect_->setAccessibleName("Output destination");
    outputSelect_->addItem("VDO.Ninja (default)", "vdo");
    outputSelect_->addItem("WHIP", "whip");
    outputSelect_->addItem("SRT (caller)", "srt");
    outputSelect_->addItem("RTMP / RTMPS", "rtmp");
    outputSelect_->addItem("RTSP / VRChat (TCP)", "rtsp");
    outputSelect_->addItem("RTSP (UDP)", "rtsp-udp");
    outputSelect_->addItem("UDP / MPEG-TS (LAN)", "udp");
    outputSelect_->addItem("RIST", "rist");
    installComboWheelGuard(outputSelect_);
    advancedForm->addRow("Output", outputSelect_);

    outputPanel_ = new QWidget(advancedContent);
    outputPanel_->setObjectName("outputPanel");
    outputForm_ = new QFormLayout(outputPanel_);
    outputForm_->setContentsMargins(12, 0, 0, 0);
    outputUrlInput_ = new QLineEdit(outputPanel_);
    outputUrlInput_->setObjectName("outputUrlInput");
    outputUrlInput_->setAccessibleName("Output URL");
    outputForm_->addRow("Server URL", outputUrlInput_);
    outputSecretInput_ = new QLineEdit(outputPanel_);
    outputSecretInput_->setObjectName("outputSecretInput");
    outputSecretInput_->setAccessibleName("Output credential");
    outputSecretLabel_ = new QLabel("Bearer token", outputPanel_);
    auto *outputSecretRow = wrapSensitiveLineEdit(outputSecretInput_, &outputSecretRevealButton_, "output credential", outputPanel_);
    outputForm_->addRow(outputSecretLabel_, outputSecretRow ? outputSecretRow : outputSecretInput_);
    outputStreamIdInput_ = new QLineEdit(outputPanel_);
    outputStreamIdInput_->setObjectName("outputStreamIdInput");
    outputStreamIdInput_->setPlaceholderText("Optional, supplied by the receiver");
    outputForm_->addRow("Stream ID", outputStreamIdInput_);
    outputLatencySpin_ = new QSpinBox(outputPanel_);
    outputLatencySpin_->setObjectName("outputLatencySpin");
    outputLatencySpin_->setRange(20, 8000);
    outputLatencySpin_->setValue(200);
    outputLatencySpin_->setSuffix(" ms");
    installSpinWheelGuard(outputLatencySpin_);
    outputForm_->addRow("SRT latency", outputLatencySpin_);
    outputHelp_ = new QLabel(outputPanel_);
    outputHelp_->setWordWrap(true);
    outputForm_->addRow(outputHelp_);
    advancedForm->addRow(outputPanel_);
    outputPanel_->hide();

    roomInput_ = new QLineEdit(roomContent);
    roomInput_->setObjectName("roomInput");
    roomInput_->setPlaceholderText("Room ID (optional)");
    roomInput_->setToolTip(
        "Room mode can route non-scene viewers to a lower-quality tier for bandwidth compatibility. Use the room-quality toggle below to disable that behavior.");
    roomForm_->addRow("Room", roomInput_);

    labelInput_ = new QLineEdit(roomContent);
    labelInput_->setObjectName("streamLabelInput");
    labelInput_->setPlaceholderText("Stream label (optional)");
    roomForm_->addRow("Label", labelInput_);
    connect(labelInput_, &QLineEdit::textChanged, this, [this]() {
        emit titleContextChanged(deps_.slot);
    });

    resolutionGatingLabel_ = new QLabel(encodingContent);
    resolutionGatingLabel_->setObjectName("resolutionGatingLabel");
    resolutionGatingLabel_->setText(
        QStringLiteral("H.264 cannot pack 1440p/4K — switch to HEVC or AV1 for higher resolutions."));
    resolutionGatingLabel_->setWordWrap(true);
    resolutionGatingLabel_->setStyleSheet(
        QStringLiteral("QLabel { color: #ffcc33; font-weight: 600; }"));
    resolutionGatingLabel_->setVisible(false);
    encodingForm_->addRow(resolutionGatingLabel_);

    resolutionSelect_ = new QComboBox(encodingContent);
    resolutionSelect_->setObjectName("resolutionSelect");
    resolutionSelect_->setAccessibleName("Stream resolution");
    resolutionSelect_->setEditable(false);
    resolutionSelect_->setInsertPolicy(QComboBox::NoInsert);
    resolutionSelect_->setToolTip("Fixed stream resolutions. Higher resolutions need more encoder capacity, and H.264 cannot encode a packed frame wider or taller than 4096 pixels.");
    resolutionSelect_->addItem("3840x2160", QVariant("3840x2160"));
    resolutionSelect_->addItem("2560x1440", QVariant("2560x1440"));
    resolutionSelect_->addItem("1920x1080", QVariant("1920x1080"));
    resolutionSelect_->addItem("1280x720", QVariant("1280x720"));
    resolutionSelect_->addItem("960x540", QVariant("960x540"));
    resolutionSelect_->addItem("1080x1920", QVariant("1080x1920"));
    resolutionSelect_->addItem("720x1280", QVariant("720x1280"));
    resolutionSelect_->setCurrentIndex(resolutionSelect_->findData("1920x1080"));
    installComboWheelGuard(resolutionSelect_);
    encodingForm_->addRow("Resolution", resolutionSelect_);

    fpsSelect_ = new QComboBox(encodingContent);
    fpsSelect_->setObjectName("fpsSelect");
    fpsSelect_->addItem("60", QVariant(60));
    fpsSelect_->addItem("30", QVariant(30));
    fpsSelect_->setCurrentIndex(fpsSelect_->findData(versus::defaults::VideoFps));
    installComboWheelGuard(fpsSelect_);
    encodingForm_->addRow("FPS", fpsSelect_);

    bitrateSelect_ = new QComboBox(encodingContent);
    bitrateSelect_->setObjectName("bitrateSelect");
    bitrateSelect_->addItem("Ultra (20000 kbps)", QVariant(20000));
    bitrateSelect_->addItem("High (12000 kbps)", QVariant(12000));
    bitrateSelect_->addItem("Medium (6000 kbps)", QVariant(6000));
    bitrateSelect_->addItem("Standard (4000 kbps)", QVariant(4000));
    bitrateSelect_->addItem("Low (3000 kbps)", QVariant(3000));
    bitrateSelect_->addItem("Economy (2500 kbps)", QVariant(2500));
    bitrateSelect_->addItem("Custom", QVariant(-1));
    bitrateSelect_->setCurrentIndex(bitrateSelect_->findData(versus::defaults::VideoBitrateKbps));
    installComboWheelGuard(bitrateSelect_);
    connect(bitrateSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &SendTab::onBitratePresetChanged);
    encodingForm_->addRow("Bitrate", bitrateSelect_);

    customBitrateSpin_ = new QSpinBox(encodingContent);
    customBitrateSpin_->setObjectName("customBitrateSpin");
    customBitrateSpin_->setRange(500, 50000);
    customBitrateSpin_->setValue(versus::defaults::VideoBitrateKbps);
    customBitrateSpin_->setSuffix(" kbps");
    customBitrateSpin_->setEnabled(false);
    installSpinWheelGuard(customBitrateSpin_);
    encodingForm_->addRow("Custom", customBitrateSpin_);
    setFormRowVisible(encodingForm_, customBitrateSpin_, false);

    viewerLimitSpin_ = new QSpinBox(roomContent);
    viewerLimitSpin_->setObjectName("viewerLimitSpin");
    viewerLimitSpin_->setRange(1, 50);
    viewerLimitSpin_->setValue(10);
    viewerLimitSpin_->setSuffix(" viewers");
    installSpinWheelGuard(viewerLimitSpin_);
    roomForm_->addRow("Max Viewers", viewerLimitSpin_);

    auto *roomQualityField = new QWidget(roomContent);
    auto *roomQualityLayout = new QVBoxLayout(roomQualityField);
    roomQualityLayout->setContentsMargins(0, 0, 0, 0);
    roomQualityLayout->setSpacing(2);

    roomModeLqCheck_ = new QCheckBox("Use 640x360 for room guests/directors/viewers", roomQualityField);
    roomModeLqCheck_->setObjectName("roomModeLqCheck");
    roomModeLqCheck_->setChecked(true);
    roomModeLqCheck_->setToolTip(
        "Enabled: non-scene room peers use the low-quality 640x360 tier. Disabled: room peers stay on the full-resolution HQ path.");
    roomQualityLayout->addWidget(roomModeLqCheck_);

    roomModeLqAvailabilityLabel_ = new QLabel(
        "Room Quality is unavailable with this codec. Select H.264 to use it.",
        roomQualityField);
    roomModeLqAvailabilityLabel_->setObjectName("roomModeLqAvailabilityLabel");
    roomModeLqAvailabilityLabel_->setWordWrap(true);
    roomModeLqAvailabilityLabel_->setContentsMargins(0, 0, 0, 0);
    roomModeLqAvailabilityLabel_->setStyleSheet(QString("color: %1; font-size: 11px;").arg(COLOR_TEXT_DIM));
    roomModeLqAvailabilityLabel_->setAccessibleName("Room Quality unavailable. H.264 is required.");
    roomModeLqAvailabilityLabel_->setAccessibleDescription(
        "Your saved Room Quality preference will be restored when H.264 is selected.");
    roomModeLqAvailabilityLabel_->setBuddy(roomModeLqCheck_);
    roomModeLqAvailabilityLabel_->hide();
    roomQualityLayout->addWidget(roomModeLqAvailabilityLabel_);
    roomForm_->addRow("Room Quality", roomQualityField);

    iceModeSelect_ = new QComboBox(roomContent);
    iceModeSelect_->setObjectName("iceModeSelect");
    iceModeSelect_->addItem("Auto with TURN fallback (Recommended)", QVariant("all"));
    iceModeSelect_->addItem("Direct STUN", QVariant("stun-only"));
    iceModeSelect_->addItem("Relay Only", QVariant("relay"));
    iceModeSelect_->addItem("Host Only (LAN)", QVariant("host-only"));
    iceModeSelect_->setToolTip(
        "Auto allows host, STUN/direct, and TURN relay candidates. ICE selects the working path automatically.");
    installComboWheelGuard(iceModeSelect_);
    roomForm_->addRow("ICE Mode", iceModeSelect_);

    audioSourceSelect_ = new QComboBox(audioContent);
    audioSourceSelect_->setObjectName("audioSourceSelect");
    audioSourceSelect_->addItem("Selected window/app audio", QVariant("selected-window"));
    audioSourceSelect_->addItem("Default output mix", QVariant("default-output"));
    audioSourceSelect_->addItem("Communications output (VOIP)", QVariant("communications-output"));
    audioSourceSelect_->addItem("Selected microphone/input", QVariant("default-microphone"));
    audioSourceSelect_->addItem("No audio", QVariant("none"));
    audioSourceSelect_->setToolTip(
        "Use Communications output for VOIP-style games, or Selected microphone/input for the device chosen above.");
    installComboWheelGuard(audioSourceSelect_);
    audioForm_->addRow("Audio Source", audioSourceSelect_);

    audioEncodingToggle_ = new QCheckBox("Audio encoding", audioContent);
    audioEncodingToggle_->setObjectName("audioEncodingToggle");
    audioEncodingToggle_->setToolTip("Expand optional codec, bitrate and channel settings.");
    audioForm_->addRow(audioEncodingToggle_);
    audioEncodingPanel_ = new QWidget(audioContent);
    audioEncodingPanel_->setObjectName("audioEncodingPanel");
    auto *audioEncodingForm = audioEncodingForm_ = new QFormLayout(audioEncodingPanel_);
    audioEncodingForm->setContentsMargins(12, 0, 0, 0);
    audioForm_->addRow(audioEncodingPanel_);
    audioEncodingPanel_->hide();
    connect(audioEncodingToggle_, &QCheckBox::toggled, audioEncodingPanel_, &QWidget::setVisible);

    audioCodecSelect_ = new QComboBox(audioEncodingPanel_);
    audioCodecSelect_->setObjectName("audioCodecSelect");
    audioCodecSelect_->addItem("Opus (48 kHz)", "opus");
    audioCodecSelect_->addItem("PCM (experimental)", "pcm");
    installComboWheelGuard(audioCodecSelect_);
    audioEncodingForm->addRow("Codec", audioCodecSelect_);
    audioEncodingNote_ = new QLabel(audioEncodingPanel_);
    audioEncodingNote_->setWordWrap(true);
    audioEncodingForm->addRow(audioEncodingNote_);

    audioBitrateSpin_ = new QSpinBox(audioEncodingPanel_);
    audioBitrateSpin_->setObjectName("audioBitrateSpin");
    audioBitrateSpin_->setRange(6, 510);
    audioBitrateSpin_->setValue(versus::defaults::AudioBitrateKbps);
    audioBitrateSpin_->setSuffix(" kbps");
    audioBitrateSpin_->setToolTip(
        "Total Opus bitrate for all channels, excluding network overhead. Lower values save bandwidth; "
        "higher values preserve more detail. Applies to all viewers on the next stream.");
    installSpinWheelGuard(audioBitrateSpin_);
    audioEncodingForm->addRow("Opus bitrate", audioBitrateSpin_);

    aacBitrateSpin_ = new QSpinBox(audioEncodingPanel_);
    aacBitrateSpin_->setObjectName("aacBitrateSpin");
    aacBitrateSpin_->setRange(32, 320);
    aacBitrateSpin_->setValue(versus::defaults::AudioBitrateKbps);
    aacBitrateSpin_->setSuffix(" kbps");
    installSpinWheelGuard(aacBitrateSpin_);
    audioEncodingForm->addRow("AAC bitrate", aacBitrateSpin_);
    audioEncodingForm->setRowVisible(aacBitrateSpin_, false);

    audioChannelsSelect_ = new QComboBox(audioEncodingPanel_);
    audioChannelsSelect_->setObjectName("audioChannelsSelect");
    audioChannelsSelect_->addItem("Stereo (2 channels)", 2);
    audioChannelsSelect_->addItem("Mono (1 channel)", 1);
    audioChannelsSelect_->addItem("6 channels (experimental)", 6);
    audioChannelsSelect_->setToolTip(
        "Stereo preserves left/right separation. Mono combines both channels. "
        "Six-channel mode preserves the first six device channels; missing channels are silent.");
    installComboWheelGuard(audioChannelsSelect_);
    audioEncodingForm->addRow("Channels", audioChannelsSelect_);

    audioRedCheck_ = new QCheckBox("Packet-loss protection (RED, experimental)", audioEncodingPanel_);
    audioRedCheck_->setObjectName("audioRedCheck");
    audioRedCheck_->setToolTip("Repeats the previous Opus packet when it fits. Roughly doubles audio bandwidth.");
    audioEncodingForm->addRow(audioRedCheck_);
    connect(audioCodecSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &SendTab::updateAudioEncodingControls);
    connect(audioChannelsSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &SendTab::updateAudioEncodingControls);
    connect(audioBitrateSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, &SendTab::updateAudioEncodingControls);
    updateAudioEncodingControls();

    includeMicrophoneCheck_ = new QCheckBox("Also add microphone/input", audioContent);
    includeMicrophoneCheck_->setObjectName("includeMicrophoneCheck");
    includeMicrophoneCheck_->setChecked(false);
    includeMicrophoneCheck_->setToolTip(
        "Mixes the selected microphone/input into the selected audio source so game/app audio and the on-screen player's mic are sent together.");
    includeMicrophoneCheck_->hide();

    connect(microphoneDeviceSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        const bool enabled = microphoneDeviceSelect_->currentData().toString() != "none";
        includeMicrophoneCheck_->setChecked(enabled);
        if (!enabled && audioSourceSelect_->currentData().toString() == "default-microphone") {
            audioSourceSelect_->setCurrentIndex(audioSourceSelect_->findData("none"));
        }
        microphoneMuteButton_->setEnabled(enabled);
        refreshMuteButtons();
        refreshSelectedWindowPreview();
        savePersistedSettings();
    });
    connect(audioSourceSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        if (audioSourceSelect_->currentData().toString() == "default-microphone" &&
            microphoneDeviceSelect_->currentData().toString() == "none") {
            microphoneDeviceSelect_->setCurrentIndex(microphoneDeviceSelect_->findData(QString()));
        }
        refreshMuteButtons();
    });

    primaryAudioGainSpin_ = new QSpinBox(audioContent);
    primaryAudioGainSpin_->setObjectName("primaryAudioGainSpin");
    primaryAudioGainSpin_->setRange(0, 200);
    primaryAudioGainSpin_->setValue(100);
    primaryAudioGainSpin_->setSuffix("%");
    primaryAudioGainSpin_->setToolTip("Applies gain to the selected game/app audio before mixing.");
    installSpinWheelGuard(primaryAudioGainSpin_);
    audioForm_->addRow("Game Audio Gain", primaryAudioGainSpin_);

    microphoneAudioGainSpin_ = new QSpinBox(audioContent);
    microphoneAudioGainSpin_->setObjectName("microphoneAudioGainSpin");
    microphoneAudioGainSpin_->setRange(0, 200);
    microphoneAudioGainSpin_->setValue(100);
    microphoneAudioGainSpin_->setSuffix("%");
    microphoneAudioGainSpin_->setToolTip("Applies gain to the added microphone/input before mixing.");
    installSpinWheelGuard(microphoneAudioGainSpin_);
    audioForm_->addRow("Mic Gain", microphoneAudioGainSpin_);

    audioLimiterCheck_ = new QCheckBox("Limit mixed output", audioContent);
    audioLimiterCheck_->setObjectName("audioLimiterCheck");
    audioLimiterCheck_->setChecked(true);
    audioLimiterCheck_->setToolTip("Soft-limits combined game/app and microphone audio before Opus encoding.");
    audioForm_->addRow("Audio Limiter", audioLimiterCheck_);

    remoteControlCheck_ = new QCheckBox("Enable director control via data channel", advancedContent);
    remoteControlCheck_->setObjectName("remoteControlCheck");
    remoteControlCheck_->setChecked(false);
    remoteControlCheck_->setToolTip(
        "Allows a trusted VDO.Ninja director to request bitrate or resolution changes over the data channel while you are live.");
    advancedForm->addRow("Remote Control", remoteControlCheck_);

    remoteControlTokenInput_ = new QLineEdit(advancedContent);
    remoteControlTokenInput_->setObjectName("remoteControlTokenInput");
    remoteControlTokenInput_->setPlaceholderText("Optional token (defaults to password or stream ID)");
    remoteControlTokenInput_->setEnabled(false);
    if (auto *remoteTokenRow = wrapSensitiveLineEdit(remoteControlTokenInput_, &remoteControlTokenRevealButton_, "control token", advancedContent)) {
        if (remoteControlTokenRevealButton_) {
            remoteControlTokenRevealButton_->setObjectName("remoteControlTokenRevealButton");
            remoteControlTokenRevealButton_->setEnabled(false);
        }
        advancedForm->addRow("Control Token", remoteTokenRow);
    } else {
        advancedForm->addRow("Control Token", remoteControlTokenInput_);
    }
    connect(remoteControlCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (remoteControlTokenInput_) remoteControlTokenInput_->setEnabled(checked);
        setSensitiveRevealEnabled(remoteControlTokenInput_, remoteControlTokenRevealButton_, checked, "control token");
    });

    encoderSelect_ = new QComboBox(encodingContent);
    encoderSelect_->setObjectName("encoderSelect");
    encoderSelect_->addItem("Auto (Hardware, then Software)", QVariant("auto"));
    encoderSelect_->addItem("NVIDIA NVENC", QVariant("nvenc"));
    encoderSelect_->addItem("FFmpeg NVENC (Advanced)", QVariant("ffmpeg_nvenc"));
    encoderSelect_->addItem("Intel Quick Sync", QVariant("qsv"));
    encoderSelect_->addItem("AMD AMF", QVariant("amf"));
    encoderSelect_->addItem("Software", QVariant("software"));
    installComboWheelGuard(encoderSelect_);
    encodingForm_->addRow("Encoder", encoderSelect_);

    codecSelect_ = new QComboBox(encodingContent);
    codecSelect_->setObjectName("codecSelect");
    codecSelect_->addItem("AV1 (experimental, auto fallback)", QVariant("av1"));
    codecSelect_->addItem("H.264 (compatibility)", QVariant("h264"));
    codecSelect_->addItem("VP9 (legacy, keep off)", QVariant("vp9"));
    codecSelect_->addItem("HEVC (experimental; needs an H.265 viewer)", QVariant("h265"));
    installComboWheelGuard(codecSelect_);
    encodingForm_->addRow("Video Codec", codecSelect_);

    autoCodecFallbackCheck_ = new QCheckBox("Auto-fallback codec for incompatible viewers (AV1 -> HEVC -> H.264)", encodingContent);
    autoCodecFallbackCheck_->setObjectName("autoCodecFallbackCheck");
    autoCodecFallbackCheck_->setChecked(true);
    autoCodecFallbackCheck_->setToolTip(
        "When enabled, if a viewer rejects AV1 or HEVC video, this sender steps down along AV1 -> HEVC -> H.264 automatically. "
        "Uncheck to keep this sender strictly on the selected codec.");
    encodingForm_->addRow("Codec Fallback", autoCodecFallbackCheck_);

    codecNote_ = new QLabel(
        "OBS Studio's Browser Source cannot receive H.265 before OBS 33.0. On older OBS the viewer rejects it "
        "and Spout Put falls back to H.264 automatically.",
        encodingContent);
    codecNote_->setObjectName("codecNote");
    codecNote_->setWordWrap(true);
    codecNote_->setContentsMargins(0, 0, 0, 0);
    codecNote_->setStyleSheet(QString("color: %1; font-size: 11px;").arg(COLOR_TEXT_DIM));
    codecNote_->hide();
    encodingForm_->addRow(codecNote_);

    alphaWorkflowCheck_ = new QCheckBox("Enable alpha workflow (experimental)", encodingContent);
    alphaWorkflowCheck_->setObjectName("alphaWorkflowCheck");
    alphaWorkflowCheck_->setChecked(false);
    alphaWorkflowCheck_->setEnabled(false);
    encodingForm_->addRow("Alpha", alphaWorkflowCheck_);

    alphaPackingSelect_ = new QComboBox(encodingContent);
    alphaPackingSelect_->setObjectName("alphaPackingSelect");
    alphaPackingSelect_->addItem("Off", QVariant("none"));
    alphaPackingSelect_->addItem(
        "Side-by-side horizontal (2x width, unpack at receiver)",
        QVariant("side-by-side-horizontal"));
    alphaPackingSelect_->setToolTip(alphaPackingTooltipFor(false));
    installComboWheelGuard(alphaPackingSelect_);
    encodingForm_->addRow("Alpha Packing", alphaPackingSelect_);

    packedBitrateAutoScaleCheck_ = new QCheckBox("Auto-scale bitrate for packed mode (1.5x)", encodingContent);
    packedBitrateAutoScaleCheck_->setObjectName("packedBitrateAutoScaleCheck");
    packedBitrateAutoScaleCheck_->setChecked(false);
    packedBitrateAutoScaleCheck_->setEnabled(false);
    packedBitrateAutoScaleCheck_->setToolTip(packedBitrateAutoScaleTooltip());
    encodingForm_->addRow("Packed Bitrate", packedBitrateAutoScaleCheck_);

    packedAlphaShoulderClampCheck_ = new QCheckBox(
        "Repair packed mask shoulder dimming (single particle layer)", liveTweaksContent);
    packedAlphaShoulderClampCheck_->setObjectName("packedAlphaShoulderClampCheck");
    packedAlphaShoulderClampCheck_->setChecked(false);
    packedAlphaShoulderClampCheck_->setEnabled(false);
    packedAlphaShoulderClampCheck_->setToolTip(
        "Restores full opacity for ONE translucent particle layer drawn over an opaque avatar by "
        "remapping packed alpha mask values [0, 188] -> [0, 255]. Stacked translucent layers still "
        "erode, and every legitimate alpha of 188 or more is forced fully opaque, so genuinely "
        "translucent content (glasses, fabric) brightens. Opt-in and off by default; takes effect "
        "live while packing is on.");
    liveTweaksForm_->addRow("Mask Shoulder", packedAlphaShoulderClampCheck_);
    connect(packedAlphaShoulderClampCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (deps_.supervisor && deps_.supervisor->workerRunning(deps_.slot)) {
            deps_.supervisor->setShoulderClamp(deps_.slot, checked);
        }
        if (deps_.testCore) {
            deps_.testCore->setPackedAlphaShoulderClampEnabled(checked);
        }
    });

    alphaBackgroundModeSelect_ = new QComboBox(encodingContent);
    alphaBackgroundModeSelect_->setObjectName("alphaBackgroundModeSelect");
    alphaBackgroundModeSelect_->addItem("No background fill", QVariant("none"));
    alphaBackgroundModeSelect_->addItem("Chroma background", QVariant("chroma"));
    alphaBackgroundModeSelect_->addItem("Opaque background", QVariant("opaque"));
    alphaBackgroundModeSelect_->setToolTip(
        "Composites transparent BGRA/Spout2 pixels over a solid color before encoding. "
        "Use chroma background with H.264/NVENC when true VP9 alpha is too CPU-heavy.");
    installComboWheelGuard(alphaBackgroundModeSelect_);
    encodingForm_->addRow("Alpha Background", alphaBackgroundModeSelect_);

    alphaBackgroundColorButton_ = new QPushButton(encodingContent);
    alphaBackgroundColorButton_->setObjectName("alphaBackgroundColorButton");
    alphaBackgroundColorButton_->setToolTip(alphaBackgroundColorTooltip());
    alphaBackgroundColorButton_->setMinimumHeight(34);
    updateAlphaBackgroundColorButton();
    connect(alphaBackgroundColorButton_, &QPushButton::clicked, this, &SendTab::chooseAlphaBackgroundColor);
    encodingForm_->addRow("Background Color", alphaBackgroundColorButton_);

    ffmpegPathInput_ = new QLineEdit(encodingContent);
    ffmpegPathInput_->setObjectName("ffmpegPathInput");
    ffmpegPathInput_->setPlaceholderText("Optional ffmpeg path (auto-discovered if empty)");
    ffmpegPathInput_->setEnabled(false);
    encodingForm_->addRow("FFmpeg Path", ffmpegPathInput_);

    ffmpegStatusLabel_ = new QLabel(encodingContent);
    ffmpegStatusLabel_->setObjectName("ffmpegStatusLabel");
    ffmpegStatusLabel_->setTextFormat(Qt::PlainText);
    ffmpegStatusLabel_->setWordWrap(true);
    ffmpegStatusLabel_->setStyleSheet(QString("color: %1; font-size: 11px;").arg(COLOR_TEXT_DIM));
    encodingForm_->addRow("FFmpeg Status", ffmpegStatusLabel_);

    ffmpegOptionsInput_ = new QLineEdit(encodingContent);
    ffmpegOptionsInput_->setObjectName("ffmpegOptionsInput");
    ffmpegOptionsInput_->setPlaceholderText("Optional FFmpeg options (for example: -threads 6 or -preset p4)");
    ffmpegOptionsInput_->setToolTip(
        "Advanced FFmpeg output options are preserved where safe.");
    ffmpegOptionsInput_->setEnabled(false);
    encodingForm_->addRow("FFmpeg Options", ffmpegOptionsInput_);

    connect(encoderSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) { syncCodecUiState(); });
    connect(codecSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        syncCodecUiState();
        updateResolutionGating();
    });
    connect(alphaBackgroundModeSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) { syncCodecUiState(); });
    connect(alphaPackingSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        if (!loadingPersistedSettings_ && alphaPackingSupportedForSource() && alphaPackingSelect_) {
            alphaPackingPreference_ = alphaPackingSelect_->currentData().toString();
        }
        syncCodecUiState();
        updateResolutionGating();
    });
    connect(packedBitrateAutoScaleCheck_, &QCheckBox::toggled, this, [this](bool) { syncCodecUiState(); });
    connect(alphaWorkflowCheck_, &QCheckBox::toggled, this, [this](bool) { syncCodecUiState(); });
    connect(ffmpegPathInput_, &QLineEdit::textChanged, this, [this]() { refreshFfmpegStatus(); });
    connect(outputSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &SendTab::switchOutputProtocol);
    connect(outputUrlInput_, &QLineEdit::textChanged, this, &SendTab::updateOutputControls);

    encoderStatusLabel_ = new QLabel("Active Encoder: (not streaming)", content);
    encoderStatusLabel_->setObjectName("encoderStatusLabel");
    encoderStatusLabel_->setStyleSheet(QString("color: %1; font-size: 11px;").arg(COLOR_TEXT_DIM));
    layout->addWidget(encoderStatusLabel_);

    sendPacingCheck_ = new QCheckBox("Smooth bursts on long-haul links", liveTweaksContent);
    sendPacingCheck_->setObjectName("sendPacingCheck");
    sendPacingCheck_->setChecked(false);
    sendPacingCheck_->setToolTip(sendPacingTooltip());
    liveTweaksForm_->addRow("Pace outgoing", sendPacingCheck_);

    sendPacingQueueSpin_ = new QSpinBox(liveTweaksContent);
    sendPacingQueueSpin_->setObjectName("sendPacingQueueSpin");
    sendPacingQueueSpin_->setRange(
        5, static_cast<int>(versus::webrtc::kSendPacingMaxQueueSeconds * 1000.0) * 10);
    sendPacingQueueSpin_->setValue(static_cast<int>(versus::webrtc::kSendPacingMaxQueueSeconds * 1000.0));
    sendPacingQueueSpin_->setSuffix(" ms");
    sendPacingQueueSpin_->setMaximumWidth(140);
    sendPacingQueueSpin_->setToolTip(sendPacingQueueTooltip());
    sendPacingQueueSpin_->setAccessibleName("Send buffer length");
    installSpinWheelGuard(sendPacingQueueSpin_);
    liveTweaksForm_->addRow("Send buffer length", sendPacingQueueSpin_);

    // Wire live-pacing updates unconditionally so --temporary-settings keeps them working.
    connect(sendPacingCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        sendPacingPreference_ = checked;
        if (deps_.supervisor && deps_.supervisor->workerRunning(deps_.slot)) {
            deps_.supervisor->setSendPacing(deps_.slot, checked, sendPacingQueueMsPreference_);
        }
        if (deps_.testCore) {
            deps_.testCore->setSendPacingEnabled(checked);
        }
    });
    connect(sendPacingQueueSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int queueMs) {
        sendPacingQueueMsPreference_ = queueMs;
        if (deps_.supervisor && deps_.supervisor->workerRunning(deps_.slot)) {
            deps_.supervisor->setSendPacing(deps_.slot, sendPacingPreference_, queueMs);
        }
        if (deps_.testCore) {
            deps_.testCore->setSendPacingMaxQueueMs(queueMs);
        }
    });

    liveBitrateCurrentLabel_ = new QLabel("-", liveTweaksContent);
    liveBitrateCurrentLabel_->setObjectName("liveBitrateCurrentLabel");
    liveBitrateCurrentLabel_->setStyleSheet(QString("color: %1; font-weight: 600;").arg(COLOR_TEXT));
    liveTweaksForm_->addRow("Current Bitrate", liveBitrateCurrentLabel_);

    liveBitrateSpin_ = new QSpinBox(liveTweaksContent);
    liveBitrateSpin_->setObjectName("liveBitrateSpin");
    liveBitrateSpin_->setRange(500, 50000);
    liveBitrateSpin_->setSuffix(" kbps");
    liveBitrateSpin_->setMaximumWidth(120);
    liveBitrateSpin_->setEnabled(false);
    liveBitrateSpin_->setToolTip(
        "Applies a new bitrate to the running encoder. The in-process Media Foundation "
        "encoder takes it immediately; the external FFmpeg child has no live bitrate control "
        "and may ignore it.");
    installSpinWheelGuard(liveBitrateSpin_);

    liveBitrateApplyButton_ = new QPushButton("Apply", liveTweaksContent);
    liveBitrateApplyButton_->setObjectName("liveBitrateApplyButton");
    liveBitrateApplyButton_->setFixedWidth(72);
    liveBitrateApplyButton_->setEnabled(false);
    liveBitrateApplyButton_->setToolTip("Apply the entered bitrate to the running encoder.");
    auto *liveBitrateRow = new QHBoxLayout();
    liveBitrateRow->setContentsMargins(0, 0, 0, 0);
    liveBitrateRow->addWidget(liveBitrateSpin_);
    liveBitrateRow->addWidget(liveBitrateApplyButton_);
    liveBitrateRow->addStretch(1);
    liveTweaksForm_->addRow("Set Bitrate", liveBitrateRow);
    connect(liveBitrateApplyButton_, &QPushButton::clicked, this, [this]() {
        applyLiveBitrate(liveBitrateSpin_ ? liveBitrateSpin_->value() : 0);
    });

    syncCodecUiState();
    updateOutputControls();
    updateResolutionGating();

    goLiveWidget_ = new QWidget(content);
    goLiveWidget_->setObjectName("goLiveSection");
    auto *goLiveAreaLayout = new QVBoxLayout(goLiveWidget_);
    goLiveAreaLayout->setContentsMargins(0, 0, 0, 0);
    goLiveAreaLayout->setSpacing(6);
    goingLiveAsLabel_ = new QLabel(goLiveWidget_);
    goingLiveAsLabel_->setObjectName("goingLiveAsLabel");
    goingLiveAsLabel_->setAlignment(Qt::AlignCenter);
    goingLiveAsLabel_->setWordWrap(true);
    goingLiveAsLabel_->setStyleSheet(QString("color: %1;").arg(COLOR_TEXT_DIM));
    goLiveAreaLayout->addWidget(goingLiveAsLabel_);

    auto *buttonLayout = new QHBoxLayout();
    auto *leftBalance = new QWidget(goLiveWidget_);
    leftBalance->setObjectName("goLiveLeftBalance");
    leftBalance->setFixedWidth(0);
    buttonLayout->addWidget(leftBalance);
    buttonLayout->addStretch(1);

    goLiveButton_ = new QPushButton("GO LIVE", goLiveWidget_);
    goLiveButton_->setObjectName("goLiveButton");
    goLiveButton_->setAccessibleName("Go live");
    goLiveButton_->setFixedSize(200, 50);
    goLiveButton_->setEnabled(false);
    updateGoLiveButton();
    connect(goLiveButton_, &QPushButton::clicked, this, &SendTab::onGoLiveClicked);
    buttonLayout->addWidget(goLiveButton_);
    buttonLayout->addStretch(1);
    goLiveAreaLayout->addLayout(buttonLayout);

    statusLabel_ = new QLabel("Select a window to capture", content);
    statusLabel_->setTextFormat(Qt::PlainText);
    statusLabel_->setObjectName("statusLabel");
    statusLabel_->setAlignment(Qt::AlignCenter);
    statusLabel_->setWordWrap(true);
    statusLabel_->setStyleSheet(QString("color: %1;").arg(COLOR_TEXT_DIM));

    auto *healthLayout = new QGridLayout();
    healthLayout->setHorizontalSpacing(12);
    healthLayout->setVerticalSpacing(4);
    auto *healthTitle = new QLabel("Connection Health", content);
    healthTitle->setStyleSheet(QString("color: %1; font-weight: 600;").arg(COLOR_TEXT));
    healthLayout->addWidget(healthTitle, 0, 0, 1, 2);

    connectionHealthLabel_ = new QLabel("ICE: - | Selected path: - | Peers: 0", content);
    connectionHealthLabel_->setObjectName("connectionHealthLabel");
    connectionHealthLabel_->setStyleSheet(QString("color: %1;").arg(COLOR_TEXT_DIM));
    connectionHealthLabel_->setWordWrap(true);
    healthLayout->addWidget(connectionHealthLabel_, 1, 0, 1, 2);

    connectionMediaLabel_ = new QLabel("Codec: - | FPS: - | Resolution: - | Bitrate: -", content);
    connectionMediaLabel_->setObjectName("connectionMediaLabel");
    connectionMediaLabel_->setStyleSheet(QString("color: %1;").arg(COLOR_TEXT_DIM));
    connectionMediaLabel_->setWordWrap(true);
    healthLayout->addWidget(connectionMediaLabel_, 2, 0, 1, 2);

    systemResourceLabel_ = new QLabel("System: CPU - | RAM -", content);
    systemResourceLabel_->setObjectName("systemResourceLabel");
    systemResourceLabel_->setStyleSheet(QString("color: %1;").arg(COLOR_TEXT_DIM));
    systemResourceLabel_->setWordWrap(true);
    healthLayout->addWidget(systemResourceLabel_, 3, 0, 1, 2);

    connectionIssueLabel_ = new QLabel("Drops/encode/video/audio send: 0/0/0/0 | Last disconnect: none", content);
    connectionIssueLabel_->setObjectName("connectionIssueLabel");
    connectionIssueLabel_->setStyleSheet(QString("color: %1;").arg(COLOR_TEXT_DIM));
    connectionIssueLabel_->setWordWrap(true);
    healthLayout->addWidget(connectionIssueLabel_, 4, 0, 1, 2);

    auto *audioGrid = new QGridLayout();
    audioGrid->setHorizontalSpacing(10);
    audioGrid->setVerticalSpacing(5);
    auto *audioTitle = new QLabel("Audio Sources", content);
    audioTitle->setStyleSheet(QString("color: %1; font-weight: 600;").arg(COLOR_TEXT));
    audioGrid->addWidget(audioTitle, 0, 0, 1, 3);

    muteHeaderLabel_ = new QLabel("Mute", content);
    muteHeaderLabel_->setObjectName("audioMuteHeader");
    muteHeaderLabel_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    muteHeaderLabel_->setStyleSheet(QString("color: %1; font-weight: 600;").arg(COLOR_TEXT_DIM));
    muteHeaderLabel_->hide();
    audioGrid->addWidget(muteHeaderLabel_, 0, 3);

    auto makeAudioMeter = [content](const QString &objectName) {
        auto *meter = new QProgressBar(content);
        meter->setObjectName(objectName);
        const QString accessibleName = objectName == "audioMeter"
            ? QStringLiteral("Mixed output audio level")
            : (objectName == "primaryAudioMeter"
                ? QStringLiteral("Primary audio source level")
                : QStringLiteral("Microphone audio level"));
        meter->setAccessibleName(accessibleName);
        meter->setAccessibleDescription("Audio level from 0 to 100 percent.");
        meter->setRange(0, 100);
        meter->setValue(0);
        meter->setTextVisible(false);
        meter->setFixedHeight(10);
        meter->setStyleSheet(QString(
            "QProgressBar { border: 1px solid #2f4254; border-radius: 4px; background: #0d1620; }"
            "QProgressBar::chunk { background-color: %1; border-radius: 3px; }").arg(COLOR_ACCENT));
        return meter;
    };

    auto makeLevelLabel = [content](const QString &objectName) {
        auto *label = new QLabel("-inf dB", content);
        label->setObjectName(objectName);
        const QString accessibleName = objectName == "audioLevelLabel"
            ? QStringLiteral("Mixed output decibel level")
            : (objectName == "primaryAudioLevelLabel"
                ? QStringLiteral("Primary audio decibel level")
                : QStringLiteral("Microphone decibel level"));
        label->setAccessibleName(accessibleName);
        label->setStyleSheet(QString("color: %1;").arg(COLOR_TEXT_DIM));
        label->setMinimumWidth(70);
        label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        return label;
    };

    auto *mixedAudioLabel = new QLabel("Mixed output", content);
    mixedAudioLabel->setObjectName("mixedAudioSourceLabel");
    mixedAudioLabel->setStyleSheet(QString("color: %1;").arg(COLOR_TEXT_DIM));
    audioGrid->addWidget(mixedAudioLabel, 1, 0);
    audioMeter_ = makeAudioMeter("audioMeter");
    audioGrid->addWidget(audioMeter_, 1, 1);
    audioLevelLabel_ = makeLevelLabel("audioLevelLabel");
    audioGrid->addWidget(audioLevelLabel_, 1, 2);

    primaryAudioSourceLabel_ = new QLabel("Primary: -", content);
    primaryAudioSourceLabel_->setObjectName("primaryAudioSourceLabel");
    primaryAudioSourceLabel_->setStyleSheet(QString("color: %1;").arg(COLOR_TEXT_DIM));
    audioGrid->addWidget(primaryAudioSourceLabel_, 2, 0);
    primaryAudioMeter_ = makeAudioMeter("primaryAudioMeter");
    audioGrid->addWidget(primaryAudioMeter_, 2, 1);
    primaryAudioLevelLabel_ = makeLevelLabel("primaryAudioLevelLabel");
    audioGrid->addWidget(primaryAudioLevelLabel_, 2, 2);
    audioGrid->addWidget(primaryMuteButton_, 2, 3);

    microphoneAudioSourceLabel_ = new QLabel("Mic/input: Off", content);
    microphoneAudioSourceLabel_->setObjectName("microphoneAudioSourceLabel");
    microphoneAudioSourceLabel_->setStyleSheet(QString("color: %1;").arg(COLOR_TEXT_DIM));
    audioGrid->addWidget(microphoneAudioSourceLabel_, 3, 0);
    microphoneAudioMeter_ = makeAudioMeter("microphoneAudioMeter");
    audioGrid->addWidget(microphoneAudioMeter_, 3, 1);
    microphoneAudioLevelLabel_ = makeLevelLabel("microphoneAudioLevelLabel");
    audioGrid->addWidget(microphoneAudioLevelLabel_, 3, 2);
    audioGrid->addWidget(microphoneMuteButton_, 3, 3);

    audioGrid->setColumnStretch(1, 1);
    audioSourcesWidget_ = new QWidget(content);
    audioSourcesWidget_->setObjectName("audioSourcesSection");
    auto *audioSourcesLayout = new QVBoxLayout(audioSourcesWidget_);
    audioSourcesLayout->setContentsMargins(0, 0, 0, 0);
    audioSourcesLayout->addLayout(audioGrid);

    shareLabel_ = new QLabel("", content);
    shareLabel_->setObjectName("shareLinkLabel");
    shareLabel_->setAlignment(Qt::AlignCenter);
    shareLabel_->setTextInteractionFlags(Qt::TextBrowserInteraction);
    shareLabel_->setWordWrap(true);
    shareLabel_->setOpenExternalLinks(true);
    shareLabel_->setCursor(Qt::PointingHandCursor);
    shareSection_ = new QWidget(content);
    shareSection_->setObjectName("shareLinkSection");
    auto *shareSectionLayout = new QVBoxLayout(shareSection_);
    shareSectionLayout->setContentsMargins(0, 0, 0, 0);
    shareSectionLayout->setSpacing(4);
    shareSectionLayout->addWidget(shareLabel_);

    copyShareLinkButton_ = new QPushButton("Copy Link", goLiveWidget_);
    copyShareLinkButton_->setObjectName("shareCopyButton");
    copyShareLinkButton_->setAccessibleDescription(
        "Copies the viewer link for the current stream/room; available before going live.");
    copyShareLinkButton_->setToolTip("Copies the viewer link for the current stream/room. Works before going live.");
    copyShareLinkButton_->setEnabled(false);
    connect(copyShareLinkButton_, &QPushButton::clicked, this, &SendTab::copyShareLink);
    buttonLayout->addWidget(copyShareLinkButton_);

    openShareLinkButton_ = new QPushButton("Open Link", goLiveWidget_);
    openShareLinkButton_->setObjectName("shareOpenButton");
    openShareLinkButton_->setAccessibleDescription(
        "Opens a new sender link using room and password from the clipboard.");
    openShareLinkButton_->setToolTip("Opens a new VDO.Ninja sender link using the room and password copied from a collaborator.");
    openShareLinkButton_->setEnabled(false);
    connect(openShareLinkButton_, &QPushButton::clicked, this, &SendTab::openClipboardCollabLink);
    buttonLayout->addWidget(openShareLinkButton_);
    leftBalance->setFixedWidth(copyShareLinkButton_->sizeHint().width() +
                               openShareLinkButton_->sizeHint().width() + 12);

    shareStaleWarning_ = new QLabel(shareSection_);
    shareStaleWarning_->setObjectName("shareStaleWarning");
    shareStaleWarning_->setAlignment(Qt::AlignCenter);
    shareStaleWarning_->setWordWrap(true);
    shareStaleWarning_->setStyleSheet(QString("color: %1;").arg(COLOR_YELLOW));
    shareStaleWarning_->hide();
    shareSectionLayout->addWidget(shareStaleWarning_);

    shareLinkNotice_ = new QLabel(shareSection_);
    shareLinkNotice_->setObjectName("shareLinkNotice");
    shareLinkNotice_->setAlignment(Qt::AlignCenter);
    shareLinkNotice_->setWordWrap(true);
    shareLinkNotice_->setStyleSheet(QString("color: %1;").arg(COLOR_TEXT_DIM));
    shareLinkNotice_->hide();
    shareSectionLayout->addWidget(shareLinkNotice_);

    layout->addWidget(goLiveWidget_);
    layout->addWidget(shareSection_);

    shareLiveHint_ = new QLabel(
        QStringLiteral("Link hidden while live. Copy it from the File menu or tray (confirmation required)."),
        content);
    shareLiveHint_->setObjectName("shareLiveHint");
    shareLiveHint_->setAlignment(Qt::AlignCenter);
    shareLiveHint_->setWordWrap(true);
    shareLiveHint_->setStyleSheet(QString("color: %1; font-style: italic;").arg(COLOR_TEXT_DIM));
    shareLiveHint_->hide();
    layout->addWidget(shareLiveHint_);

    layout->addWidget(statusLabel_);
    layout->addWidget(audioSourcesWidget_);
    layout->addLayout(healthLayout);

    statsPanel_ = new StatsPanel(content);
    statsPanel_->setVisible(false);
    layout->addWidget(statsPanel_);
    resetOperatorHealthUi();

    layout->addStretch();

    setWidgetResizable(true);
    setFrameShape(QFrame::NoFrame);
    setWidget(content);

    ensureQualityDefaults();
    refreshConnectionPresetBar();
    refreshQualityPresetChips();
    updatePresetProvenance();
    updateShareLinkState();
    refreshMuteButtons();
    refreshLiveTweaks();
}

int SendTab::requiredContentWidth() const {
    QWidget *inner = widget();
    if (!inner) {
        return 0;
    }
    if (QLayout *l = inner->layout()) {
        l->activate();
    }
    const int contentMin = inner->minimumSizeHint().width();
    const int sbWidth = verticalScrollBar()
                            ? std::max(verticalScrollBar()->sizeHint().width(), 16)
                            : 16;
    return contentMin + sbWidth + frameWidth() * 2;
}

void SendTab::loadPersistedSettings() {
    if (!deps_.persistedSettingsEnabled) return;

    loadingPersistedSettings_ = true;
    preferredWindowAudioSource_ =
        readSetting("audio/windowSource", "selected-window").toString();

    if (streamIdInput_) {
        streamIdInput_->setText(sanitizeStreamTargetForUi(readSetting("stream/target").toString()));
    }
    if (roomInput_) roomInput_->setText(readSetting("stream/room").toString());
    if (passwordInput_) passwordInput_->setText(readSetting("stream/password").toString());
    if (labelInput_) labelInput_->setText(readSetting("stream/label").toString());
    if (customBitrateSpin_) {
        customBitrateSpin_->setValue(readSetting("video/customBitrateKbps", versus::defaults::VideoBitrateKbps).toInt());
    }
    if (viewerLimitSpin_) {
        viewerLimitSpin_->setValue(readSetting("stream/maxViewers", 10).toInt());
    }
    roomModeLqPreference_ = readSetting("stream/roomModeLqEnabled", true).toBool();
    if (remoteControlTokenInput_) remoteControlTokenInput_->setText(readSetting("control/token").toString());
    if (ffmpegPathInput_) ffmpegPathInput_->setText(readSetting("video/ffmpegPath").toString());
    if (ffmpegOptionsInput_) ffmpegOptionsInput_->setText(readSetting("video/ffmpegOptions").toString());
    if (includeMicrophoneCheck_) includeMicrophoneCheck_->setChecked(readSetting("audio/includeMicrophone", false).toBool());
    if (primaryAudioGainSpin_) primaryAudioGainSpin_->setValue(readSetting("audio/primaryGainPercent", 100).toInt());
    if (microphoneAudioGainSpin_) microphoneAudioGainSpin_->setValue(readSetting("audio/microphoneGainPercent", 100).toInt());
    if (audioLimiterCheck_) audioLimiterCheck_->setChecked(readSetting("audio/limiterEnabled", true).toBool());
    if (audioBitrateSpin_) {
        bool valid = false;
        const int bitrate = readSetting("audio/bitrateKbps", versus::defaults::AudioBitrateKbps).toInt(&valid);
        audioBitrateSpin_->setValue(valid && bitrate >= 6 && bitrate <= 510 ? bitrate : versus::defaults::AudioBitrateKbps);
    }
    restoreComboByData(audioChannelsSelect_, readSetting("audio/channels", 2));
    restoreComboByData(audioCodecSelect_, readSetting("audio/codec", "opus"));
    if (audioRedCheck_) audioRedCheck_->setChecked(readSetting("audio/red", true).toBool());
    if (audioEncodingToggle_) audioEncodingToggle_->setChecked(false);
    updateAudioEncodingControls();

    const auto savedResolution = canonicalResolution(readSetting("video/resolution", "1920x1080").toString());
    const QString restoredPreset = resolutionPresetFor(savedResolution);
    const bool resolutionFellBack = restoredPreset.isEmpty();
    if (resolutionSelect_) {
        restoreComboByData(resolutionSelect_, resolutionFellBack ? QStringLiteral("1920x1080") : restoredPreset);
        if (resolutionFellBack) {
            writeSetting("video/resolution", QStringLiteral("1920x1080"));
        }
    }
    restoreComboByData(fpsSelect_, readSetting("video/fps", versus::defaults::VideoFps));
    restoreComboByData(cameraResolutionSelect_, readSetting("camera/resolution", "1920x1080"));
    restoreComboByData(cameraFpsSelect_, readSetting("camera/fps", 30));
    restoreComboByData(bitrateSelect_, readSetting("video/bitratePresetKbps", versus::defaults::VideoBitrateKbps));
    restoreComboByData(iceModeSelect_, readSetting("network/iceMode", "all").toString());
    restoreComboByData(encoderSelect_, readSetting("video/encoderMode", "auto"));
    restoreComboByData(codecSelect_, readSetting("video/codec", "av1"));
    if (autoCodecFallbackCheck_) {
        autoCodecFallbackCheck_->setChecked(readSetting("video/autoCodecFallback", true).toBool());
    }
    restoreComboByData(sourceModeSelect_, readSetting("video/sourceMode", "window"));
    if (cameraOptionsPanel_ && sourceModeSelect_) {
        cameraOptionsPanel_->setVisible(sourceModeSelect_->currentData().toString() == "camera");
    }
    restoreComboByData(audioSourceSelect_, readSetting("audio/source", "selected-window"));
    if (sourceModeSelect_ && audioSourceSelect_) {
        const QString sourceMode = sourceModeSelect_->currentData().toString();
        const QString audioMode = audioSourceSelect_->currentData().toString();
        if ((sourceMode == "spout" || sourceMode == "camera") && audioMode == "selected-window") {
            restoreComboByData(audioSourceSelect_, QString("none"));
        }
        previousSourceMode_ = sourceMode;
        if (sourceMode == "window") {
            preferredWindowAudioSource_ = audioSourceSelect_->currentData().toString();
        }
    }

    const bool microphoneSelected =
        includeMicrophoneCheck_->isChecked() ||
        audioSourceSelect_->currentData().toString() == "default-microphone";
    refreshMicrophoneDevices(
        microphoneSelected ? readSetting("audio/microphoneDeviceId", "").toString() : QString("none"));
    microphoneMuteButton_->setChecked(readSetting("audio/microphoneMuted", false).toBool());
    microphoneMuteButton_->setEnabled(microphoneDeviceSelect_->currentData().toString() != "none");
    if (primaryMuteButton_) {
        primaryMuteButton_->setChecked(readSetting("audio/primaryMuted", false).toBool());
    }

    if (remoteControlCheck_) remoteControlCheck_->setChecked(readSetting("control/enabled", false).toBool());
    if (alphaWorkflowCheck_) alphaWorkflowCheck_->setChecked(readSetting("video/alphaWorkflow", false).toBool());
    if (alphaBackgroundModeSelect_) {
        restoreComboByData(alphaBackgroundModeSelect_, readSetting("video/alphaBackgroundMode", "none"));
    }
    alphaPackingPreference_ = readSetting("video/alphaPacking", "side-by-side-horizontal").toString();
    if (alphaPackingPreference_ != QStringLiteral("none") &&
        alphaPackingPreference_ != QStringLiteral("side-by-side-horizontal")) {
        alphaPackingPreference_ = QStringLiteral("side-by-side-horizontal");
    }
    if (alphaPackingSelect_) {
        QSignalBlocker blocker(alphaPackingSelect_);
        restoreComboByData(
            alphaPackingSelect_,
            alphaPackingSupportedForSource() ? alphaPackingPreference_ : QStringLiteral("none"));
    }
    if (packedBitrateAutoScaleCheck_) {
        packedBitrateAutoScaleCheck_->setChecked(readSetting("video/packedBitrateAutoScale", false).toBool());
    }
    if (packedAlphaShoulderClampCheck_) {
        const bool clampEnabled = readSetting("video/packedAlphaShoulderClamp", false).toBool();
        packedAlphaShoulderClampCheck_->setChecked(clampEnabled);
        if (deps_.testCore) deps_.testCore->setPackedAlphaShoulderClampEnabled(clampEnabled);
    }

    sendPacingPreference_ = readSetting("video/sendPacing", false).toBool();
    sendPacingQueueMsPreference_ = readSetting(
        "video/sendPacingQueueMs",
        static_cast<int>(versus::webrtc::kSendPacingMaxQueueSeconds * 1000.0)).toInt();
    if (sendPacingQueueSpin_) {
        sendPacingQueueSpin_->setValue(sendPacingQueueMsPreference_);
        sendPacingQueueMsPreference_ = sendPacingQueueSpin_->value();
    }
    if (deps_.testCore) {
        deps_.testCore->setSendPacingMaxQueueMs(sendPacingQueueMsPreference_);
        deps_.testCore->setSendPacingEnabled(sendPacingPreference_);
    }

    alphaBackgroundColor_ = QColor(readSetting("video/alphaBackgroundColor", "#00FF00").toString());
    if (!alphaBackgroundColor_.isValid()) alphaBackgroundColor_ = QColor(0, 255, 0);
    updateAlphaBackgroundColorButton();
    updateResolutionGating();

    onBitratePresetChanged(bitrateSelect_ ? bitrateSelect_->currentIndex() : 0);

    outputProfiles_.clear();
    const auto profiles = QJsonDocument::fromJson(presets::protectBytes(
        QByteArray::fromBase64(readSetting("output/profilesEncrypted").toByteArray()), true)).object();
    for (const auto &name : {QString("whip"), QString("srt"), QString("rtmp"), QString("rtsp"),
                              QString("rtsp-udp"), QString("udp"), QString("rist")}) {
        const auto stored = profiles.value(name).toObject();
        output::Config config;
        config.protocol = output::parseProtocol(name.toStdString());
        config.url = stored.value("url").toString().toStdString();
        config.bearerToken = stored.value("token").toString().toStdString();
        config.streamKey = stored.value("key").toString().toStdString();
        config.streamId = stored.value("streamId").toString().toStdString();
        config.passphrase = stored.value("passphrase").toString().toStdString();
        config.latencyMs = stored.value("latencyMs").toInt(200);
        config.aacBitrateKbps = stored.value("aacBitrateKbps").toInt(versus::defaults::AudioBitrateKbps);
        outputProfiles_.insert(name, config);
    }
    previousOutput_ = "vdo";
    {
        QSignalBlocker block(outputSelect_);
        restoreComboByData(outputSelect_, readSetting("output/protocol", "vdo"));
    }
    switchOutputProtocol();

    activeConnectionSlot_ = readSetting("ui/activeConnectionPreset", -1).toInt();
    activeQualityOverride_ = readSetting("ui/activeQualityOverride", -1).toInt();
    syncCodecUiState();
    ensureQualityDefaults();
    refreshConnectionPresetBar();
    refreshQualityPresetChips();
    updatePresetProvenance();
    updateShareLinkState();
    loadingPersistedSettings_ = false;
    resetOperatorHealthUi();
    refreshMuteButtons();
    refreshLiveTweaks();
    emit titleContextChanged(deps_.slot);
}

void SendTab::savePersistedSettings() {
    if (!deps_.persistedSettingsEnabled || loadingPersistedSettings_ || switchingOutput_) {
        return;
    }

    QSettings settings = presets::uiSettings();
    settings.setValue(settingsKey("ui/activeConnectionPreset"), activeConnectionSlot_);
    settings.setValue(settingsKey("ui/activeQualityOverride"), activeQualityOverride_);
    settings.setValue(settingsKey("stream/target"),
                      streamIdInput_ ? sanitizeStreamTargetForUi(streamIdInput_->text()) : QString());
    settings.setValue(settingsKey("stream/room"), roomInput_ ? roomInput_->text().trimmed() : QString());
    settings.setValue(settingsKey("stream/password"), passwordInput_ ? passwordInput_->text() : QString());
    settings.setValue(settingsKey("stream/label"), labelInput_ ? labelInput_->text() : QString());
    settings.setValue(settingsKey("stream/maxViewers"), viewerLimitSpin_ ? viewerLimitSpin_->value() : 10);
    settings.setValue(settingsKey("stream/roomModeLqEnabled"), roomModeLqPreference_);

    const auto resolution = canonicalResolution(resolutionSelect_ ? resolutionSelect_->currentText() : QString("1280x720"));
    if (!resolution.isEmpty()) settings.setValue(settingsKey("video/resolution"), resolution);
    settings.setValue(settingsKey("video/fps"), fpsSelect_ ? fpsSelect_->currentData().toInt() : versus::defaults::VideoFps);
    settings.setValue(settingsKey("camera/resolution"),
                      cameraResolutionSelect_ ? cameraResolutionSelect_->currentData().toString() : QString("1920x1080"));
    settings.setValue(settingsKey("camera/fps"), cameraFpsSelect_ ? cameraFpsSelect_->currentData().toInt() : 30);
    settings.setValue(settingsKey("video/bitratePresetKbps"),
                      bitrateSelect_ ? bitrateSelect_->currentData().toInt() : versus::defaults::VideoBitrateKbps);
    settings.setValue(settingsKey("video/customBitrateKbps"),
                      customBitrateSpin_ ? customBitrateSpin_->value() : versus::defaults::VideoBitrateKbps);
    settings.setValue(settingsKey("video/sourceMode"), sourceModeSelect_ ? sourceModeSelect_->currentData().toString() : QString("window"));
    settings.setValue(settingsKey("video/encoderMode"), encoderSelect_ ? encoderSelect_->currentData().toString() : QString("auto"));
    settings.setValue(settingsKey("video/codec"), codecSelect_ ? codecSelect_->currentData().toString() : QString("h264"));
    settings.setValue(settingsKey("video/autoCodecFallback"), autoCodecFallbackCheck_ ? autoCodecFallbackCheck_->isChecked() : true);
    settings.setValue(settingsKey("video/alphaWorkflow"), alphaWorkflowCheck_ ? alphaWorkflowCheck_->isChecked() : false);
    settings.setValue(settingsKey("video/alphaBackgroundMode"),
                      alphaBackgroundModeSelect_ ? alphaBackgroundModeSelect_->currentData().toString() : QString("none"));
    settings.setValue(settingsKey("video/alphaPacking"), alphaPackingPreference_);
    settings.setValue(settingsKey("video/packedBitrateAutoScale"),
                      packedBitrateAutoScaleCheck_ ? packedBitrateAutoScaleCheck_->isChecked() : false);
    settings.setValue(settingsKey("video/packedAlphaShoulderClamp"),
                      packedAlphaShoulderClampCheck_ ? packedAlphaShoulderClampCheck_->isChecked() : false);
    settings.setValue(settingsKey("video/sendPacing"), sendPacingPreference_);
    settings.setValue(settingsKey("video/sendPacingQueueMs"), sendPacingQueueMsPreference_);
    settings.setValue(settingsKey("video/alphaBackgroundColor"), colorToHex(alphaBackgroundColor_));
    settings.setValue(settingsKey("video/ffmpegPath"), ffmpegPathInput_ ? ffmpegPathInput_->text().trimmed() : QString());
    settings.setValue(settingsKey("video/ffmpegOptions"), ffmpegOptionsInput_ ? ffmpegOptionsInput_->text() : QString());
    settings.setValue(settingsKey("network/iceMode"), iceModeSelect_ ? iceModeSelect_->currentData().toString() : QString("all"));
    settings.setValue(settingsKey("audio/source"), audioSourceSelect_ ? audioSourceSelect_->currentData().toString() : QString("selected-window"));
    settings.setValue(settingsKey("audio/windowSource"), preferredWindowAudioSource_);
    settings.setValue(settingsKey("audio/microphoneMuted"), microphoneMuteButton_ && microphoneMuteButton_->isChecked());
    settings.setValue(settingsKey("audio/primaryMuted"), primaryMuteButton_ && primaryMuteButton_->isChecked());
    settings.setValue(settingsKey("audio/includeMicrophone"), includeMicrophoneCheck_ ? includeMicrophoneCheck_->isChecked() : false);
    settings.setValue(settingsKey("audio/microphoneDeviceId"),
                      microphoneDeviceSelect_ ? microphoneDeviceSelect_->currentData().toString() : QString());
    settings.setValue(settingsKey("audio/primaryGainPercent"), primaryAudioGainSpin_ ? primaryAudioGainSpin_->value() : 100);
    settings.setValue(settingsKey("audio/microphoneGainPercent"), microphoneAudioGainSpin_ ? microphoneAudioGainSpin_->value() : 100);
    settings.setValue(settingsKey("audio/limiterEnabled"), audioLimiterCheck_ ? audioLimiterCheck_->isChecked() : true);
    settings.setValue(settingsKey("audio/bitrateKbps"), audioBitrateSpin_ ? audioBitrateSpin_->value() : versus::defaults::AudioBitrateKbps);
    settings.setValue(settingsKey("audio/channels"), audioChannelsSelect_ ? audioChannelsSelect_->currentData().toInt() : 2);
    settings.setValue(settingsKey("audio/codec"), audioCodecSelect_ ? audioCodecSelect_->currentData().toString() : "opus");
    settings.setValue(settingsKey("audio/red"), audioRedCheck_ && audioRedCheck_->isChecked());
    settings.setValue(settingsKey("control/enabled"), remoteControlCheck_ ? remoteControlCheck_->isChecked() : false);
    settings.setValue(settingsKey("control/token"), remoteControlTokenInput_ ? remoteControlTokenInput_->text().trimmed() : QString());

    if (outputSelect_) {
        const auto name = outputSelect_->currentData().toString();
        if (name != "vdo") outputProfiles_.insert(name, outputConfigFromUi());
        QJsonObject profiles;
        for (auto it = outputProfiles_.cbegin(); it != outputProfiles_.cend(); ++it) {
            const auto &config = it.value();
            profiles.insert(it.key(), QJsonObject{
                {"url", QString::fromStdString(config.url)},
                {"token", QString::fromStdString(config.bearerToken)},
                {"key", QString::fromStdString(config.streamKey)},
                {"streamId", QString::fromStdString(config.streamId)},
                {"passphrase", QString::fromStdString(config.passphrase)},
                {"latencyMs", config.latencyMs},
                {"aacBitrateKbps", config.aacBitrateKbps}});
        }
        const auto encrypted = presets::protectBytes(QJsonDocument(profiles).toJson(QJsonDocument::Compact), false);
        if (!encrypted.isEmpty()) {
            settings.setValue(settingsKey("output/profilesEncrypted"), encrypted.toBase64());
            settings.setValue(settingsKey("output/protocol"), name);
        }
    }
    settings.sync();
}

void SendTab::resetUiAfterSettingsCleared() {
    loadPersistedSettings();
    if (roomSection_) roomSection_->setOpen(true);
    if (audioSection_) audioSection_->setOpen(false);
    if (encodingSection_) encodingSection_->setOpen(true);
    if (advancedSection_) advancedSection_->setOpen(false);
    selectedWindowId_.clear();
    if (windowListWidget_) {
        windowListWidget_->clearSelection();
        windowListWidget_->requestThumbnailRefresh();
    }
    refreshWindowList();
    refreshSelectedWindowPreview();
    updateGoLiveButton();
    savePersistedSettings();
    updateStatus("Settings reset to defaults. Select a source to continue.", "ready");
}

void SendTab::connectPersistedSettingSignals() {
    auto saveNow = [this]() {
        savePersistedSettings();
        if (!loadingPersistedSettings_) {
            updatePresetProvenance();
            updateShareLinkState();
        }
        if (!isLive_) resetOperatorHealthUi();
    };
    for (auto *field : {outputUrlInput_, outputSecretInput_, outputStreamIdInput_})
        connect(field, &QLineEdit::textChanged, this, saveNow);
    for (auto *field : {outputLatencySpin_, aacBitrateSpin_})
        connect(field, QOverload<int>::of(&QSpinBox::valueChanged), this, saveNow);

    if (streamIdInput_) {
        connect(streamIdInput_, &QLineEdit::textChanged, this, saveNow);
        connect(streamIdInput_, &QLineEdit::editingFinished, this, [this]() { normalizeStreamIdInput(); });
    }
    if (roomInput_) connect(roomInput_, &QLineEdit::textChanged, this, saveNow);
    if (passwordInput_) connect(passwordInput_, &QLineEdit::textChanged, this, saveNow);
    if (labelInput_) connect(labelInput_, &QLineEdit::textChanged, this, saveNow);

    auto refreshCameraPreview = [this]() {
        if (!isLive_ && sourceModeSelect_ && sourceModeSelect_->currentData().toString() == "camera") {
            refreshSelectedWindowPreview();
        }
    };
    if (resolutionSelect_) {
        connect(resolutionSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
        connect(resolutionSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, refreshCameraPreview);
        connect(resolutionSelect_, &QComboBox::editTextChanged, this, saveNow);
    }
    if (fpsSelect_) {
        connect(fpsSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
        connect(fpsSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, refreshCameraPreview);
    }
    if (cameraResolutionSelect_) {
        connect(cameraResolutionSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
        connect(cameraResolutionSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, refreshCameraPreview);
    }
    if (cameraFpsSelect_) {
        connect(cameraFpsSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
        connect(cameraFpsSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, refreshCameraPreview);
    }
    if (bitrateSelect_) connect(bitrateSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
    if (sourceModeSelect_) connect(sourceModeSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
    if (customBitrateSpin_) connect(customBitrateSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, saveNow);
    if (viewerLimitSpin_) connect(viewerLimitSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, saveNow);
    if (roomModeLqCheck_) {
        connect(roomModeLqCheck_, &QCheckBox::toggled, this, [this, saveNow](bool checked) {
            roomModeLqPreference_ = checked;
            saveNow();
        });
    }
    if (iceModeSelect_) connect(iceModeSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
    if (audioSourceSelect_) {
        connect(audioSourceSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this, saveNow](int) {
            if (sourceModeSelect_ && sourceModeSelect_->currentData().toString() == "window") {
                preferredWindowAudioSource_ = audioSourceSelect_->currentData().toString();
            }
            saveNow();
        });
    }
    if (includeMicrophoneCheck_) {
        connect(includeMicrophoneCheck_, &QCheckBox::toggled, this, [this, saveNow](bool) {
            saveNow();
            refreshMuteButtons();
        });
    }
    if (microphoneDeviceSelect_) connect(microphoneDeviceSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
    if (primaryAudioGainSpin_) connect(primaryAudioGainSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, saveNow);
    if (microphoneAudioGainSpin_) connect(microphoneAudioGainSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, saveNow);
    if (audioLimiterCheck_) connect(audioLimiterCheck_, &QCheckBox::toggled, this, saveNow);
    if (audioBitrateSpin_) connect(audioBitrateSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, saveNow);
    if (audioChannelsSelect_) connect(audioChannelsSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
    connect(audioCodecSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
    connect(audioRedCheck_, &QCheckBox::toggled, this, saveNow);
    if (remoteControlCheck_) connect(remoteControlCheck_, &QCheckBox::toggled, this, saveNow);
    if (remoteControlTokenInput_) connect(remoteControlTokenInput_, &QLineEdit::textChanged, this, saveNow);
    if (encoderSelect_) connect(encoderSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
    if (codecSelect_) connect(codecSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
    if (autoCodecFallbackCheck_) connect(autoCodecFallbackCheck_, &QCheckBox::toggled, this, saveNow);
    if (alphaWorkflowCheck_) connect(alphaWorkflowCheck_, &QCheckBox::toggled, this, saveNow);
    if (alphaBackgroundModeSelect_) connect(alphaBackgroundModeSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
    if (alphaPackingSelect_) connect(alphaPackingSelect_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, saveNow);
    if (packedBitrateAutoScaleCheck_) connect(packedBitrateAutoScaleCheck_, &QCheckBox::toggled, this, saveNow);
    if (packedAlphaShoulderClampCheck_) connect(packedAlphaShoulderClampCheck_, &QCheckBox::toggled, this, saveNow);
    if (sendPacingCheck_) connect(sendPacingCheck_, &QCheckBox::toggled, this, [this, saveNow](bool) { saveNow(); });
    if (sendPacingQueueSpin_) connect(sendPacingQueueSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, [this, saveNow](int) { saveNow(); });
    if (ffmpegPathInput_) connect(ffmpegPathInput_, &QLineEdit::textChanged, this, saveNow);
    if (ffmpegOptionsInput_) connect(ffmpegOptionsInput_, &QLineEdit::textChanged, this, saveNow);
}

void SendTab::onWindowSelected(const QString &windowId) {
    selectedWindowId_ = windowId;
    const bool hasSelection = !windowId.isEmpty();
    refreshSelectedWindowPreview();
    updateGoLiveButton();
    const QString sourceMode = sourceModeSelect_ ? sourceModeSelect_->currentData().toString() : QString("window");
    if (hasSelection) {
        updateStatus(
            sourceMode == "spout" ? "Ready to capture Spout2 sender"
                                  : (sourceMode == "camera" ? "Ready to capture camera" : "Ready to go live"),
            "ready");
    } else {
        updateStatus(
            sourceMode == "spout" ? "Select a Spout2 sender"
                                  : (sourceMode == "camera" ? "Select a camera" : "Select a window to capture"),
            "idle");
    }
}

void SendTab::refreshWindowsAndSources() {
    onRefreshWindows();
}

void SendTab::onRefreshWindows() {
    if (windowListWidget_) windowListWidget_->requestThumbnailRefresh();
    refreshWindowList();
    refreshMicrophoneDevices();
    refreshSelectedWindowPreview();
}

void SendTab::onAutoRefreshWindows() {
    if (isLive_ || startInProgress_ || stopInProgress_) {
        return;
    }
    if (window() != nullptr &&
        (!window()->isVisible() || window()->isMinimized() || !isVisible())) {
        return;
    }
    refreshWindowList();
}

void SendTab::refreshWindowList() {
    if (!windowListWidget_) return;
    const QString sourceMode = sourceModeSelect_ ? sourceModeSelect_->currentData().toString() : QString("window");

    auto listWindowsFn = [this]() -> std::vector<versus::video::WindowInfo> {
        if (deps_.sources) return deps_.sources->listWindows();
        if (deps_.testCore) return deps_.testCore->listWindows();
        return {};
    };
    auto listSpoutFn = [this]() -> std::vector<versus::video::WindowInfo> {
        if (deps_.sources) return deps_.sources->listSpoutSenders();
        if (deps_.testCore) return deps_.testCore->listSpoutSenders();
        return {};
    };
    auto listCameraFn = [this]() -> std::vector<versus::video::WindowInfo> {
        if (deps_.sources) return deps_.sources->listCameras();
        if (deps_.testCore) return deps_.testCore->listCameras();
        return {};
    };

    if (!deps_.sources && !deps_.testCore) return;

    if (sourceMode == "spout") {
        windowListWidget_->setSpoutModeEnabled(true);
        windowListWidget_->setCameraModeEnabled(false);
        windowListWidget_->setHeaderText("Select Spout2 Sender:");
        windowListWidget_->setEmptyText(
            "No Spout2 senders detected. Enable Spout output in the avatar app, keep it running, then Refresh.");
        spoutSenders_ = listSpoutFn();
        windowListWidget_->setWindowList(spoutSenders_);
        if (selectedWindowId_.isEmpty()) {
            updateStatus(spoutSenders_.empty() ? "Waiting for Spout2 sender" : "Select a Spout2 sender", "idle");
        }
    } else if (sourceMode == "camera") {
        windowListWidget_->setSpoutModeEnabled(false);
        windowListWidget_->setCameraModeEnabled(true);
        windowListWidget_->setHeaderText("Select Camera / Webcam:");
        windowListWidget_->setEmptyText(
            "No cameras detected. Connect a camera, allow desktop camera access in Windows Settings, then Refresh.");
        auto cameras = listCameraFn();
        windowListWidget_->setWindowList(cameras);
        if (selectedWindowId_.isEmpty()) {
            updateStatus(cameras.empty() ? "Waiting for camera" : "Select a camera", "idle");
        }
    } else {
        windowListWidget_->setSpoutModeEnabled(false);
        windowListWidget_->setCameraModeEnabled(false);
        windowListWidget_->setHeaderText("Select Game/Window:");
        windowListWidget_->setEmptyText("No windows detected. Launch a game and click Refresh.");
        auto windows = listWindowsFn();
        windowListWidget_->setWindowList(windows);
        if (selectedWindowId_.isEmpty()) {
            updateStatus(windows.empty() ? "Waiting for window" : "Select a window to capture", "idle");
        }
    }
}

void SendTab::refreshMicrophoneDevices(const QString &preferredDeviceId) {
    if (!microphoneDeviceSelect_) return;

    const QString preferred = preferredDeviceId.isNull()
        ? (microphoneDeviceSelect_->count() ? microphoneDeviceSelect_->currentData().toString() : QString("none"))
        : preferredDeviceId;
    QSignalBlocker blocker(microphoneDeviceSelect_);
    microphoneDeviceSelect_->clear();
    microphoneDeviceSelect_->addItem("No microphone", QVariant(QString("none")));
    microphoneDeviceSelect_->addItem("Windows default microphone/input", QVariant(QString()));
    microphoneDeviceSelect_->setItemData(
        1,
        "Uses the current Windows default input device at the moment capture starts.",
        Qt::ToolTipRole);

    std::vector<versus::audio::AudioDeviceInfo> devices;
    if (deps_.sources) devices = deps_.sources->listAudioInputDevices();
    else if (deps_.testCore) devices = deps_.testCore->listAudioInputDevices();

    for (const auto &device : devices) {
        const int index = microphoneDeviceSelect_->count();
        microphoneDeviceSelect_->addItem(audioDeviceLabel(device), QVariant(QString::fromStdString(device.id)));
        QString tooltip = QString::fromStdString(device.name);
        if (device.sampleRate > 0 && device.channels > 0) {
            tooltip += QString("\nNative format: %1 Hz, %2 channel(s)").arg(device.sampleRate).arg(device.channels);
            if (device.bitsPerSample > 0) {
                tooltip += QString(", %1-bit %2")
                    .arg(device.validBitsPerSample > 0 ? device.validBitsPerSample : device.bitsPerSample)
                    .arg(device.floatingPoint ? "float" : "PCM");
                if (device.validBitsPerSample > 0 && device.validBitsPerSample != device.bitsPerSample) {
                    tooltip += QString(" in a %1-bit container").arg(device.bitsPerSample);
                }
            }
            tooltip += ".";
        }
        microphoneDeviceSelect_->setItemData(index, tooltip, Qt::ToolTipRole);
    }

    const int preferredIndex = microphoneDeviceSelect_->findData(preferred);
    microphoneDeviceSelect_->setCurrentIndex(preferredIndex >= 0 ? preferredIndex : 0);
    if (microphoneDeviceSelect_->currentData().toString() == "none") {
        if (includeMicrophoneCheck_) includeMicrophoneCheck_->setChecked(false);
        if (audioSourceSelect_ && audioSourceSelect_->currentData().toString() == "default-microphone") {
            audioSourceSelect_->setCurrentIndex(audioSourceSelect_->findData("none"));
        }
        if (microphoneMuteButton_) microphoneMuteButton_->setEnabled(false);
    }
}

void SendTab::refreshSelectedWindowPreview() {
    if (!previewLabel_) return;
    if (sender() == previewTimer_) {
        if (selectedWindowId_.isEmpty() || isLive_ || startInProgress_ || stopInProgress_) {
            return;
        }
        if (window() != nullptr &&
            (!window()->isVisible() || window()->isMinimized() || !isVisible())) {
            return;
        }
    }
    const QString sourceMode = sourceModeSelect_ ? sourceModeSelect_->currentData().toString() : QString("window");
    if (selectedWindowId_.isEmpty()) {
        previewLabel_->setPixmap(QPixmap());
        previewLabel_->setText(
            sourceMode == "spout" ? "Select a Spout2 sender"
                                  : (sourceMode == "camera" ? "Select a camera / webcam"
                                                            : "Select a window to see live preview"));
        return;
    }

    if (sourceMode == "camera") {
        previewLabel_->setPixmap(QPixmap());
        QString cameraName = windowListWidget_ ? windowListWidget_->selectedWindowName() : QString();
        if (cameraName.isEmpty()) cameraName = QStringLiteral("Selected camera");

        QStringList lines;
        if (isLive_) {
            lines << "Camera LIVE" << cameraName;
            if (hasLastWorkerStats_) {
                const auto &h = lastWorkerStats_.health;
                if (h.width > 0 && h.height > 0) {
                    lines << QString("Streaming: %1x%2 @ %3 fps")
                        .arg(h.width).arg(h.height).arg(h.frameRate, 0, 'f', 1);
                }
                if (!h.codec.empty() || !h.encoder.empty()) {
                    lines << QString("%1 (%2)")
                        .arg(QString::fromStdString(h.codec.empty() ? std::string("-") : h.codec))
                        .arg(QString::fromStdString(h.encoder.empty() ? std::string("-") : h.encoder));
                }
                if (lastWorkerStats_.sourceHealth.hasFrame) {
                    lines << QString("Capture: %1x%2")
                        .arg(lastWorkerStats_.sourceHealth.width)
                        .arg(lastWorkerStats_.sourceHealth.height);
                }
            }
        } else {
            lines << "Camera selected" << cameraName;
            if (cameraResolutionSelect_ && cameraFpsSelect_) {
                lines << QString("Requested mode: %1 at %2 fps")
                    .arg(cameraResolutionSelect_->currentData().toString())
                    .arg(cameraFpsSelect_->currentData().toInt());
            }
            if (resolutionSelect_ && fpsSelect_) {
                const int selectedFps = fpsSelect_->currentData().toInt();
                const int targetFps = effectiveTargetFps();
                QString outputLine = QString("Stream output: %1 at %2 fps")
                    .arg(resolutionSelect_->currentText(), QString::number(targetFps));
                if (selectedFps > targetFps) {
                    outputLine += QStringLiteral(" (capped to camera FPS)");
                }
                lines << outputLine;
            }
            const QString microphoneName = microphoneDeviceSelect_ ? microphoneDeviceSelect_->currentText().trimmed() : QString();
            lines << QString("Microphone: %1").arg(microphoneName.isEmpty() ? QStringLiteral("Windows default") : microphoneName);
            const QString audioMode = audioSourceSelect_ ? audioSourceSelect_->currentData().toString() : QStringLiteral("default-microphone");
            if (audioMode == "default-microphone") lines << "Selected microphone/input will be the primary audio";
            else if (audioMode == "none") lines << (includeMicrophoneCheck_ && includeMicrophoneCheck_->isChecked() ? "Selected microphone/input will be sent" : "Audio is disabled");
            else if (includeMicrophoneCheck_ && includeMicrophoneCheck_->isChecked()) lines << "Selected microphone/input will be mixed with the primary audio";
            else lines << "Select a microphone/input above to add microphone audio";
            lines << "Camera opens when streaming starts";
        }
        previewLabel_->setText(lines.join('\n'));
        return;
    }

    if (sourceMode == "spout") {
        previewLabel_->setPixmap(QPixmap());
        QStringList lines;
        lines << "Spout2 sender selected" << selectedWindowId_;
        const bool hasFrame = hasLastWorkerStats_ &&
            lastWorkerStats_.sourceHealth.mode == versus::app::VideoSourceMode::Spout &&
            QString::fromStdString(lastWorkerStats_.sourceHealth.sourceId) == selectedWindowId_ &&
            lastWorkerStats_.sourceHealth.hasFrame;
        // Source discovery pauses while live. Keep the selected row and preview in sync.
        if (isLive_ && hasFrame) {
            const auto &sourceHealth = lastWorkerStats_.sourceHealth;
            if (sourceHealth.width > 0 && sourceHealth.height > 0) {
                lines << QString("%1x%2").arg(sourceHealth.width).arg(sourceHealth.height);
                for (auto &sender : spoutSenders_) {
                    if (sender.id != sourceHealth.sourceId) continue;
                    if (sender.width != sourceHealth.width || sender.height != sourceHealth.height) {
                        sender.width = sourceHealth.width;
                        sender.height = sourceHealth.height;
                        windowListWidget_->setWindowList(spoutSenders_);
                    }
                    break;
                }
            }
        } else if (!isLive_) {
            const auto senders = deps_.sources
                ? deps_.sources->listSpoutSenders()
                : (deps_.testCore ? deps_.testCore->listSpoutSenders() : std::vector<versus::video::WindowInfo>{});
            const auto match = std::find_if(senders.begin(), senders.end(), [this](const auto &sender) {
                return QString::fromStdString(sender.id) == selectedWindowId_;
            });
            if (match != senders.end() && match->width > 0 && match->height > 0) {
                lines << QString("%1x%2").arg(match->width).arg(match->height);
            }
        }
        if (hasFrame) {
            const auto &sourceHealth = lastWorkerStats_.sourceHealth;
            if (sourceHealth.alphaDetected) lines << "Transparency detected";
            else if (sourceHealth.greenBackgroundLikely) lines << "Green background detected";
            else if (sourceHealth.sampledFrames > 0 && sourceHealth.bgra) lines << "No transparency detected";
            else if (sourceHealth.sampledFrames > 0) lines << "Source format does not expose alpha";
            if (sourceHealth.largeSource) lines << "Large source may lower FPS";
            if (sourceHealth.resizeCount > 0) {
                lines << QString("Sender resized %1 time%2")
                    .arg(static_cast<qulonglong>(sourceHealth.resizeCount))
                    .arg(sourceHealth.resizeCount == 1 ? "" : "s");
            }
        } else if (isLive_) {
            lines << "Checking source alpha...";
        }
        const bool vp9Selected = effectiveCodecValue() == "vp9";
        const bool alphaEnabled = alphaWorkflowEffectiveForSelectedCodec() && !alphaPackingSelected();
        const QString bgMode = alphaBackgroundModeSelect_
            ? alphaBackgroundModeSelect_->currentData().toString()
            : QString("none");
        const bool chromaBackground = bgMode == "chroma" && !alphaEnabled;
        lines << (vp9Selected && alphaEnabled
            ? "True alpha requires VDO.Ninja OBS plugin"
            : (chromaBackground
                ? QString("Chroma output over %1").arg(colorToHex(alphaBackgroundColor_))
                : (isExternalOutput()
                    ? (bgMode == "opaque"
                        ? QString("Opaque background %1").arg(colorToHex(alphaBackgroundColor_))
                        : "For transparency: use a chroma background")
                    : "For transparency: VP9 alpha or chroma background")));
        lines << "Video only; choose audio separately";
        lines << "Output uses selected stream resolution";
        previewLabel_->setText(lines.join('\n'));
        return;
    }

    QPixmap preview = versus::video::WindowCapture::captureWindowThumbnail(
        selectedWindowId_.toStdString(), 420, 220);
    if (preview.isNull()) {
        previewLabel_->setPixmap(QPixmap());
        previewLabel_->setText("Preview unavailable for this window");
        return;
    }
    previewLabel_->setText(QString());
    QSize targetSize = previewLabel_->contentsRect().size();
    if (!targetSize.isValid() || targetSize.isEmpty()) targetSize = previewLabel_->size();
    if (!targetSize.isValid() || targetSize.isEmpty()) targetSize = QSize(420, 220);
    previewLabel_->setPixmap(preview.scaled(targetSize, Qt::KeepAspectRatio, Qt::SmoothTransformation));
}

QString SendTab::effectiveCodecValue() const {
    // External destinations always use H.264. Keep the VDO.Ninja selection for switching back.
    if (!codecSelect_ || isExternalOutput()) return QStringLiteral("h264");
    return codecSelect_->currentData().toString();
}

bool SendTab::alphaWorkflowEffectiveForSelectedCodec() const {
    if (isExternalOutput()) return false;
    if (!alphaWorkflowCheck_ || !alphaWorkflowCheck_->isChecked()) return false;
    return codecSupportsAlphaWorkflow(codecFromUiValue(effectiveCodecValue()));
}

versus::video::EncoderConfig SendTab::buildEncoderConfigFromUi(
    int width, int height, int fps, int bitrate) const {
    versus::video::EncoderConfig config;
    config.codec = codecFromUiValue(effectiveCodecValue());
    config.enableAlpha = alphaWorkflowEffectiveForSelectedCodec();
    config.width = width;
    config.height = height;
    config.frameRate = fps > 0 ? fps : versus::defaults::VideoFps;
    config.bitrate = bitrate > 0 ? bitrate : versus::defaults::VideoBitrateKbps;
    config.minBitrate = std::max(500, config.bitrate / 2);
    config.maxBitrate = config.bitrate;
    config.gopSize = config.frameRate;
    config.ffmpegPath = ffmpegPathInput_ ? ffmpegPathInput_->text().trimmed().toStdString() : std::string();
    config.ffmpegOptions = ffmpegOptionsInput_ ? ffmpegOptionsInput_->text().toStdString() : std::string();
    config.alphaBackgroundMode = alphaBackgroundModeFromUiValue(
        alphaBackgroundModeSelect_ ? alphaBackgroundModeSelect_->currentData().toString() : QString("none"));
    config.alphaBackgroundRed = static_cast<uint8_t>(std::clamp(alphaBackgroundColor_.red(), 0, 255));
    config.alphaBackgroundGreen = static_cast<uint8_t>(std::clamp(alphaBackgroundColor_.green(), 0, 255));
    config.alphaBackgroundBlue = static_cast<uint8_t>(std::clamp(alphaBackgroundColor_.blue(), 0, 255));
    config.alphaPacking = alphaPackingSupportedForSource()
        ? alphaPackingFromUiValue(
              alphaPackingSelect_ ? alphaPackingSelect_->currentData().toString() : QString("none"))
        : versus::video::AlphaPacking::None;

    if (config.enableAlpha && !codecSupportsAlphaWorkflow(config.codec)) config.enableAlpha = false;
    if (config.enableAlpha) config.alphaBackgroundMode = versus::video::AlphaBackgroundMode::None;
    if (config.alphaPacking != versus::video::AlphaPacking::None) {
        config.enableAlpha = false;
        config.alphaBackgroundMode = versus::video::AlphaBackgroundMode::None;
    }

    const QString encoderMode = encoderSelect_ ? encoderSelect_->currentData().toString() : QString("auto");
    if (encoderMode == "nvenc") {
        config.preferredHardware = versus::video::HardwareEncoder::NVENC;
        config.explicitEncoderSelection = true;
    } else if (encoderMode == "ffmpeg_nvenc") {
        config.preferredHardware = versus::video::HardwareEncoder::NVENC;
        config.explicitEncoderSelection = true;
        config.forceFfmpegNvenc = true;
    } else if (encoderMode == "qsv") {
        config.preferredHardware = versus::video::HardwareEncoder::QuickSync;
        config.explicitEncoderSelection = true;
    } else if (encoderMode == "amf") {
        config.preferredHardware = versus::video::HardwareEncoder::AMF;
        config.explicitEncoderSelection = true;
    } else if (encoderMode == "software") {
        config.preferredHardware = versus::video::HardwareEncoder::None;
        config.explicitEncoderSelection = true;
    } else {
        config.preferredHardware = versus::video::HardwareEncoder::NVENC;
        config.explicitEncoderSelection = false;
    }
    if (outputSelect_ && outputSelect_->currentData().toString() != "vdo") {
        config.codec = versus::video::VideoCodec::H264;
        config.enableAlpha = false;
        config.bFrames = 0;
    }
    return config;
}

versus::app::StartOptions SendTab::buildStartOptionsFromUi() const {
    const QString streamTargetRaw = streamIdInput_ ? streamIdInput_->text().trimmed() : QString();
    const ParsedStreamTarget parsedTarget = parseStreamTargetInput(streamTargetRaw);
    QString resolvedStreamId = parsedTarget.streamId;
    if (resolvedStreamId.isEmpty()) resolvedStreamId = streamTargetRaw;
    if (!resolvedStreamId.isEmpty()) resolvedStreamId = share::sanitizeStreamId(resolvedStreamId);

    const QString roomText = roomInput_ ? roomInput_->text().trimmed() : QString();
    const QString passwordText = passwordInput_ ? passwordInput_->text().trimmed() : QString();

    versus::app::StartOptions options;
    options.output = outputConfigFromUi();
    options.streamId = resolvedStreamId.toStdString();
    options.room = roomText.isEmpty() ? parsedTarget.room.toStdString() : roomText.toStdString();
    options.password = passwordText.isEmpty() ? parsedTarget.password.toStdString() : passwordText.toStdString();
    options.label = labelInput_ ? labelInput_->text().toStdString() : std::string();
    options.maxViewers = viewerLimitSpin_ ? viewerLimitSpin_->value() : 10;
    options.roomModeLqEnabled = roomModeLqPreference_;
    options.iceMode = iceModeFromUiValue(iceModeSelect_ ? iceModeSelect_->currentData().toString() : QString("all"));
    options.remoteControlEnabled = remoteControlCheck_ ? remoteControlCheck_->isChecked() : false;
    options.remoteControlToken = remoteControlTokenInput_
        ? remoteControlTokenInput_->text().trimmed().toStdString()
        : std::string();
    options.autoCodecFallback = autoCodecFallbackCheck_ ? autoCodecFallbackCheck_->isChecked() : true;
    if (options.output.protocol != output::Protocol::VdoNinja) {
        options.room.clear();
        options.streamId.clear();
        options.password.clear();
        options.remoteControlEnabled = false;
        options.remoteControlToken.clear();
        options.roomModeLqEnabled = false;
    }
    return options;
}

QString SendTab::normalizedLiveDestinationKey() const {
    const output::Config outCfg = outputConfigFromUi();
    if (outCfg.protocol == output::Protocol::VdoNinja) {
        const QString streamTargetRaw = streamIdInput_ ? streamIdInput_->text().trimmed() : QString();
        const ParsedStreamTarget parsedTarget = parseStreamTargetInput(streamTargetRaw);
        QString resolvedStreamId = parsedTarget.streamId.isEmpty() ? streamTargetRaw : parsedTarget.streamId;
        if (!resolvedStreamId.isEmpty()) {
            resolvedStreamId = share::sanitizeStreamId(resolvedStreamId);
        }
        if (resolvedStreamId.isEmpty()) {
            return {};
        }
        return QStringLiteral("vdo:%1").arg(resolvedStreamId.toLower());
    }
    return QStringLiteral("ext:%1|%2|%3|%4")
        .arg(QString::fromLatin1(output::protocolName(outCfg.protocol)).toLower())
        .arg(QString::fromStdString(outCfg.url).trimmed().toLower())
        .arg(QString::fromStdString(outCfg.streamKey))
        .arg(QString::fromStdString(outCfg.streamId));
}

bool SendTab::isExternalOutput() const {
    return outputSelect_ && outputSelect_->currentData().toString() != "vdo";
}

QString SendTab::tabLabelHint() const {
    const QString label = labelInput_ ? labelInput_->text().trimmed() : QString();
    if (!label.isEmpty()) return label;
    if (activeConnectionSlot_ >= 0) {
        QSettings settings = presets::uiSettings();
        if (const auto preset = presets::loadConnection(settings, activeConnectionSlot_)) {
            if (!preset->name.trimmed().isEmpty()) {
                return preset->name.trimmed();
            }
        }
    }
    return {};
}

QString SendTab::oneLineStatusSummary() const {
    const QString name = QStringLiteral("Send %1").arg(deps_.slot + 1);
    if (restarting_) {
        return QStringLiteral("%1: Restarting worker...").arg(name);
    }
    if (stopInProgress_) {
        return QStringLiteral("%1: Stopping...").arg(name);
    }
    if (startInProgress_) {
        return QStringLiteral("%1: Starting...").arg(name);
    }
    if (isLive_) {
        if (liveWindowMinimized_) {
            return QStringLiteral("%1: MINIMIZED — holding last frame").arg(name);
        }
        if (hasLastWorkerStats_) {
            const auto &h = lastWorkerStats_.health;
            const QString codec = QString::fromStdString(h.codec.empty() ? std::string("...") : h.codec);
            if (h.width > 0 && h.height > 0) {
                return QStringLiteral("%1: LIVE (%2x%3 @ %4 fps %5)")
                    .arg(name).arg(h.width).arg(h.height).arg(h.frameRate, 0, 'f', 0).arg(codec);
            }
            return QStringLiteral("%1: LIVE (%2)").arg(name, codec);
        }
        return QStringLiteral("%1: LIVE").arg(name);
    }
    if (currentStatusClass_ == QStringLiteral("error") && statusLabel_) {
        QString err = statusLabel_->text().simplified();
        if (err.size() > 64) err = err.left(61) + QStringLiteral("...");
        return QStringLiteral("%1: Failed — %2").arg(name, err);
    }
    return QStringLiteral("%1: Idle").arg(name);
}

QString SendTab::currentStatusText() const {
    return statusLabel_ ? statusLabel_->text() : QString();
}

void SendTab::triggerGoLiveOrStop() {
    onGoLiveClicked();
}

void SendTab::requestStop() {
    if (!isLiveOrTransitioning()) return;
    stopInProgress_ = true;
    restarting_ = false;
    updateStatus("Stopping...", "connecting");
    if (goLiveButton_) goLiveButton_->setEnabled(false);
    updateGoLiveButton();
    if (deps_.supervisor) {
        deps_.supervisor->stop(deps_.slot);
    } else {
        transitionToStoppedUi("Stopped", "idle");
    }
}

int SendTab::effectiveTargetFps() const {
    const int encodeFps = fpsSelect_ ? fpsSelect_->currentData().toInt() : versus::defaults::VideoFps;
    const QString sourceModeValue = sourceModeSelect_ ? sourceModeSelect_->currentData().toString() : QStringLiteral("window");
    if (sourceModeValue == QStringLiteral("camera")) {
        const int cameraFps = cameraFpsSelect_ ? cameraFpsSelect_->currentData().toInt() : 30;
        return versus::video::effectiveCameraEncodeFps(encodeFps, cameraFps);
    }
    return encodeFps;
}

sender::SenderStartConfig SendTab::buildStartConfigFromUi() const {
    const QString sourceModeValue = sourceModeSelect_ ? sourceModeSelect_->currentData().toString() : QStringLiteral("window");
    const bool cameraMode = sourceModeValue == QStringLiteral("camera");
    QString resolutionText = canonicalResolution(resolutionSelect_ ? resolutionSelect_->currentText() : QStringLiteral("1920x1080"));
    if (resolutionText.isEmpty()) {
        resolutionText = QStringLiteral("1920x1080");
    }
    const QStringList parts = resolutionText.split(QLatin1Char('x'));
    const int width = parts.size() > 0 ? parts[0].toInt() : 1920;
    const int height = parts.size() > 1 ? parts[1].toInt() : 1080;
    const int fps = effectiveTargetFps();
    const int bitrate = selectedBitrateKbps();

    const versus::video::EncoderConfig config = buildEncoderConfigFromUi(width, height, fps, bitrate);
    const QString audioSourceValue = audioSourceSelect_ ? audioSourceSelect_->currentData().toString() : QStringLiteral("selected-window");
    const bool includeMicrophone = includeMicrophoneCheck_ ? includeMicrophoneCheck_->isChecked() : false;
    const QString microphoneDeviceId = microphoneDeviceSelect_ ? microphoneDeviceSelect_->currentData().toString() : QString();
    const float primaryAudioGain = static_cast<float>(primaryAudioGainSpin_ ? primaryAudioGainSpin_->value() : 100) / 100.0f;
    const float microphoneAudioGain = static_cast<float>(microphoneAudioGainSpin_ ? microphoneAudioGainSpin_->value() : 100) / 100.0f;
    const bool audioLimiterEnabled = audioLimiterCheck_ ? audioLimiterCheck_->isChecked() : true;
    const int audioBitrateKbps = audioBitrateSpin_ ? audioBitrateSpin_->value() : versus::defaults::AudioBitrateKbps;
    const int audioChannels = audioChannelsSelect_ ? audioChannelsSelect_->currentData().toInt() : 2;
    const bool externalOutput = isExternalOutput();
    const bool pcmAudio = !externalOutput && audioCodecSelect_->currentData().toString() == QStringLiteral("pcm");
    const bool audioRed = !externalOutput && audioRedCheck_->isChecked() && !pcmAudio;

    sender::SenderStartConfig startCfg;
    startCfg.slot = deps_.slot;
    startCfg.videoSourceMode = videoSourceModeFromUiValue(sourceModeValue);
    startCfg.selectedSourceId = selectedWindowId_.toStdString();
    if (cameraMode) {
        QString camRes = canonicalResolution(
            cameraResolutionSelect_ ? cameraResolutionSelect_->currentData().toString() : QStringLiteral("1920x1080"));
        if (camRes.isEmpty()) {
            camRes = QStringLiteral("1920x1080");
        }
        const QStringList camParts = camRes.split(QLatin1Char('x'));
        startCfg.cameraCaptureWidth = camParts.size() > 0 ? camParts[0].toInt() : 1920;
        startCfg.cameraCaptureHeight = camParts.size() > 1 ? camParts[1].toInt() : 1080;
        startCfg.cameraCaptureFps = cameraFpsSelect_ ? cameraFpsSelect_->currentData().toInt() : 30;
    }
    startCfg.encoderConfig = config;
    startCfg.startOptions = buildStartOptionsFromUi();
    startCfg.audioSourceMode = audioSourceModeFromUiValue(audioSourceValue);
    startCfg.includeMicrophone = includeMicrophone;
    startCfg.microphoneDeviceId = microphoneDeviceId.toStdString();
    startCfg.primaryAudioGain = primaryAudioGain;
    startCfg.microphoneAudioGain = microphoneAudioGain;
    startCfg.audioLimiterEnabled = audioLimiterEnabled;
    startCfg.primaryMuted = primaryMuteButton_ && primaryMuteButton_->isChecked();
    startCfg.microphoneMuted = microphoneMuteButton_ && microphoneMuteButton_->isChecked();
    startCfg.audioBitrateKbps = audioBitrateKbps;
    startCfg.audioChannels = audioChannels;
    startCfg.pcmAudio = pcmAudio;
    startCfg.audioRed = audioRed;
    startCfg.sendPacingEnabled = sendPacingPreference_;
    startCfg.sendPacingMaxQueueMs = sendPacingQueueMsPreference_;
    startCfg.packedAlphaShoulderClamp =
        packedAlphaShoulderClampCheck_ && packedAlphaShoulderClampCheck_->isChecked();
    return startCfg;
}

void SendTab::onGoLiveClicked() {
    if (startInProgress_ || stopInProgress_ || restarting_) {
        return;
    }

    if (isLive_) {
        requestStop();
        return;
    }

    if (!deps_.supervisor) {
        return;
    }

    const QString resolutionText = canonicalResolution(resolutionSelect_
        ? resolutionSelect_->currentText()
        : QString("1920x1080"));
    if (resolutionText.isEmpty()) {
        updateStatus("Enter an even resolution: width 160–3840, height 90–2160 (for example 2560x1440).", "error");
        if (resolutionSelect_) resolutionSelect_->setFocus();
        return;
    }

    const bool externalOutput = isExternalOutput();
    const QString streamTargetRaw = externalOutput ? QString() : streamIdInput_->text().trimmed();
    const ParsedStreamTarget parsedTarget = parseStreamTargetInput(streamTargetRaw);
    if (!streamTargetRaw.isEmpty() && !parsedTarget.valid) {
        updateStatus("Invalid stream target URL", "error");
        return;
    }

    QString resolvedStreamId = parsedTarget.streamId;
    if (resolvedStreamId.isEmpty()) resolvedStreamId = streamTargetRaw;
    if (!resolvedStreamId.isEmpty()) resolvedStreamId = share::sanitizeStreamId(resolvedStreamId);
    if (!externalOutput && resolvedStreamId.isEmpty()) {
        const quint64 randVal = QRandomGenerator::global()->generate64() % 1000000000000ULL;
        resolvedStreamId = QStringLiteral("spoutput_%1").arg(randVal, 12, 10, QLatin1Char('0'));
    }

    const auto outputError = output::validateConfig(outputConfigFromUi());
    if (!outputError.empty()) {
        updateStatus(QString::fromStdString(outputError), "error");
        return;
    }

    if (parsedTarget.isUrl) {
        streamIdInput_->setText(resolvedStreamId);
        if (roomInput_ && roomInput_->text().trimmed().isEmpty() && !parsedTarget.room.isEmpty()) {
            roomInput_->setText(parsedTarget.room);
        }
        if (passwordInput_ && passwordInput_->text().trimmed().isEmpty() && !parsedTarget.password.isEmpty()) {
            passwordInput_->setText(parsedTarget.password);
        }
    } else if (!resolvedStreamId.isEmpty() && streamIdInput_->text() != resolvedStreamId) {
        streamIdInput_->setText(resolvedStreamId);
    }

    if (deps_.destinationValidator) {
        const QString conflict = deps_.destinationValidator(deps_.slot, normalizedLiveDestinationKey());
        if (!conflict.isEmpty()) {
            updateStatus(conflict, "error");
            return;
        }
    }

    const sender::SenderStartConfig startCfg = buildStartConfigFromUi();

    hasLastWorkerStats_ = false;
    liveShareLink_.clear();
    startInProgress_ = true;
    restarting_ = false;
    updateStatus("Starting...", "connecting");
    setConfigControlsEnabled(false);
    if (previewTimer_) previewTimer_->stop();
    if (goLiveButton_) goLiveButton_->setEnabled(false);
    updateGoLiveButton();

    if (!deps_.supervisor->start(deps_.slot, startCfg)) {
        const QString detail = deps_.supervisor->stateDetail(deps_.slot);
        transitionToStoppedUi(detail.isEmpty() ? QStringLiteral("Failed to start worker") : detail, "error");
        return;
    }
    emit stateChanged(deps_.slot);
}

void SendTab::syncWithSupervisorState(sender::SenderSlotState state, const QString &detail) {
    switch (state) {
        case sender::SenderSlotState::Starting:
            startInProgress_ = true;
            stopInProgress_ = false;
            restarting_ = false;
            setConfigControlsEnabled(false);
            updateStatus(detail.isEmpty() ? QStringLiteral("Starting...") : detail, "connecting");
            updateGoLiveButton();
            break;

        case sender::SenderSlotState::Restarting:
            startInProgress_ = true;
            stopInProgress_ = false;
            isLive_ = false;
            restarting_ = true;
            setConfigControlsEnabled(false);
            updateStatus(detail.isEmpty() ? QStringLiteral("Restarting worker...") : detail, "connecting");
            updateGoLiveButton();
            break;

        case sender::SenderSlotState::Live: {
            startInProgress_ = false;
            stopInProgress_ = false;
            restarting_ = false;
            isLive_ = true;
            setConfigControlsEnabled(false);
            if (previewTimer_) previewTimer_->stop();

            const auto liveInfo = deps_.supervisor ? deps_.supervisor->lastLiveInfo(deps_.slot) : std::nullopt;
            if (liveInfo) {
                liveShareLink_ = QString::fromStdString(liveInfo->shareLink);
                const QString activeEncoder = QString::fromStdString(liveInfo->encoderName);
                const QString activeText = activeEncoder.isEmpty() ? QStringLiteral("Unknown") : activeEncoder;
                const QString requestedEncoder = QString::fromStdString(liveInfo->requestedEncoderMode);
                const QString encoderCategory = QString::fromStdString(liveInfo->encoderCategory);
                const QString fallbackReason = QString::fromStdString(liveInfo->encoderFallbackReason);
                if (encoderStatusLabel_) {
                    QString statusText = QString("Requested Encoder: %1 | Active Encoder: %2 (%3)")
                        .arg(requestedEncoder, activeText, encoderCategory);
                    if (!fallbackReason.isEmpty()) statusText += QString(" | Fallback: %1").arg(fallbackReason);
                    encoderStatusLabel_->setText(statusText);
                    applyStyleSheetIfChanged(encoderStatusLabel_, fallbackReason.isEmpty()
                        ? QString("color: %1; font-size: 11px;").arg(COLOR_TEXT_DIM)
                        : QString("color: %1; font-size: 11px; font-weight: bold;").arg(COLOR_YELLOW));
                }
                if (liveInfo->isExternalOutput) {
                    liveBaseStatusText_ = QStringLiteral("Connecting to output...");
                    liveBaseStatusClass_ = QStringLiteral("connecting");
                } else if (!fallbackReason.isEmpty()) {
                    liveBaseStatusText_ = QStringLiteral("LIVE (fallback encoder)");
                    liveBaseStatusClass_ = QStringLiteral("live");
                } else {
                    liveBaseStatusText_ = QStringLiteral("LIVE");
                    liveBaseStatusClass_ = QStringLiteral("live");
                }
            } else {
                liveBaseStatusText_ = QStringLiteral("LIVE");
                liveBaseStatusClass_ = QStringLiteral("live");
            }
            liveWindowMinimized_ = false;
            updateStatus(liveBaseStatusText_, liveBaseStatusClass_);
            refreshSelectedWindowPreview();
            updateShareLinkState();
            if (statsPanel_) statsPanel_->setVisible(true);
            if (windowListWidget_) windowListWidget_->setAutoRefreshEnabled(false);
            updateGoLiveButton();
            break;
        }

        case sender::SenderSlotState::Stopped:
            transitionToStoppedUi(detail.isEmpty() ? QStringLiteral("Stopped") : detail, "idle");
            break;

        case sender::SenderSlotState::Failed:
            transitionToStoppedUi(detail.isEmpty() ? QStringLiteral("Stream failed") : detail, "error");
            break;
    }
    emit stateChanged(deps_.slot);
    emit titleContextChanged(deps_.slot);
}

void SendTab::transitionToStoppedUi(const QString &statusText, const QString &statusClass) {
    isLive_ = false;
    startInProgress_ = false;
    stopInProgress_ = false;
    restarting_ = false;
    liveWindowMinimized_ = false;
    liveBaseStatusText_.clear();
    liveBaseStatusClass_.clear();
    liveShareLink_.clear();
    hasLastWorkerStats_ = false;

    const bool windowClosedError =
        statusClass == QStringLiteral("error") &&
        statusText.contains(QStringLiteral("Target window closed"), Qt::CaseInsensitive);
    if (windowClosedError) {
        selectedWindowId_.clear();
        if (windowListWidget_) {
            windowListWidget_->clearSelection();
        }
        refreshWindowList();
    }

    if (previewTimer_) previewTimer_->start();
    updateStatus(statusText, statusClass);
    updateShareLinkState();
    if (statsPanel_) {
        statsPanel_->setVisible(false);
        statsPanel_->clear();
    }
    resetOperatorHealthUi();
    if (encoderStatusLabel_) {
        encoderStatusLabel_->setText("Active Encoder: (not streaming)");
        applyStyleSheetIfChanged(encoderStatusLabel_, QString("color: %1; font-size: 11px;").arg(COLOR_TEXT_DIM));
    }
    if (windowListWidget_) windowListWidget_->setAutoRefreshEnabled(true);
    setConfigControlsEnabled(true);
    refreshSelectedWindowPreview();
    if (goLiveButton_) goLiveButton_->setEnabled(!selectedWindowId_.isEmpty());
    updateGoLiveButton();
}

void SendTab::applySupervisorStats(const sender::SenderWorkerStats &workerStats) {
    lastWorkerStats_ = workerStats;
    hasLastWorkerStats_ = true;
    if (!workerStats.shareLink.empty()) {
        liveShareLink_ = QString::fromStdString(workerStats.shareLink);
    }

    if (!isLive_ || stopInProgress_) {
        return;
    }

    StreamStats stats;
    const auto &metrics = workerStats.metrics;
    const auto &health = workerStats.health;
    stats.videoBitrateIsTarget = metrics.videoBitrateKbps <= 0.0;
    stats.videoBitrate = stats.videoBitrateIsTarget ? selectedBitrateKbps() : metrics.videoBitrateKbps;
    stats.audioBitrate = metrics.audioBitrateKbps > 0.0 ? metrics.audioBitrateKbps : 0.0;
    if (workerStats.isExternalOutput) {
        const auto &st = workerStats.outputStatus;
        liveBaseStatusText_ = QString::fromStdString(st.message);
        liveBaseStatusClass_ = st.state == output::State::Live
            ? QStringLiteral("live")
            : (st.state == output::State::Error ? QStringLiteral("error") : QStringLiteral("connecting"));
        if (!workerStats.sourceHealth.windowMinimized) {
            updateStatus(liveBaseStatusText_, liveBaseStatusClass_);
        }
        const auto protocol = outputConfigFromUi().protocol;
        if (protocol == output::Protocol::Srt || protocol == output::Protocol::Udp ||
            protocol == output::Protocol::Rist || protocol == output::Protocol::Rtmp ||
            output::isRtsp(protocol)) {
            stats.audioBitrateIsTarget =
                audioSourceSelect_->currentData().toString() != "none" ||
                includeMicrophoneCheck_->isChecked();
            stats.audioBitrate = stats.audioBitrateIsTarget ? aacBitrateSpin_->value() : 0;
        }
    }
    const bool minimized = workerStats.sourceHealth.windowMinimized;
    if (minimized != liveWindowMinimized_) {
        liveWindowMinimized_ = minimized;
        if (minimized) {
            updateStatus(QStringLiteral("Window minimized — holding last frame. Re-open window to resume."),
                         QStringLiteral("connecting"));
        } else {
            updateStatus(liveBaseStatusText_.isEmpty() ? QStringLiteral("LIVE") : liveBaseStatusText_,
                         liveBaseStatusClass_.isEmpty() ? QStringLiteral("live") : liveBaseStatusClass_);
        }
    }
    stats.frameRateIsTarget = metrics.frameRate <= 0.0;
    stats.frameRate = stats.frameRateIsTarget ? effectiveTargetFps() : metrics.frameRate;
    stats.width = metrics.width;
    stats.height = metrics.height;
    stats.codec = metrics.codec.empty() ? std::string("H.264") : metrics.codec;
    stats.encoder = metrics.encoder.empty()
        ? (workerStats.hardwareEncoder ? std::string("Hardware") : std::string("Software"))
        : metrics.encoder;
    stats.rtt = metrics.roundTripTimeMs;

    if (encoderStatusLabel_) {
        const QString requestedEncoder = QString::fromStdString(workerStats.requestedEncoderMode);
        const QString activeEncoder = metrics.encoder.empty()
            ? QStringLiteral("Unknown")
            : QString::fromStdString(metrics.encoder);
        const QString encoderCategory = QString::fromStdString(workerStats.encoderCategory);
        const QString fallbackReason = QString::fromStdString(workerStats.encoderFallbackReason);
        QString statusText = QString("Requested Encoder: %1 | Active Encoder: %2 (%3)")
            .arg(requestedEncoder, activeEncoder, encoderCategory);
        if (!fallbackReason.isEmpty()) statusText += QString(" | Fallback: %1").arg(fallbackReason);
        encoderStatusLabel_->setText(statusText);
        applyStyleSheetIfChanged(encoderStatusLabel_, fallbackReason.isEmpty()
            ? QString("color: %1; font-size: 11px;").arg(COLOR_TEXT_DIM)
            : QString("color: %1; font-size: 11px; font-weight: bold;").arg(COLOR_YELLOW));
    }

    if (statsPanel_) statsPanel_->updateStats(stats);
    updateOperatorHealthUi(health);
    if (primaryAudioSourceLabel_) primaryAudioSourceLabel_->setText(audioSourceSummaryText());
    if (microphoneAudioSourceLabel_) microphoneAudioSourceLabel_->setText(microphoneSourceSummaryText());

    updateAudioMeter(audioMeter_, audioLevelLabel_, workerStats.audioRms, workerStats.audioPeak);
    updateAudioMeter(primaryAudioMeter_, primaryAudioLevelLabel_,
                     workerStats.primaryAudioRms, workerStats.primaryAudioPeak);
    const bool includeMic = includeMicrophoneCheck_ && includeMicrophoneCheck_->isChecked();
    const QString sourceMode = audioSourceSelect_ ? audioSourceSelect_->currentData().toString() : QString();
    float micRms = 0.0f;
    float micPeak = 0.0f;
    if (micFeedsPrimarySource(sourceMode, includeMic)) {
        micRms = workerStats.primaryAudioRms;
        micPeak = workerStats.primaryAudioPeak;
    } else if (includeMic) {
        micRms = workerStats.additionalAudioRms;
        micPeak = workerStats.additionalAudioPeak;
    }
    updateAudioMeter(microphoneAudioMeter_, microphoneAudioLevelLabel_, micRms, micPeak);
    if (sourceModeSelect_ && (sourceModeSelect_->currentData().toString() == "camera" ||
                              sourceModeSelect_->currentData().toString() == "spout")) {
        refreshSelectedWindowPreview();
    }
    emit stateChanged(deps_.slot);
}

void SendTab::handleSupervisorRuntimeEvent(const QString &message, bool fatal) {
    if (message.isEmpty()) return;
    const QString lower = message.toLower();
    const bool reconnectingMsg = lower.contains("attempting to reconnect") || lower.contains("still reconnecting");
    const bool disconnectedMsg = lower.contains("connection dropped");
    const bool remoteHangupMsg = lower.contains("remote vdo.ninja hangup");

    QString statusClass = "ready";
    if (fatal && remoteHangupMsg) statusClass = "idle";
    else if (fatal) statusClass = "error";
    else if (reconnectingMsg || disconnectedMsg) statusClass = "connecting";
    else if (isLive_) statusClass = "live";

    updateStatus(message, statusClass);
}

QJsonObject SendTab::fallbackDiagnosticsSnapshot() const {
    const QString codecVal = codecSelect_ ? codecSelect_->currentData().toString() : QStringLiteral("h264");
    const QString encVal = encoderSelect_ ? encoderSelect_->currentData().toString() : QStringLiteral("auto");
    const QString resVal = resolutionSelect_ ? resolutionSelect_->currentText() : QStringLiteral("1920x1080");
    const int sep = resVal.indexOf(QLatin1Char('x'));
    const int width = sep > 0 ? resVal.left(sep).toInt() : 1920;
    const int height = sep > 0 ? resVal.mid(sep + 1).toInt() : 1080;
    const auto opts = buildStartOptionsFromUi();

    QJsonObject root;
    root[QStringLiteral("schema")] = QStringLiteral("spout-put-diagnostics-v1");
    root[QStringLiteral("slot")] = deps_.slot;
    root[QStringLiteral("log_path")] = deps_.supervisor ? deps_.supervisor->slotLogPath(deps_.slot) : QString();
    root[QStringLiteral("live")] = isLive_;
    root[QStringLiteral("stream_id")] = QString::fromStdString(opts.streamId);
    root[QStringLiteral("room")] = QString::fromStdString(opts.room);
    root[QStringLiteral("codec")] = codecVal;
    root[QStringLiteral("requested_encoder")] = encVal;
    root[QStringLiteral("width")] = width;
    root[QStringLiteral("height")] = height;
    root[QStringLiteral("fps")] = effectiveTargetFps();
    root[QStringLiteral("bitrate_kbps")] = selectedBitrateKbps();
    root[QStringLiteral("auto_codec_fallback")] = opts.autoCodecFallback;
    return root;
}

void SendTab::updateGoLiveButton() {
    if (!goLiveButton_) return;

    if (startInProgress_) {
        goLiveButton_->setText(restarting_ ? "RESTARTING..." : "STARTING...");
        goLiveButton_->setAccessibleName("Starting stream");
        goLiveButton_->setAccessibleDescription("Spout Put is starting the stream.");
        goLiveButton_->setToolTip("Starting the stream...");
        goLiveButton_->setEnabled(false);
        applyStyleSheetIfChanged(goLiveButton_, QString(
            "QPushButton:disabled { background-color: %1; color: %2; border: 1px solid #ffd47a; "
            "font-size: 14px; font-weight: bold; }")
            .arg(COLOR_YELLOW, COLOR_ACCENT_TEXT));
    } else if (stopInProgress_) {
        goLiveButton_->setText("STOPPING...");
        goLiveButton_->setAccessibleName("Stopping stream");
        goLiveButton_->setAccessibleDescription("Spout Put is stopping the stream.");
        goLiveButton_->setToolTip("Stopping the stream...");
        goLiveButton_->setEnabled(false);
        applyStyleSheetIfChanged(goLiveButton_, QString(
            "QPushButton:disabled { background-color: %1; color: %2; border: 1px solid #ffd47a; "
            "font-size: 14px; font-weight: bold; }")
            .arg(COLOR_YELLOW, COLOR_ACCENT_TEXT));
    } else if (isLive_) {
        goLiveButton_->setText("STOP");
        goLiveButton_->setAccessibleName("Stop streaming");
        goLiveButton_->setAccessibleDescription("Stop the active stream.");
        goLiveButton_->setToolTip("Stop streaming");
        goLiveButton_->setEnabled(true);
        applyStyleSheetIfChanged(goLiveButton_, QString(
            "QPushButton { background-color: %1; color: %2; border: 1px solid #ff8991; "
            "font-size: 14px; font-weight: bold; }"
            "QPushButton:hover:enabled { background-color: #ff7a84; }"
            "QPushButton:focus { border: 2px solid %2; }"
        ).arg(COLOR_RED, COLOR_ACCENT_TEXT));
    } else {
        const bool sourceSelected = !selectedWindowId_.isEmpty();
        goLiveButton_->setText(sourceSelected ? "GO LIVE" : "SELECT A SOURCE");
        goLiveButton_->setAccessibleName(sourceSelected ? "Go live" : "Go live unavailable");
        goLiveButton_->setAccessibleDescription(
            sourceSelected ? QStringLiteral("Start streaming the selected source.")
                           : QStringLiteral("Select a video source above before going live."));
        goLiveButton_->setToolTip(
            sourceSelected ? QStringLiteral("Start streaming the selected source")
                           : QStringLiteral("Select a video source above before going live"));
        goLiveButton_->setEnabled(sourceSelected);
        applyStyleSheetIfChanged(goLiveButton_, QString());
    }
    emit stateChanged(deps_.slot);
}

QString SendTab::goLiveButtonText() const {
    return goLiveButton_ ? goLiveButton_->text() : QString();
}

bool SendTab::goLiveButtonEnabled() const {
    return goLiveButton_ && goLiveButton_->isEnabled();
}

QString SendTab::goLiveActionLabel() const {
    if (startInProgress_) return QStringLiteral("Starting...");
    if (stopInProgress_) return QStringLiteral("Stopping...");
    if (isLive_) return QStringLiteral("Stop");
    return QStringLiteral("Go Live");
}

void SendTab::updateStatus(const QString &text, const QString &statusClass) {
    currentStatusClass_ = statusClass;
    if (!statusLabel_) return;
    const bool changed = statusLabel_->text() != text;
    statusLabel_->setText(text);

    QString color;
    if (statusClass == "live") color = COLOR_ACCENT;
    else if (statusClass == "error") color = COLOR_RED;
    else if (statusClass == "connecting") color = COLOR_YELLOW;
    else color = COLOR_TEXT_DIM;

    applyStyleSheetIfChanged(statusLabel_, QString("color: %1; font-weight: %2;")
        .arg(color, statusClass == "live" ? "bold" : "normal"));
    if (changed && statusLabel_->isVisible()) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
        QAccessibleAnnouncementEvent event(statusLabel_, text);
#else
        QAccessibleEvent event(statusLabel_, QAccessible::NameChanged);
#endif
        QAccessible::updateAccessibility(&event);
    }
    emit statusChanged(deps_.slot, text, statusClass);
}

void SendTab::onBitratePresetChanged(int) {
    const bool custom = bitrateSelect_->currentData().toInt() <= 0;
    customBitrateSpin_->setEnabled(custom);
    setFormRowVisible(encodingForm_, customBitrateSpin_, custom);
    if (!isLive_) refreshLiveTweaks();
}

output::Config SendTab::outputConfigFromUi() const {
    output::Config config;
    if (!outputSelect_) return config;
    config.protocol = output::parseProtocol(outputSelect_->currentData().toString().toStdString());
    config.url = outputUrlInput_->text().trimmed().toStdString();
    const auto secret = outputSecretInput_->text().toStdString();
    if (config.protocol == output::Protocol::Whip) config.bearerToken = secret;
    if (config.protocol == output::Protocol::Rtmp) config.streamKey = secret;
    if (config.protocol == output::Protocol::Srt) config.passphrase = secret;
    config.streamId = outputStreamIdInput_->text().toStdString();
    config.latencyMs = outputLatencySpin_->value();
    config.aacBitrateKbps = aacBitrateSpin_->value();
    return config;
}

void SendTab::switchOutputProtocol() {
    if (switchingOutput_) return;
    switchingOutput_ = true;
    if (previousOutput_ != "vdo") {
        auto old = outputConfigFromUi();
        old.protocol = output::parseProtocol(previousOutput_.toStdString());
        old.bearerToken.clear();
        old.streamKey.clear();
        old.passphrase.clear();
        const auto secret = outputSecretInput_->text().toStdString();
        if (previousOutput_ == "whip") old.bearerToken = secret;
        if (previousOutput_ == "rtmp") old.streamKey = secret;
        if (previousOutput_ == "srt") old.passphrase = secret;
        outputProfiles_.insert(previousOutput_, old);
    }
    previousOutput_ = outputSelect_->currentData().toString();
    const auto config = outputProfiles_.value(previousOutput_);
    outputUrlInput_->setText(QString::fromStdString(config.url));
    outputSecretInput_->setText(QString::fromStdString(
        previousOutput_ == "whip" ? config.bearerToken
                                  : (previousOutput_ == "srt" ? config.passphrase : config.streamKey)));
    if (outputSecretRevealButton_) outputSecretRevealButton_->setChecked(false);
    outputSecretInput_->setEchoMode(QLineEdit::Password);
    outputStreamIdInput_->setText(QString::fromStdString(config.streamId));
    outputLatencySpin_->setValue(config.latencyMs);
    aacBitrateSpin_->setValue(config.aacBitrateKbps);
    switchingOutput_ = false;
    updateOutputControls();
    syncCodecUiState();
    updateResolutionGating();
    savePersistedSettings();
}

void SendTab::updateOutputControls() {
    if (!outputSelect_ || !audioCodecSelect_ || switchingOutput_) return;
    const QString protocol = outputSelect_->currentData().toString();
    const bool vdo = protocol == "vdo", srt = protocol == "srt", whip = protocol == "whip", rtsp = protocol.startsWith("rtsp");
    vdoTargetPanel_->setVisible(vdo);
    setFormRowVisible(advancedForm_, outputPanel_, !vdo);
    outputSummaryLabel_->setVisible(!vdo);
    outputSummaryLabel_->setText(QString::fromStdString(output::destinationLabel(outputConfigFromUi())));
    if (roomSection_) roomSection_->setVisible(vdo || whip);
    for (QWidget *field : std::initializer_list<QWidget *>{roomInput_, labelInput_, viewerLimitSpin_, roomModeLqCheck_}) {
        setFormRowVisible(roomForm_, field, vdo);
    }
    setFormRowVisible(roomForm_, iceModeSelect_, vdo || whip);
    for (QWidget *field : std::initializer_list<QWidget *>{codecSelect_, autoCodecFallbackCheck_, alphaWorkflowCheck_}) {
        setFormRowVisible(encodingForm_, field, vdo);
    }
    for (QWidget *field : std::initializer_list<QWidget *>{remoteControlCheck_, remoteControlTokenInput_}) {
        setFormRowVisible(advancedForm_, field, vdo);
    }
    iceModeSelect_->setToolTip(whip
        ? "WHIP uses the ICE servers advertised by its endpoint. Relay Only requires an advertised TURN server."
        : "Auto allows host, STUN/direct, and TURN relay candidates. ICE selects the working path automatically.");
    setFormRowVisible(outputForm_, outputStreamIdInput_, srt);
    setFormRowVisible(outputForm_, outputLatencySpin_, srt || protocol == "rist");
    const QString latencyLabel = protocol == "rist" ? "RIST recovery buffer" : "SRT latency";
    if (auto *label = qobject_cast<QLabel *>(outputForm_->labelForField(outputLatencySpin_))) label->setText(latencyLabel);
    outputLatencySpin_->setAccessibleName(latencyLabel);
    setFormRowVisible(outputForm_,
                      outputSecretInput_->parentWidget() == this
                          ? static_cast<QWidget *>(outputSecretInput_)
                          : outputSecretInput_->parentWidget(),
                      !rtsp && protocol != "file" && protocol != "udp" && protocol != "rist");
    outputSecretLabel_->setText(whip ? "Bearer token" : srt ? "Passphrase" : "Stream key");
    outputSecretInput_->setAccessibleName(whip ? "WHIP bearer token" : srt ? "SRT passphrase" : "RTMP stream key");
    outputSecretInput_->setPlaceholderText("Optional");
    outputUrlInput_->setPlaceholderText(
        whip ? "https://server.example/live/whip"
             : protocol == "udp" ? "udp://receiver.example:5000"
             : protocol == "rist" ? "rist://receiver.example:8194"
             : srt ? "srt://server.example:8890"
             : rtsp ? "rtsp://server.example:8554/live"
                    : "rtmps://server.example/live");
    outputUrlInput_->setToolTip(rtsp ? "Publishing URL from your RTSP server." : "Publishing URL supplied by your streaming server.");
    outputHelp_->setText(
        protocol == "udp" ? "H.264/AAC MPEG-TS for OBS or VLC on a trusted LAN."
        : protocol == "rist" ? "H.264/AAC MPEG-TS using RIST Main profile."
        : rtsp ? "H.264 video and 48 kHz AAC audio. Requires an RTSP publishing server."
        : whip ? "H.264 video and 48 kHz Opus audio. Enter the complete WHIP publishing endpoint."
        : srt ? "H.264 video and 48 kHz AAC audio. Caller mode connects to a listening receiver."
              : "H.264 video and 48 kHz AAC audio. Enter a server URL and stream key.");
    updateAudioEncodingControls();
    if (!isLive_) resetOperatorHealthUi();
}

void SendTab::updateAudioEncodingControls() {
    if (!audioCodecSelect_ || !audioRedCheck_) return;
    const auto protocol = outputSelect_ ? outputSelect_->currentData().toString() : QString("vdo");
    const bool vdo = protocol == "vdo";
    const bool aac = protocol == "srt" || protocol == "udp" || protocol == "rist" || protocol == "rtmp" || protocol.startsWith("rtsp");
    const bool multichannel = audioChannelsSelect_->currentData().toInt() == 6;
    if (auto *codecModel = qobject_cast<QStandardItemModel *>(audioCodecSelect_->model())) {
        if (auto *pcmItem = codecModel->item(audioCodecSelect_->findData("pcm"))) {
            pcmItem->setEnabled(!multichannel);
        }
    }
    if (multichannel && audioCodecSelect_->currentData().toString() == "pcm") {
        audioCodecSelect_->setCurrentIndex(std::max(0, audioCodecSelect_->findData("opus")));
        return;
    }
    const bool pcm = vdo && audioCodecSelect_->currentData().toString() == "pcm";
    setFormRowVisible(audioEncodingForm_, audioCodecSelect_, vdo);
    setFormRowVisible(audioEncodingForm_, audioRedCheck_, vdo);
    setFormRowVisible(audioEncodingForm_, audioBitrateSpin_, !aac);
    setFormRowVisible(audioEncodingForm_, aacBitrateSpin_, aac);
    const bool enabled = audioCodecSelect_->isEnabled();
    audioBitrateSpin_->setEnabled(enabled && !pcm);
    audioRedCheck_->setEnabled(enabled && !pcm && !multichannel);
    const bool mono = audioChannelsSelect_->currentData().toInt() == 1;
    audioEncodingNote_->setText(multichannel
        ? QString(aac ? "Six-channel AAC. Check that your destination accepts six channels."
                      : "Six-channel Opus keeps the selected bitrate and adds a second, lower-bitrate stereo fallback stream.")
        : aac ? QString("48 kHz AAC. Default: 128 kbps stereo. Changes apply on the next stream.")
        : pcm ? (mono ? "16-bit PCM: 48 kHz mono, 768 kbps before network overhead."
                      : "16-bit PCM: 32 kHz stereo, 1,024 kbps before network overhead.")
        : (audioBitrateSpin_->value() < 32
            ? QString("Very low bitrates reduce fidelity and may collapse stereo.")
            : QString("Default: 128 kbps stereo. Changes apply on the next stream.")));
}

void SendTab::syncRoomModeLqUiState() {
    if (!roomModeLqCheck_) return;
    const bool available = codecSelect_ && codecSelect_->currentData().toString() == QStringLiteral("h264");
    {
        QSignalBlocker blocker(roomModeLqCheck_);
        roomModeLqCheck_->setChecked(available && roomModeLqPreference_);
    }
    roomModeLqCheck_->setEnabled(configControlsEnabled_ && available);
    if (roomModeLqAvailabilityLabel_) roomModeLqAvailabilityLabel_->setVisible(!available);
}

void SendTab::syncCodecUiState() {
    syncRoomModeLqUiState();
    if (!encoderSelect_ || !codecSelect_) return;

    const bool externalOutput = isExternalOutput();
    const bool muxedOutput = outputSelect_ && ((outputSelect_->currentData().toString() == "srt" || outputSelect_->currentData().toString() == "udp" || outputSelect_->currentData().toString() == "rist") || (outputSelect_->currentData().toString() == "rtmp" || outputSelect_->currentData().toString().startsWith("rtsp")));
    const versus::video::VideoCodec selectedCodec = codecFromUiValue(effectiveCodecValue());
    const bool usesExternalFfmpeg = codecUsesExternalFfmpeg(selectedCodec);
    const QString mode = encoderSelect_->currentData().toString();
    const bool alphaWorkflowRequested = alphaWorkflowEffectiveForSelectedCodec();
    const bool packingSupported = alphaPackingSupportedForSource();
    if (alphaPackingSelect_) {
        const QString displayedPacking =
            packingSupported ? alphaPackingPreference_ : QStringLiteral("none");
        {
            QSignalBlocker blocker(alphaPackingSelect_);
            restoreComboByData(alphaPackingSelect_, displayedPacking);
        }
        alphaPackingSelect_->setEnabled(configControlsEnabled_ && packingSupported);
        alphaPackingSelect_->setToolTip(
            packingSupported ? alphaPackingTooltipFor(alphaWorkflowRequested)
                             : alphaPackingUnsupportedSourceTooltip());
    }
    const bool packingSelected = alphaPackingSelected();
    const bool alphaWorkflowEnabled = alphaWorkflowRequested && !packingSelected;
    const bool enableFfmpegFields = muxedOutput || mode == "ffmpeg_nvenc" || mode == "qsv" ||
        mode == "amf" || usesExternalFfmpeg || alphaWorkflowEnabled;
    if (ffmpegPathInput_) ffmpegPathInput_->setEnabled(configControlsEnabled_ && enableFfmpegFields);
    if (ffmpegOptionsInput_) ffmpegOptionsInput_->setEnabled(configControlsEnabled_ && enableFfmpegFields);

    const bool supportsAlpha = codecSupportsAlphaWorkflow(selectedCodec);
    if (packedBitrateAutoScaleCheck_) {
        packedBitrateAutoScaleCheck_->setEnabled(configControlsEnabled_ && packingSelected);
    }
    if (packedAlphaShoulderClampCheck_) {
        packedAlphaShoulderClampCheck_->setEnabled(packingSelected);
    }
    if (autoCodecFallbackCheck_) {
        const bool ladderCodec = selectedCodec == versus::video::VideoCodec::AV1 ||
                                 selectedCodec == versus::video::VideoCodec::H265;
        autoCodecFallbackCheck_->setEnabled(configControlsEnabled_ && !externalOutput && ladderCodec);
    }
    if (sendPacingCheck_) {
        const bool pacingSupported = versus::webrtc::sendPacingSupported(selectedCodec);
        {
            QSignalBlocker blocker(sendPacingCheck_);
            sendPacingCheck_->setChecked(pacingSupported && sendPacingPreference_);
        }
        sendPacingCheck_->setEnabled(pacingSupported);
        sendPacingCheck_->setToolTip(pacingSupported ? sendPacingTooltip() : sendPacingUnsupportedTooltip());
    }
    if (sendPacingQueueSpin_) {
        const bool pacingSupported = versus::webrtc::sendPacingSupported(selectedCodec);
        sendPacingQueueSpin_->setEnabled(pacingSupported);
        sendPacingQueueSpin_->setToolTip(pacingSupported ? sendPacingQueueTooltip() : sendPacingUnsupportedTooltip());
    }
    if (alphaWorkflowCheck_) {
        alphaWorkflowCheck_->setEnabled(configControlsEnabled_ && supportsAlpha && !packingSelected);
        alphaWorkflowCheck_->setText(alphaWorkflowTextFor(selectedCodec));
        alphaWorkflowCheck_->setToolTip(packingSelected ? packedModeAlphaWorkflowTooltip()
                                                        : alphaWorkflowTooltipFor(selectedCodec));
    }
    if (alphaBackgroundModeSelect_) {
        alphaBackgroundModeSelect_->setEnabled(configControlsEnabled_ && !alphaWorkflowEnabled && !packingSelected);
        alphaBackgroundModeSelect_->setToolTip(packingSelected
            ? packedModeAlphaBackgroundTooltip()
            : (alphaWorkflowEnabled
                ? "Alpha-preserving encode is enabled, so Spout Put keeps the source alpha instead of compositing a background."
                : "Composites transparent BGRA/Spout2 pixels over a solid color before encoding."));
    }
    if (alphaBackgroundColorButton_) {
        const bool backgroundEnabled = alphaBackgroundModeSelect_ &&
            alphaBackgroundModeSelect_->currentData().toString() != "none" &&
            !alphaWorkflowEnabled && !packingSelected;
        alphaBackgroundColorButton_->setEnabled(configControlsEnabled_ && backgroundEnabled);
        alphaBackgroundColorButton_->setToolTip(packingSelected ? packedModeBackgroundColorTooltip()
                                                                : alphaBackgroundColorTooltip());
    }
    if (codecSelect_) codecSelect_->setToolTip(codecTooltipFor(selectedCodec));
    if (codecNote_) codecNote_->setVisible(selectedCodec == versus::video::VideoCodec::H265);
    refreshFfmpegStatus();
}

void SendTab::updateResolutionGating() {
    if (resolutionSelect_ == nullptr) return;
    const bool packed = alphaPackingSelected();
    const versus::video::VideoCodec codec = codecFromUiValue(effectiveCodecValue());
    auto *model = qobject_cast<QStandardItemModel *>(resolutionSelect_->model());
    if (model == nullptr) return;

    bool anyBlocked = false;
    for (int index = 0; index < resolutionSelect_->count(); ++index) {
        const QString preset = resolutionSelect_->itemData(index).toString();
        const int separator = preset.indexOf(QLatin1Char('x'));
        const int width = separator > 0 ? preset.left(separator).toInt() : 0;
        const int height = separator > 0 ? preset.mid(separator + 1).toInt() : 0;
        const int packedWidth = packed ? width * 2 : width;
        const bool fits = width > 0 && height > 0 &&
                          versus::video::packedGeometryFitsEncoder(packedWidth, height, codec);
        if (QStandardItem *item = model->item(index)) {
            item->setEnabled(fits);
            item->setToolTip(fits ? QString()
                                  : QStringLiteral("A packed %1x%2 frame exceeds the %3 limit for this codec.")
                                        .arg(packedWidth).arg(height)
                                        .arg(QStringLiteral("%1x%2")
                                                 .arg(versus::video::packedGeometryLimits(codec).maxWidth)
                                                 .arg(versus::video::packedGeometryLimits(codec).maxHeight)));
        }
        anyBlocked = anyBlocked || !fits;
    }

    const int current = resolutionSelect_->currentIndex();
    if (current < 0 || !model->item(current)->isEnabled()) {
        const int fallbackIndex = resolutionSelect_->findData(QStringLiteral("1920x1080"));
        if (fallbackIndex >= 0 && model->item(fallbackIndex)->isEnabled()) {
            resolutionSelect_->setCurrentIndex(fallbackIndex);
        } else {
            for (int index = 0; index < resolutionSelect_->count(); ++index) {
                if (model->item(index)->isEnabled()) {
                    resolutionSelect_->setCurrentIndex(index);
                    break;
                }
            }
        }
    }
    if (resolutionGatingLabel_ != nullptr) resolutionGatingLabel_->setVisible(anyBlocked);
}

void SendTab::updateAlphaBackgroundColorButton() {
    if (!alphaBackgroundColorButton_) return;
    const QString hex = colorToHex(alphaBackgroundColor_);
    const QString textColor = readableTextColor(alphaBackgroundColor_);
    alphaBackgroundColorButton_->setText(hex);
    alphaBackgroundColorButton_->setStyleSheet(QString(
        "QPushButton { background-color: %1; color: %2; border: 1px solid #2a4158; border-radius: 6px; font-weight: 700; }"
        "QPushButton:focus { border: 2px solid %2; }"
        "QPushButton:disabled { background-color: #172330; color: #6f849a; }")
        .arg(hex, textColor));
}

void SendTab::chooseAlphaBackgroundColor() {
    const QColor chosen = QColorDialog::getColor(alphaBackgroundColor_, this, "Choose Alpha Background Color");
    if (!chosen.isValid()) return;
    alphaBackgroundColor_ = chosen;
    updateAlphaBackgroundColorButton();
    updateResolutionGating();
    savePersistedSettings();
}

void SendTab::refreshFfmpegStatus() {
    if (!ffmpegStatusLabel_) return;
    ++ffmpegProbeRevision_;
    ffmpegProbeRequested_ = false;
    if (ffmpegProbeTimer_) ffmpegProbeTimer_->stop();
    const bool muxedOutput = outputSelect_ && ((outputSelect_->currentData().toString() == "srt" || outputSelect_->currentData().toString() == "udp" || outputSelect_->currentData().toString() == "rist") || (outputSelect_->currentData().toString() == "rtmp" || outputSelect_->currentData().toString().startsWith("rtsp")));
    const bool alphaWorkflowSelected = alphaWorkflowEffectiveForSelectedCodec() && !alphaPackingSelected();
    const auto selectedCodec = codecFromUiValue(effectiveCodecValue());
    const bool needsFfmpeg = codecSelect_ &&
        (muxedOutput || codecUsesExternalFfmpeg(selectedCodec) ||
         (encoderSelect_ && (encoderSelect_->currentData().toString() == "ffmpeg_nvenc" ||
                             encoderSelect_->currentData().toString() == "qsv" ||
                             encoderSelect_->currentData().toString() == "amf")) ||
         alphaWorkflowSelected);
    if (!needsFfmpeg) {
        ffmpegStatusLabel_->setText(
            "Needed for VP9/AV1/H.265, FFmpeg NVENC, AMD AMF, Intel Quick Sync, or OBS alpha.");
        ffmpegStatusLabel_->setStyleSheet(QString("color: %1; font-size: 11px;").arg(COLOR_TEXT_DIM));
        return;
    }
    ffmpegStatusLabel_->setText("Checking ffmpeg.exe...");
    ffmpegStatusLabel_->setStyleSheet(QString("color: %1; font-size: 11px;").arg(COLOR_TEXT_DIM));
    ffmpegProbeRequested_ = true;
    if (!ffmpegProbeTimer_) {
        ffmpegProbeTimer_ = new QTimer(this);
        ffmpegProbeTimer_->setSingleShot(true);
        ffmpegProbeTimer_->setInterval(200);
        connect(ffmpegProbeTimer_, &QTimer::timeout, this, &SendTab::startFfmpegStatusProbe);
    }
    ffmpegProbeTimer_->start();
}

void SendTab::startFfmpegStatusProbe() {
    if (!ffmpegProbeRequested_ || ffmpegProbeWatcher_) return;
    ffmpegProbeRequested_ = false;
    const quint64 revision = ffmpegProbeRevision_;
    const std::string path = ffmpegPathInput_ ? ffmpegPathInput_->text().trimmed().toStdString() : std::string();
    auto *watcher = new QFutureWatcher<versus::video::FfmpegProbeInfo>(this);
    ffmpegProbeWatcher_ = watcher;
    connect(watcher, &QFutureWatcher<versus::video::FfmpegProbeInfo>::finished, this, [this, watcher, revision]() {
        const auto info = watcher->result();
        ffmpegProbeWatcher_ = nullptr;
        watcher->deleteLater();
        if (revision == ffmpegProbeRevision_) showFfmpegStatus(info);
        if (ffmpegProbeRequested_ && !ffmpegProbeTimer_->isActive()) startFfmpegStatusProbe();
    });
    watcher->setFuture(QtConcurrent::run([path]() {
        try {
            return versus::video::VideoEncoder::probeFfmpeg(path);
        } catch (const std::exception &error) {
            versus::video::FfmpegProbeInfo info;
            info.error = error.what();
            return info;
        } catch (...) {
            versus::video::FfmpegProbeInfo info;
            info.error = "Unexpected FFmpeg probe failure";
            return info;
        }
    }));
}

void SendTab::showFfmpegStatus(const versus::video::FfmpegProbeInfo &info) {
    const bool alphaWorkflowSelected = alphaWorkflowEffectiveForSelectedCodec() && !alphaPackingSelected();
    const auto selectedCodec = codecFromUiValue(effectiveCodecValue());
    if (!info.error.empty()) {
        ffmpegStatusLabel_->setText(QString("FFmpeg unavailable: %1. Choose a working FFmpeg path or repair the bundled installation.")
            .arg(QString::fromStdString(info.error)));
        ffmpegStatusLabel_->setStyleSheet(QString("color: %1; font-size: 11px; font-weight: 600;").arg(COLOR_YELLOW));
        return;
    }
    if (!info.resolved) {
        ffmpegStatusLabel_->setText("ffmpeg.exe not found. Use the bundled FFmpeg or a compatible custom path for the selected codec/workflow.");
        ffmpegStatusLabel_->setStyleSheet(QString("color: %1; font-size: 11px; font-weight: 600;").arg(COLOR_YELLOW));
        return;
    }
    const bool selectedVp9 = selectedCodec == versus::video::VideoCodec::VP9;
    const bool needsLibvpxVp9 = selectedVp9 || (alphaWorkflowSelected && selectedCodec == versus::video::VideoCodec::H264);
    const QString source = info.userOverride ? QStringLiteral("custom")
                                             : (info.bundled ? QStringLiteral("bundled") : QStringLiteral("development"));
    QString status = QString("Using %1 FFmpeg: %2").arg(source, QString::fromStdString(info.path));
    if (!info.version.empty()) status += QString("\n%1").arg(QString::fromStdString(info.version));
    if (info.gplEnabled || info.nonfreeEnabled) {
        status += "\nWarning: GPL/nonfree flags detected.";
        ffmpegStatusLabel_->setStyleSheet(QString("color: %1; font-size: 11px; font-weight: 600;").arg(COLOR_YELLOW));
        ffmpegStatusLabel_->setText(status);
        return;
    }
    if (needsLibvpxVp9 && !info.hasLibvpxVp9) {
        status += "\nMissing libvpx-vp9; VP9 alpha will not start.";
        ffmpegStatusLabel_->setStyleSheet(QString("color: %1; font-size: 11px; font-weight: 600;").arg(COLOR_YELLOW));
        ffmpegStatusLabel_->setText(status);
        return;
    }
    if (needsLibvpxVp9) {
        status += alphaWorkflowSelected ? "\nlibvpx-vp9 available; the alpha mask is CPU encoded."
                                        : "\nlibvpx-vp9 available.";
    }
    ffmpegStatusLabel_->setText(status);
    ffmpegStatusLabel_->setStyleSheet(QString("color: %1; font-size: 11px;").arg(COLOR_TEXT_DIM));
}

int SendTab::requestedBitrateKbps() const {
    const int presetValue = bitrateSelect_ ? bitrateSelect_->currentData().toInt() : 0;
    if (presetValue > 0) return presetValue;
    return customBitrateSpin_ ? customBitrateSpin_->value() : 12000;
}

bool SendTab::alphaPackingSupportedForSource() const {
    return sourceModeSelect_ &&
        sourceModeSelect_->currentData().toString() == QStringLiteral("spout");
}

bool SendTab::alphaPackingSelected() const {
    return alphaPackingSupportedForSource() &&
        alphaPackingSelect_ &&
        alphaPackingFromUiValue(alphaPackingSelect_->currentData().toString()) != versus::video::AlphaPacking::None;
}

bool SendTab::packedBitrateAutoScaleActive() const {
    return alphaPackingSelected() &&
        packedBitrateAutoScaleCheck_ && packedBitrateAutoScaleCheck_->isChecked() &&
        alphaPackingFromUiValue(alphaPackingSelect_->currentData().toString()) == versus::video::AlphaPacking::SideBySideHorizontal;
}

int SendTab::selectedBitrateKbps() const {
    const int requested = requestedBitrateKbps();
    if (!packedBitrateAutoScaleActive()) return requested;
    const int minimum = customBitrateSpin_ ? customBitrateSpin_->minimum() : 500;
    const int maximum = customBitrateSpin_ ? customBitrateSpin_->maximum() : 50000;
    const long long scaledTarget = static_cast<long long>(requested) * 3 / 2;
    return static_cast<int>(std::clamp(scaledTarget, static_cast<long long>(minimum), static_cast<long long>(maximum)));
}

QString SendTab::audioSourceSummaryText() const {
    if (!audioSourceSelect_) return QStringLiteral("Primary: -");
    const QString text = audioSourceSelect_->currentText().trimmed();
    const QString mode = audioSourceSelect_->currentData().toString();
    const bool includeMic = includeMicrophoneCheck_ && includeMicrophoneCheck_->isChecked();
    if (mode == "none") return includeMic ? QStringLiteral("Primary: Microphone/input") : QStringLiteral("Primary: No audio");
    if (mode == "default-microphone") return QStringLiteral("Primary: Microphone/input");
    const int gain = primaryAudioGainSpin_ ? primaryAudioGainSpin_->value() : 100;
    return QStringLiteral("Primary: %1 (%2%)").arg(text.isEmpty() ? QStringLiteral("-") : text).arg(gain);
}

QString SendTab::microphoneSourceSummaryText() const {
    if (microphoneMuteButton_ && microphoneMuteButton_->isEnabled() && microphoneMuteButton_->isChecked()) return "Mic/input: Muted";
    const QString primarySource = audioSourceSelect_ ? audioSourceSelect_->currentData().toString() : QString();
    if (primarySource == QStringLiteral("default-microphone")) return QStringLiteral("Mic/input: Primary source");
    if (!includeMicrophoneCheck_ || !includeMicrophoneCheck_->isChecked()) return QStringLiteral("Mic/input: Off");
    const QString text = microphoneDeviceSelect_ ? microphoneDeviceSelect_->currentText().trimmed() : QString();
    const int gain = microphoneAudioGainSpin_ ? microphoneAudioGainSpin_->value() : 100;
    return QStringLiteral("Mic/input: %1 (%2%)").arg(text.isEmpty() ? QStringLiteral("Windows default") : text).arg(gain);
}

void SendTab::updateAudioMeter(QProgressBar *meter, QLabel *label, float rms, float peak) {
    if (!meter || !label) return;
    double db = (rms > 1.0e-6f) ? (20.0 * std::log10(static_cast<double>(rms))) : -90.0;
    db = std::clamp(db, -90.0, 0.0);
    int meterPct = static_cast<int>(std::round(((db + 60.0) / 60.0) * 100.0));
    meterPct = std::clamp(meterPct, 0, 100);
    meterPct = std::max(meterPct, static_cast<int>(std::round(std::clamp(peak, 0.0f, 1.0f) * 100.0f)));
    meter->setValue(meterPct);
    label->setText(db <= -89.0 ? QStringLiteral("-inf dB") : QString("%1 dB").arg(db, 0, 'f', 1));
    QString meterColor = COLOR_ACCENT;
    if (meterPct >= 85) meterColor = COLOR_RED;
    else if (meterPct >= 65) meterColor = COLOR_YELLOW;
    applyStyleSheetIfChanged(meter, QString(
        "QProgressBar { border: 1px solid #2f4254; border-radius: 4px; background: #0d1620; }"
        "QProgressBar::chunk { background-color: %1; border-radius: 3px; }").arg(meterColor));
}

void SendTab::refreshMuteButtons() {
    if (!primaryMuteButton_ || !microphoneMuteButton_) return;
    const QString primaryMode = audioSourceSelect_ ? audioSourceSelect_->currentData().toString() : QStringLiteral("none");
    const bool primaryActive = primaryMode != QStringLiteral("none") && primaryMode != QStringLiteral("default-microphone");
    const bool micActive = microphoneDeviceSelect_ && microphoneDeviceSelect_->currentData().toString() != QStringLiteral("none");
    const bool show = isLive_;

    const QString liveStyle = QStringLiteral(
        "QPushButton { background-color: %1; color: %2; border: none; border-radius: 4px; "
        "padding: 3px 8px; font-weight: 600; }").arg(COLOR_ACCENT, COLOR_ACCENT_TEXT);
    const QString mutedStyle = QStringLiteral(
        "QPushButton { background-color: %1; color: %2; border: none; border-radius: 4px; "
        "padding: 3px 8px; font-weight: 600; }").arg(COLOR_RED, COLOR_TEXT);

    const bool primaryMuted = primaryMuteButton_->isChecked();
    primaryMuteButton_->setVisible(show && primaryActive);
    primaryMuteButton_->setEnabled(show && primaryActive);
    primaryMuteButton_->setText(primaryMuted ? QStringLiteral("Unmute") : QStringLiteral("Mute"));
    applyStyleSheetIfChanged(primaryMuteButton_, primaryMuted ? mutedStyle : liveStyle);

    const bool micMuted = microphoneMuteButton_->isChecked();
    microphoneMuteButton_->setVisible(show && micActive);
    microphoneMuteButton_->setEnabled(show && micActive);
    microphoneMuteButton_->setText(micMuted ? QStringLiteral("Unmute") : QStringLiteral("Mute"));
    applyStyleSheetIfChanged(microphoneMuteButton_, micMuted ? mutedStyle : liveStyle);

    if (muteHeaderLabel_) muteHeaderLabel_->setVisible(show && (primaryActive || micActive));
}

void SendTab::refreshLiveTweaks() {
    if (!liveBitrateSpin_ || !liveBitrateCurrentLabel_) return;
    const int current = selectedBitrateKbps();
    liveBitrateSpin_->setEnabled(isLive_);
    if (liveBitrateApplyButton_) liveBitrateApplyButton_->setEnabled(isLive_);
    {
        const QSignalBlocker blocker(liveBitrateSpin_);
        liveBitrateSpin_->setValue(current);
    }
    liveBitrateCurrentLabel_->setText(QStringLiteral("%1 kbps").arg(current));
}

void SendTab::applyLiveBitrate(int kbps) {
    if (!isLive_ || kbps <= 0) return;
    if (deps_.supervisor && deps_.supervisor->workerRunning(deps_.slot)) {
        deps_.supervisor->setLiveBitrate(deps_.slot, kbps);
    } else if (deps_.testCore && !deps_.testCore->setRuntimeVideoBitrate(kbps)) {
        updateStatus("Live bitrate change was rejected by the encoder.", "error");
        return;
    }
    if (liveBitrateCurrentLabel_) liveBitrateCurrentLabel_->setText(QStringLiteral("%1 kbps").arg(kbps));
    updateStatus(QStringLiteral("Video bitrate set to %1 kbps").arg(kbps), QStringLiteral("live"));
}

void SendTab::resetOperatorHealthUi() {
    if (connectionHealthLabel_) {
        connectionHealthLabel_->setText(outputSelect_ && outputSelect_->currentData().toString() != "vdo"
            ? QString::fromStdString(output::destinationLabel(outputConfigFromUi())) + " | Not publishing"
            : QStringLiteral("ICE: - | Selected path: - | Peers: 0"));
        applyStyleSheetIfChanged(connectionHealthLabel_, QString("color: %1;").arg(COLOR_TEXT_DIM));
    }
    if (connectionMediaLabel_) {
        connectionMediaLabel_->setText("Codec: - | FPS: - | Resolution: - | Bitrate: -");
        applyStyleSheetIfChanged(connectionMediaLabel_, QString("color: %1;").arg(COLOR_TEXT_DIM));
    }
    if (systemResourceLabel_) {
        systemResourceLabel_->setText("System: CPU - | RAM -");
        applyStyleSheetIfChanged(systemResourceLabel_, QString("color: %1;").arg(COLOR_TEXT_DIM));
    }
    if (connectionIssueLabel_) {
        connectionIssueLabel_->setText("Drops/encode/video/audio send: 0/0/0/0 | Last disconnect: none");
        applyStyleSheetIfChanged(connectionIssueLabel_, QString("color: %1;").arg(COLOR_TEXT_DIM));
    }
    if (primaryAudioSourceLabel_) primaryAudioSourceLabel_->setText(audioSourceSummaryText());
    if (microphoneAudioSourceLabel_) microphoneAudioSourceLabel_->setText(microphoneSourceSummaryText());
    updateAudioMeter(audioMeter_, audioLevelLabel_, 0.0f, 0.0f);
    updateAudioMeter(primaryAudioMeter_, primaryAudioLevelLabel_, 0.0f, 0.0f);
    updateAudioMeter(microphoneAudioMeter_, microphoneAudioLevelLabel_, 0.0f, 0.0f);
}

void SendTab::updateOperatorHealthUi(const versus::app::ConnectionHealth &health) {
    const QString iceMode = QString::fromStdString(health.iceMode.empty() ? std::string("-") : health.iceMode);
    const QString candidatePath = QString::fromStdString(health.candidatePath.empty() ? std::string("-") : health.candidatePath);
    if (connectionHealthLabel_) {
        connectionHealthLabel_->setText(QString("ICE: %1 | Selected path: %2 | Peers: %3 (%4 HQ / %5 LQ, V%6/A%7)")
            .arg(iceMode, candidatePath)
            .arg(health.peerCount).arg(health.hqPeerCount).arg(health.lqPeerCount)
            .arg(health.activeVideoPeers).arg(health.activeAudioPeers));
        const bool relayPath = candidatePath.contains("Relay", Qt::CaseInsensitive);
        applyStyleSheetIfChanged(connectionHealthLabel_, QString("color: %1;").arg(relayPath ? COLOR_YELLOW : COLOR_TEXT_DIM));
    }
    if (connectionMediaLabel_) {
        const QString codec = QString::fromStdString(health.codec.empty() ? std::string("-") : health.codec);
        const QString resolution = (health.width > 0 && health.height > 0)
            ? QString("%1x%2").arg(health.width).arg(health.height) : QStringLiteral("-");
        connectionMediaLabel_->setText(QString("Codec: %1 | FPS: %2 | Sent: %3 | Bitrate: %4 kbps video / %5 kbps audio")
            .arg(codec).arg(health.frameRate, 0, 'f', 1).arg(resolution)
            .arg(health.videoBitrateKbps, 0, 'f', 0).arg(health.audioBitrateKbps, 0, 'f', 0));
        applyStyleSheetIfChanged(connectionMediaLabel_, QString("color: %1;").arg(COLOR_TEXT_DIM));
    }
    if (systemResourceLabel_) {
        systemResourceLabel_->setText(QString("System: CPU %1 | RAM %2")
            .arg(percentText(health.systemCpuPercent), percentText(health.systemMemoryPercent)));
        applyStyleSheetIfChanged(systemResourceLabel_,
            QString("color: %1;").arg(systemResourceColor(health.systemCpuPercent, health.systemMemoryPercent)));
    }
    if (connectionIssueLabel_) {
        const QString lastDisconnect = health.lastPeerDisconnectReason.empty()
            ? QStringLiteral("none") : QString::fromStdString(health.lastPeerDisconnectReason);
        QString issueText = QString("Drops/encode/video/audio send: %1 (%2/s, %3 of them stalled) / %4 / %5 / %6 | Last disconnect: %7")
            .arg(static_cast<qulonglong>(health.videoFramesDropped))
            .arg(health.droppedFrameRate, 0, 'f', 1)
            .arg(static_cast<qulonglong>(health.videoFramesDroppedExpiredSlot))
            .arg(static_cast<qulonglong>(health.videoEncodeFailures + health.videoEncodeTimeouts))
            .arg(static_cast<qulonglong>(health.videoSendFailures))
            .arg(static_cast<qulonglong>(health.audioSendFailures))
            .arg(lastDisconnect);
        if (health.sendPacingActive) {
            issueText += QString(" | Pacer: %1 B queued, %2 unpaced")
                .arg(static_cast<qulonglong>(health.pacerQueuedBytes))
                .arg(static_cast<qulonglong>(health.pacerOverflowPackets));
            if (health.pacerSendFailures > 0) {
                issueText += QString(", %1 send failures").arg(static_cast<qulonglong>(health.pacerSendFailures));
            }
        }
        connectionIssueLabel_->setText(issueText);
        const bool pacerReleasedUnpaced = health.sendPacingActive && (health.pacerQueuedBytes > 0 || health.pacerSendFailures > 0);
        const bool hasFailures = health.videoFramesDropped > 0 || health.videoEncodeFailures > 0 ||
                                 health.videoEncodeTimeouts > 0 || health.videoSendFailures > 0 ||
                                 health.audioSendFailures > 0 || pacerReleasedUnpaced;
        applyStyleSheetIfChanged(connectionIssueLabel_, QString("color: %1;").arg(hasFailures ? COLOR_YELLOW : COLOR_TEXT_DIM));
    }
    if (hasLastWorkerStats_ && lastWorkerStats_.isExternalOutput) {
        const auto &status = lastWorkerStats_.outputStatus;
        const auto config = outputConfigFromUi();
        if (connectionHealthLabel_) {
            connectionHealthLabel_->setText(QString::fromStdString(output::destinationLabel(config)) +
                QString(" | Reconnects: %1 | Queued: %2 KiB").arg(status.reconnects).arg(status.queuedBytes / 1024));
        }
        if (connectionMediaLabel_) {
            const bool aac = config.protocol != output::Protocol::Whip;
            const bool audioEnabled = audioSourceSelect_->currentData().toString() != "none" || includeMicrophoneCheck_->isChecked();
            connectionMediaLabel_->setText(QString("H.264 | %1x%2 | %3 fps | %4%5")
                .arg(health.width).arg(health.height).arg(health.frameRate, 0, 'f', 1)
                .arg(audioEnabled ? (aac ? "AAC audio" : "Opus audio") : "No audio")
                .arg(audioEnabled && aac ? QString(" (%1 kbps target)").arg(config.aacBitrateKbps) : QString()));
        }
    }
}

void SendTab::setConfigControlsEnabled(bool enabled) {
    configControlsEnabled_ = enabled;
    for (QWidget *field : std::initializer_list<QWidget *>{outputSelect_, outputUrlInput_, outputSecretInput_,
            outputSecretRevealButton_, outputStreamIdInput_, outputLatencySpin_, aacBitrateSpin_}) {
        if (field) field->setEnabled(enabled);
    }
    if (!enabled && outputSecretRevealButton_) outputSecretRevealButton_->setChecked(false);
    if (windowListWidget_) windowListWidget_->setEnabled(enabled);
    if (sourceModeSelect_) sourceModeSelect_->setEnabled(enabled);
    if (cameraResolutionSelect_) cameraResolutionSelect_->setEnabled(enabled);
    if (cameraFpsSelect_) cameraFpsSelect_->setEnabled(enabled);
    if (streamIdInput_) streamIdInput_->setEnabled(enabled);
    if (passwordInput_) passwordInput_->setEnabled(enabled);
    setSensitiveRevealEnabled(passwordInput_, passwordRevealButton_, enabled, "password");
    for (CollapsibleSection *section : {roomSection_, audioSection_, encodingSection_, advancedSection_}) {
        if (section) section->setEnabled(enabled);
    }
    if (roomInput_) roomInput_->setEnabled(enabled);
    if (labelInput_) labelInput_->setEnabled(enabled);
    if (resolutionSelect_) resolutionSelect_->setEnabled(enabled);
    if (fpsSelect_) fpsSelect_->setEnabled(enabled);
    if (bitrateSelect_) bitrateSelect_->setEnabled(enabled);
    if (customBitrateSpin_) {
        const bool customBitrateSelected = bitrateSelect_ && bitrateSelect_->currentData().toInt() <= 0;
        customBitrateSpin_->setEnabled(enabled && customBitrateSelected);
    }
    if (viewerLimitSpin_) viewerLimitSpin_->setEnabled(enabled);
    if (iceModeSelect_) iceModeSelect_->setEnabled(enabled);
    if (audioSourceSelect_) audioSourceSelect_->setEnabled(enabled);
    if (audioBitrateSpin_) audioBitrateSpin_->setEnabled(enabled);
    if (audioChannelsSelect_) audioChannelsSelect_->setEnabled(enabled);
    if (audioCodecSelect_) audioCodecSelect_->setEnabled(enabled);
    updateAudioEncodingControls();
    if (includeMicrophoneCheck_) includeMicrophoneCheck_->setEnabled(enabled);
    if (microphoneDeviceSelect_) microphoneDeviceSelect_->setEnabled(enabled);
    if (primaryAudioGainSpin_) primaryAudioGainSpin_->setEnabled(enabled);
    if (microphoneAudioGainSpin_) microphoneAudioGainSpin_->setEnabled(enabled);
    if (audioLimiterCheck_) audioLimiterCheck_->setEnabled(enabled);
    if (remoteControlCheck_) remoteControlCheck_->setEnabled(enabled);
    if (remoteControlTokenInput_) {
        const bool remoteControlEnabled = remoteControlCheck_ && remoteControlCheck_->isChecked();
        remoteControlTokenInput_->setEnabled(enabled && remoteControlEnabled);
        setSensitiveRevealEnabled(remoteControlTokenInput_, remoteControlTokenRevealButton_,
                                  enabled && remoteControlEnabled, "control token");
    }
    if (encoderSelect_) encoderSelect_->setEnabled(enabled);
    if (codecSelect_) codecSelect_->setEnabled(enabled);
    for (auto *slotButton : connectionPresetSlots_) if (slotButton) slotButton->setEnabled(enabled);
    if (connectionPresetSave_) connectionPresetSave_->setEnabled(enabled);
    if (connectionPresetAddSlots_) connectionPresetAddSlots_->setEnabled(enabled);
    for (auto *chip : qualityPresetChips_) if (chip) chip->setEnabled(enabled);
    if (qualityPresetSave_) qualityPresetSave_->setEnabled(enabled);
    if (qualityPresetAddSlots_) qualityPresetAddSlots_->setEnabled(enabled);

    if (enabled) onBitratePresetChanged(bitrateSelect_ ? bitrateSelect_->currentIndex() : 0);
    refreshMuteButtons();
    refreshLiveTweaks();
    syncCodecUiState();
    refreshQualityPresetChips();
}

void SendTab::buildConnectionPresetBar(QVBoxLayout *layout) {
    connectionPresetBar_ = new QWidget(this);
    connectionPresetBar_->setObjectName("connectionPresetBar");
    auto *outer = new QVBoxLayout(connectionPresetBar_);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(4);

    auto *grid = new QGridLayout();
    grid->setSpacing(4);
    for (int i = 0; i < presets::kMaxConnectionSlots; ++i) {
        auto *button = new QPushButton(connectionPresetBar_);
        button->setObjectName(QStringLiteral("connectionPresetSlot") + QString::number(i));
        button->setMinimumHeight(28);
        button->setCursor(Qt::PointingHandCursor);
        button->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(button, &QPushButton::clicked, this, [this, i]() {
            if (configControlsEnabled_) applyConnectionPreset(i);
        });
        connect(button, &QWidget::customContextMenuRequested, this,
                [this, i, button](const QPoint &position) {
            if (!configControlsEnabled_) return;
            QSettings settings = presets::uiSettings();
            const int count = presets::slotCount(settings, presets::StoreKind::Connection);
            if (i >= count) return;
            const auto preset = presets::loadConnection(settings, i);
            QMenu menu(this);
            menu.addAction(QStringLiteral("Rename…"), this, [this, i, preset]() {
                bool ok = false;
                const QString current = preset ? preset->name : QString();
                const QString name = QInputDialog::getText(this, QStringLiteral("Rename preset"),
                                                           QStringLiteral("Preset name"),
                                                           QLineEdit::Normal, current, &ok);
                if (!ok || name.trimmed().isEmpty()) return;
                QSettings s = presets::uiSettings();
                auto updated = presets::loadConnection(s, i);
                if (!updated) return;
                updated->name = name.trimmed();
                presets::saveConnection(s, i, *updated);
                refreshConnectionPresetBar();
                emit presetsChanged();
                emit titleContextChanged(deps_.slot);
            });
            if (preset) {
                menu.addAction(QStringLiteral("Overwrite with current fields"), this, [this, i, preset]() {
                    QSettings s = presets::uiSettings();
                    if (presets::loadConnection(s, i)) saveConnectionPresetAs(i, preset->name);
                });
                menu.addAction(QStringLiteral("Clear"), this, [this, i]() {
                    if (QMessageBox::question(this, QStringLiteral("Clear preset"),
                                              QStringLiteral("Clear this preset slot?")) != QMessageBox::Yes) {
                        return;
                    }
                    clearConnectionPreset(i);
                });
            }
            QSettings trailing = presets::uiSettings();
            const int slotCount = presets::slotCount(trailing, presets::StoreKind::Connection);
            if (slotCount > presets::kDefaultConnectionSlots &&
                !presets::loadConnection(trailing, slotCount - 1).has_value()) {
                menu.addAction(QStringLiteral("Remove empty slots"), this, [this]() { removeEmptyTrailingSlots(); });
            }
            menu.exec(button->mapToGlobal(position));
        });
        grid->addWidget(button, i / 6, i % 6);
        connectionPresetSlots_.append(button);
    }
    outer->addLayout(grid);

    auto *actions = new QHBoxLayout();
    connectionPresetSave_ = new QPushButton(QStringLiteral("Save preset…"), connectionPresetBar_);
    connectionPresetSave_->setObjectName("connectionPresetSave");
    connectionPresetSave_->setCursor(Qt::PointingHandCursor);
    connect(connectionPresetSave_, &QPushButton::clicked, this, [this]() {
        const int target = chooseSaveSlot(presets::StoreKind::Connection);
        if (target < 0) {
            QMessageBox::information(this, QStringLiteral("Save preset"),
                                     QStringLiteral("Every preset slot is full. Right-click a slot to overwrite it."));
            return;
        }
        saveConnectionPreset(target);
    });
    actions->addWidget(connectionPresetSave_);

    connectionPresetAddSlots_ = new QPushButton(QStringLiteral("Add slots"), connectionPresetBar_);
    connectionPresetAddSlots_->setObjectName("connectionPresetAddSlots");
    connectionPresetAddSlots_->setCursor(Qt::PointingHandCursor);
    connect(connectionPresetAddSlots_, &QPushButton::clicked, this, [this]() {
        QSettings settings = presets::uiSettings();
        presets::growSlots(settings, presets::StoreKind::Connection);
        refreshConnectionPresetBar();
        emit presetsChanged();
    });
    actions->addWidget(connectionPresetAddSlots_);
    actions->addStretch(1);
    outer->addLayout(actions);

    layout->addWidget(connectionPresetBar_);
}

void SendTab::refreshPresetsFromStore() {
    refreshConnectionPresetBar();
    refreshQualityPresetChips();
    updatePresetProvenance();
    emit titleContextChanged(deps_.slot);
}

void SendTab::refreshConnectionPresetBar() {
    if (!connectionPresetBar_) return;
    QSettings settings = presets::uiSettings();
    const int count = presets::slotCount(settings, presets::StoreKind::Connection);

    std::optional<presets::ConnectionPreset> activePreset;
    if (activeConnectionSlot_ >= 0) activePreset = presets::loadConnection(settings, activeConnectionSlot_);
    std::optional<presets::QualitySettings> overrideValues;
    QString overrideName;
    if (activeQualityOverride_ >= 0) {
        if (const auto overridePreset = presets::loadQuality(settings, activeQualityOverride_)) {
            overrideValues = overridePreset->quality;
            overrideName = overridePreset->name;
        }
    }
    const presets::ChipState activeState = presets::chipState(
        activePreset, activeQualityOverride_, currentIdentity(), currentQuality(), overrideValues, overrideName);

    bool allFilled = true;
    for (int i = 0; i < connectionPresetSlots_.size(); ++i) {
        auto *button = connectionPresetSlots_[i];
        const bool visible = i < count;
        button->setVisible(visible);
        if (!visible) continue;

        const auto preset = presets::loadConnection(settings, i);
        if (!preset) {
            button->setText(QStringLiteral("Empty"));
            button->setToolTip(QStringLiteral("Save a preset into this slot"));
            button->setProperty("presetActive", false);
            allFilled = false;
        } else {
            QString label = preset->name;
            if (i == activeConnectionSlot_ && activeState.identityDirty) label += QStringLiteral(" *");
            if (label.size() > 18) label = label.left(17) + QChar(0x2026);
            button->setText(label);
            button->setToolTip(QStringLiteral("%1\nroom: %2\npassword: %3\n%4")
                                   .arg(preset->name, preset->identity.room,
                                        presets::maskedPassword(preset->identity.password),
                                        presets::presetSummary(*preset)));
            button->setProperty("presetActive", i == activeConnectionSlot_);
        }
        button->style()->unpolish(button);
        button->style()->polish(button);
        button->setEnabled(configControlsEnabled_);
    }

    if (connectionPresetAddSlots_) {
        connectionPresetAddSlots_->setVisible(allFilled && count < presets::kMaxConnectionSlots);
        connectionPresetAddSlots_->setEnabled(configControlsEnabled_);
    }
    if (connectionPresetSave_) connectionPresetSave_->setEnabled(configControlsEnabled_);
}

presets::IdentitySettings SendTab::currentIdentity() const {
    presets::IdentitySettings identity;
    identity.stream = streamIdInput_ ? streamIdInput_->text().trimmed() : QString();
    identity.room = roomInput_ ? roomInput_->text().trimmed() : QString();
    identity.password = passwordInput_ ? passwordInput_->text() : QString();
    identity.label = labelInput_ ? labelInput_->text() : QString();
    identity.audioSource = audioSourceSelect_ ? audioSourceSelect_->currentData().toString() : QStringLiteral("selected-window");
    identity.includeMicrophone = includeMicrophoneCheck_ && includeMicrophoneCheck_->isChecked();
    identity.microphoneDeviceId = microphoneDeviceSelect_ ? microphoneDeviceSelect_->currentData().toString() : QString();
    return identity;
}

presets::QualitySettings SendTab::currentQuality() const {
    presets::QualitySettings quality;
    quality.resolution = resolutionSelect_ ? resolutionSelect_->currentText().trimmed() : quality.resolution;
    quality.fps = fpsSelect_ ? fpsSelect_->currentData().toInt() : quality.fps;
    quality.bitratePresetKbps = bitrateSelect_ ? bitrateSelect_->currentData().toInt() : quality.bitratePresetKbps;
    quality.customBitrateKbps = customBitrateSpin_ ? customBitrateSpin_->value() : quality.customBitrateKbps;
    quality.encoderMode = encoderSelect_ ? encoderSelect_->currentData().toString() : quality.encoderMode;
    return quality;
}

void SendTab::applyIdentityToUi(const presets::IdentitySettings &identity) {
    if (streamIdInput_) streamIdInput_->setText(sanitizeStreamTargetForUi(identity.stream));
    if (roomInput_) roomInput_->setText(identity.room);
    if (passwordInput_) {
        passwordInput_->setText(identity.password);
        if (passwordRevealButton_) passwordRevealButton_->setChecked(false);
        passwordInput_->setEchoMode(QLineEdit::Password);
    }
    if (labelInput_) labelInput_->setText(identity.label);
    if (audioSourceSelect_) {
        const int index = audioSourceSelect_->findData(identity.audioSource);
        if (index >= 0) audioSourceSelect_->setCurrentIndex(index);
    }
    if (includeMicrophoneCheck_) includeMicrophoneCheck_->setChecked(identity.includeMicrophone);
    if (microphoneDeviceSelect_ && !identity.microphoneDeviceId.isEmpty()) {
        const int index = microphoneDeviceSelect_->findData(identity.microphoneDeviceId);
        if (index >= 0) microphoneDeviceSelect_->setCurrentIndex(index);
    }
}

void SendTab::applyQualityToUi(const presets::QualitySettings &quality) {
    if (resolutionSelect_ != nullptr) {
        const QString preset = resolutionPresetFor(quality.resolution);
        const int index = preset.isEmpty() ? -1 : resolutionSelect_->findData(preset);
        if (index >= 0) {
            resolutionSelect_->setCurrentIndex(index);
        } else {
            resolutionSelect_->setCurrentIndex(std::max(0, resolutionSelect_->findData(QStringLiteral("1920x1080"))));
        }
        updateResolutionGating();
    }
    if (fpsSelect_) {
        const int index = fpsSelect_->findData(quality.fps);
        if (index >= 0) fpsSelect_->setCurrentIndex(index);
    }
    if (bitrateSelect_) {
        int index = bitrateSelect_->findData(quality.bitratePresetKbps);
        if (index < 0) index = bitrateSelect_->findData(-1);
        if (index >= 0) bitrateSelect_->setCurrentIndex(index);
    }
    if (customBitrateSpin_) customBitrateSpin_->setValue(quality.customBitrateKbps);
    if (encoderSelect_) {
        const int index = encoderSelect_->findData(quality.encoderMode);
        if (index >= 0) encoderSelect_->setCurrentIndex(index);
    }
}

void SendTab::persistActivePresetSlots() {
    if (!deps_.persistedSettingsEnabled) return;
    QSettings settings = presets::uiSettings();
    settings.setValue(settingsKey("ui/activeConnectionPreset"), activeConnectionSlot_);
    settings.setValue(settingsKey("ui/activeQualityOverride"), activeQualityOverride_);
    settings.sync();
}

void SendTab::applyConnectionPreset(int presetSlot) {
    QSettings settings = presets::uiSettings();
    const auto preset = presets::loadConnection(settings, presetSlot);
    if (!preset) return;

    applyIdentityToUi(preset->identity);
    std::optional<presets::QualitySettings> overrideValues;
    if (activeQualityOverride_ >= 0) {
        if (const auto overridePreset = presets::loadQuality(settings, activeQualityOverride_)) {
            overrideValues = overridePreset->quality;
        }
    }
    const bool keepOverride = overrideValues.has_value() && !presets::qualityEquals(*overrideValues, preset->quality);
    if (!keepOverride) activeQualityOverride_ = -1;
    applyQualityToUi(keepOverride ? *overrideValues : preset->quality);

    activeConnectionSlot_ = presetSlot;
    persistActivePresetSlots();
    savePersistedSettings();
    refreshConnectionPresetBar();
    emit titleContextChanged(deps_.slot);
}

void SendTab::saveConnectionPresetAs(int presetSlot, const QString &name) {
    presets::ConnectionPreset preset;
    preset.name = name;
    preset.identity = currentIdentity();
    preset.quality = currentQuality();

    QSettings settings = presets::uiSettings();
    presets::saveConnection(settings, presetSlot, preset);
    activeConnectionSlot_ = presetSlot;
    persistActivePresetSlots();
    refreshConnectionPresetBar();
    emit presetsChanged();
    emit titleContextChanged(deps_.slot);
}

void SendTab::saveConnectionPreset(int presetSlot) {
    presets::ConnectionPreset current;
    current.identity = currentIdentity();
    current.quality = currentQuality();

    QString defaultName = current.identity.room;
    if (defaultName.isEmpty()) defaultName = current.identity.stream;
    if (defaultName.isEmpty()) defaultName = QStringLiteral("Preset %1").arg(presetSlot + 1);

    bool ok = false;
    const QString name = QInputDialog::getText(
        this, QStringLiteral("Save preset"),
        QStringLiteral("Preset name\n%1").arg(presets::saveDialogSummary(current)),
        QLineEdit::Normal, defaultName, &ok);
    if (!ok || name.trimmed().isEmpty()) return;

    QSettings settings = presets::uiSettings();
    if (presets::loadConnection(settings, presetSlot).has_value()) {
        if (QMessageBox::question(this, QStringLiteral("Overwrite preset"),
                                  QStringLiteral("Overwrite the preset in this slot?")) != QMessageBox::Yes) {
            const int newSlot = chooseSaveSlot(presets::StoreKind::Connection);
            if (newSlot < 0) {
                QMessageBox::information(this, QStringLiteral("Save preset"),
                                         QStringLiteral("Every preset slot is full. Right-click a slot to overwrite it."));
                return;
            }
            saveConnectionPresetAs(newSlot, name.trimmed());
            return;
        }
    }
    saveConnectionPresetAs(presetSlot, name.trimmed());
}

int SendTab::chooseSaveSlot(presets::StoreKind kind) {
    QSettings settings = presets::uiSettings();
    const int count = presets::slotCount(settings, kind);
    for (int i = 0; i < count; ++i) {
        const bool occupied = kind == presets::StoreKind::Connection
                                  ? presets::loadConnection(settings, i).has_value()
                                  : presets::loadQuality(settings, i).has_value();
        if (!occupied) return i;
    }
    const int oldCount = presets::slotCount(settings, kind);
    if (presets::growSlots(settings, kind)) return oldCount;
    return -1;
}

void SendTab::clearConnectionPreset(int presetSlot) {
    QSettings settings = presets::uiSettings();
    presets::clearSlot(settings, presets::StoreKind::Connection, presetSlot);
    if (activeConnectionSlot_ == presetSlot) {
        activeConnectionSlot_ = -1;
        persistActivePresetSlots();
    }
    refreshConnectionPresetBar();
    emit presetsChanged();
    emit titleContextChanged(deps_.slot);
}

void SendTab::removeEmptyTrailingSlots() {
    QSettings settings = presets::uiSettings();
    int count = presets::slotCount(settings, presets::StoreKind::Connection);
    while (count > presets::kDefaultConnectionSlots &&
           !presets::loadConnection(settings, count - 1).has_value()) {
        --count;
        presets::setSlotCount(settings, presets::StoreKind::Connection, count);
    }
    if (activeConnectionSlot_ >= count) {
        activeConnectionSlot_ = -1;
        persistActivePresetSlots();
    }
    refreshConnectionPresetBar();
    emit presetsChanged();
}

void SendTab::buildQualityChipRow(QWidget *parent, QFormLayout *form) {
    auto *row = new QWidget(parent);
    row->setObjectName(QStringLiteral("qualityPresetRow"));
    auto *rowLayout = new QHBoxLayout(row);
    rowLayout->setContentsMargins(0, 0, 0, 0);
    rowLayout->setSpacing(4);

    for (int i = 0; i < presets::kMaxQualitySlots; ++i) {
        auto *chip = new QPushButton(row);
        chip->setObjectName(QStringLiteral("qualityPresetChip") + QString::number(i));
        chip->setMinimumHeight(26);
        chip->setCursor(Qt::PointingHandCursor);
        chip->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(chip, &QPushButton::clicked, this, [this, i]() {
            if (configControlsEnabled_) applyQualityPreset(i);
        });
        connect(chip, &QWidget::customContextMenuRequested, this,
                [this, i, chip](const QPoint &position) {
            if (!configControlsEnabled_) return;
            QSettings settings = presets::uiSettings();
            const auto preset = presets::loadQuality(settings, i);
            QMenu menu(this);
            menu.addAction(QStringLiteral("Rename…"), this, [this, i, preset]() {
                bool ok = false;
                const QString name = QInputDialog::getText(
                    this, QStringLiteral("Rename quality preset"), QStringLiteral("Preset name"),
                    QLineEdit::Normal, preset ? preset->name : QString(), &ok);
                if (!ok || name.trimmed().isEmpty()) return;
                QSettings s = presets::uiSettings();
                auto updated = presets::loadQuality(s, i);
                if (!updated) return;
                updated->name = name.trimmed();
                presets::saveQuality(s, i, *updated);
                refreshQualityPresetChips();
                emit presetsChanged();
            });
            if (preset) {
                menu.addAction(QStringLiteral("Overwrite with current quality"), this, [this, i, preset]() {
                    QSettings s = presets::uiSettings();
                    if (!presets::loadQuality(s, i)) return;
                    presets::saveQuality(s, i, presets::QualityPreset{preset->name, currentQuality()});
                    refreshQualityPresetChips();
                    updatePresetProvenance();
                    emit presetsChanged();
                });
                menu.addAction(QStringLiteral("Clear"), this, [this, i]() {
                    if (QMessageBox::question(this, QStringLiteral("Clear quality preset"),
                                              QStringLiteral("Clear this quality preset?")) != QMessageBox::Yes) {
                        return;
                    }
                    clearQualityPreset(i);
                });
                menu.addAction(QStringLiteral("Reset to preset quality"), this, [this]() { resetQualityToPreset(); });
            }
            menu.exec(chip->mapToGlobal(position));
        });
        rowLayout->addWidget(chip);
        qualityPresetChips_.append(chip);
    }

    qualityPresetSave_ = new QPushButton(QStringLiteral("Save…"), row);
    qualityPresetSave_->setObjectName("qualityPresetSave");
    qualityPresetSave_->setCursor(Qt::PointingHandCursor);
    connect(qualityPresetSave_, &QPushButton::clicked, this, [this]() {
        const int target = chooseSaveSlot(presets::StoreKind::Quality);
        if (target < 0) {
            QMessageBox::information(this, QStringLiteral("Save quality preset"),
                                     QStringLiteral("Every quality slot is full. Right-click a chip to overwrite it."));
            return;
        }
        saveQualityPreset(target);
    });
    rowLayout->addWidget(qualityPresetSave_);

    qualityPresetReset_ = new QPushButton(QStringLiteral("Use preset quality"), row);
    qualityPresetReset_->setObjectName("qualityPresetReset");
    qualityPresetReset_->setCursor(Qt::PointingHandCursor);
    connect(qualityPresetReset_, &QPushButton::clicked, this, [this]() { resetQualityToPreset(); });
    rowLayout->addWidget(qualityPresetReset_);

    qualityPresetAddSlots_ = new QPushButton(QStringLiteral("Add slots"), row);
    qualityPresetAddSlots_->setObjectName("qualityPresetAddSlots");
    qualityPresetAddSlots_->setCursor(Qt::PointingHandCursor);
    connect(qualityPresetAddSlots_, &QPushButton::clicked, this, [this]() {
        QSettings settings = presets::uiSettings();
        presets::growSlots(settings, presets::StoreKind::Quality);
        refreshQualityPresetChips();
        updatePresetProvenance();
        emit presetsChanged();
    });
    rowLayout->addWidget(qualityPresetAddSlots_);
    rowLayout->addStretch(1);
    form->addRow(row);
}

void SendTab::refreshQualityPresetChips() {
    if (qualityPresetChips_.isEmpty()) return;
    QSettings settings = presets::uiSettings();
    std::optional<presets::ConnectionPreset> active;
    if (activeConnectionSlot_ >= 0) active = presets::loadConnection(settings, activeConnectionSlot_);
    std::optional<presets::QualitySettings> overrideValues;
    QString overrideName;
    if (activeQualityOverride_ >= 0) {
        if (const auto overridePreset = presets::loadQuality(settings, activeQualityOverride_)) {
            overrideValues = overridePreset->quality;
            overrideName = overridePreset->name;
        }
    }
    const auto state = presets::chipState(active, activeQualityOverride_, currentIdentity(),
                                          currentQuality(), overrideValues, overrideName);
    const int count = presets::slotCount(settings, presets::StoreKind::Quality);
    bool allFilled = true;

    for (int i = 0; i < qualityPresetChips_.size(); ++i) {
        auto *chip = qualityPresetChips_[i];
        const bool visible = i < count;
        chip->setVisible(visible);
        if (!visible) continue;
        const auto preset = presets::loadQuality(settings, i);
        if (!preset) {
            allFilled = false;
            chip->setText(QStringLiteral("Empty"));
            chip->setToolTip(QStringLiteral("Save a quality preset into this slot"));
            chip->setProperty("presetActive", false);
        } else {
            QString label = preset->name;
            if (i == activeQualityOverride_ && state.qualityDirty) label += QStringLiteral(" *");
            if (label.size() > 18) label = label.left(17) + QChar(0x2026);
            chip->setText(label);
            presets::ConnectionPreset summary;
            summary.name = preset->name;
            summary.quality = preset->quality;
            chip->setToolTip(QStringLiteral("%1\n%2").arg(preset->name, presets::saveDialogSummary(summary)));
            chip->setProperty("presetActive", i == activeQualityOverride_);
        }
        chip->style()->unpolish(chip);
        chip->style()->polish(chip);
        chip->setEnabled(configControlsEnabled_);
    }

    if (qualityPresetAddSlots_) {
        qualityPresetAddSlots_->setVisible(allFilled && count < presets::kMaxQualitySlots);
        qualityPresetAddSlots_->setEnabled(configControlsEnabled_);
    }
    if (qualityPresetSave_) qualityPresetSave_->setEnabled(configControlsEnabled_);
    if (qualityPresetReset_) {
        qualityPresetReset_->setEnabled(configControlsEnabled_ && activeConnectionSlot_ >= 0 &&
                                        (activeQualityOverride_ >= 0 || state.qualityDirty));
    }
}

void SendTab::applyQualityPreset(int presetSlot) {
    QSettings settings = presets::uiSettings();
    const auto preset = presets::loadQuality(settings, presetSlot);
    if (!preset) return;
    applyQualityToUi(preset->quality);
    if (encoderSelect_ && encoderSelect_->currentData().toString() != preset->quality.encoderMode) {
        const int autoIndex = encoderSelect_->findData(QStringLiteral("auto"));
        if (autoIndex >= 0) encoderSelect_->setCurrentIndex(autoIndex);
    }
    activeQualityOverride_ = presetSlot;
    persistActivePresetSlots();
    savePersistedSettings();
    refreshQualityPresetChips();
    updatePresetProvenance();
}

void SendTab::saveQualityPresetAs(int presetSlot, const QString &name) {
    QSettings settings = presets::uiSettings();
    presets::saveQuality(settings, presetSlot, presets::QualityPreset{name, currentQuality()});
    activeQualityOverride_ = presetSlot;
    persistActivePresetSlots();
    refreshQualityPresetChips();
    updatePresetProvenance();
    emit presetsChanged();
}

void SendTab::saveQualityPreset(int presetSlot) {
    presets::ConnectionPreset summary;
    summary.identity = currentIdentity();
    summary.quality = currentQuality();
    bool ok = false;
    const QString name = QInputDialog::getText(
        this, QStringLiteral("Save quality preset"),
        QStringLiteral("Preset name\n%1").arg(presets::saveDialogSummary(summary)),
        QLineEdit::Normal, QStringLiteral("Preset %1").arg(presetSlot + 1), &ok);
    if (!ok || name.trimmed().isEmpty()) return;

    QSettings settings = presets::uiSettings();
    if (presets::loadQuality(settings, presetSlot).has_value()) {
        if (QMessageBox::question(this, QStringLiteral("Overwrite quality preset"),
                                  QStringLiteral("Overwrite the quality preset in this slot?")) != QMessageBox::Yes) {
            const int newSlot = chooseSaveSlot(presets::StoreKind::Quality);
            if (newSlot < 0) {
                QMessageBox::information(this, QStringLiteral("Save quality preset"),
                                         QStringLiteral("Every quality slot is full. Right-click a chip to overwrite it."));
                return;
            }
            saveQualityPresetAs(newSlot, name.trimmed());
            return;
        }
    }
    saveQualityPresetAs(presetSlot, name.trimmed());
}

void SendTab::clearQualityPreset(int presetSlot) {
    QSettings settings = presets::uiSettings();
    presets::clearSlot(settings, presets::StoreKind::Quality, presetSlot);
    if (activeQualityOverride_ == presetSlot) {
        activeQualityOverride_ = -1;
        persistActivePresetSlots();
    }
    refreshQualityPresetChips();
    updatePresetProvenance();
    emit presetsChanged();
}

void SendTab::resetQualityToPreset() {
    activeQualityOverride_ = -1;
    QSettings settings = presets::uiSettings();
    if (activeConnectionSlot_ >= 0) {
        if (const auto preset = presets::loadConnection(settings, activeConnectionSlot_)) {
            applyQualityToUi(preset->quality);
        }
    }
    persistActivePresetSlots();
    savePersistedSettings();
    refreshQualityPresetChips();
    updatePresetProvenance();
}

void SendTab::ensureQualityDefaults() {
    struct DefaultQuality {
        const char *name;
        const char *resolution;
        int fps;
        int kbps;
    };
    static const DefaultQuality defaults[presets::kQualitySlots] = {
        {"Full-screen collab", "1920x1080", 60, 12000},
        {"Avatar overlay", "1280x720", 30, 2500},
        {"Balanced", "1920x1080", 30, 6000},
    };
    QSettings settings = presets::uiSettings();
    for (int i = 0; i < presets::kQualitySlots; ++i) {
        if (presets::loadQuality(settings, i).has_value()) continue;
        presets::QualityPreset preset;
        preset.name = QString::fromLatin1(defaults[i].name);
        preset.quality.resolution = QString::fromLatin1(defaults[i].resolution);
        preset.quality.fps = defaults[i].fps;
        preset.quality.bitratePresetKbps = defaults[i].kbps;
        presets::saveQuality(settings, i, preset);
    }
}

void SendTab::updatePresetProvenance() {
    QSettings settings = presets::uiSettings();
    std::optional<presets::ConnectionPreset> active;
    if (activeConnectionSlot_ >= 0) active = presets::loadConnection(settings, activeConnectionSlot_);
    std::optional<presets::QualitySettings> overrideValues;
    QString overrideName;
    if (activeQualityOverride_ >= 0) {
        if (const auto overridePreset = presets::loadQuality(settings, activeQualityOverride_)) {
            overrideValues = overridePreset->quality;
            overrideName = overridePreset->name;
        }
    }
    const auto state = presets::chipState(active, activeQualityOverride_, currentIdentity(),
                                          currentQuality(), overrideValues, overrideName);
    if (goingLiveAsLabel_) {
        QString target = roomInput_ ? roomInput_->text().trimmed() : QString();
        if (target.isEmpty() && streamIdInput_) target = streamIdInput_->text().trimmed();
        goingLiveAsLabel_->setText(presets::goingLiveText(state, target));
    }
    if (active && activeConnectionSlot_ >= 0 && activeConnectionSlot_ < connectionPresetSlots_.size()) {
        auto *button = connectionPresetSlots_[activeConnectionSlot_];
        QString label = active->name;
        if (state.identityDirty) label += QStringLiteral(" *");
        if (label.size() > 18) label = label.left(17) + QChar(0x2026);
        button->setText(label);
        button->setProperty("presetActive", true);
        button->style()->unpolish(button);
        button->style()->polish(button);
    }
    refreshQualityPresetChips();
}

bool SendTab::confirmShareWhileLive() {
    if (!isLive_) return true;
    return QMessageBox::warning(
               this, QStringLiteral("Share link while live"),
               QStringLiteral("You are live. Revealing a stream link on screen or in your "
                              "clipboard can expose the stream to anyone who can see it.\n\n"
                              "Continue?"),
               QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
}

QString SendTab::candidateShareLink() const {
    if (!liveShareLink_.isEmpty()) return liveShareLink_;
    if (deps_.testCore) {
        const QString live = QString::fromStdString(deps_.testCore->getShareLink());
        if (!live.isEmpty()) return live;
    }

    share::Link link = share::parseLink(streamIdInput_ ? streamIdInput_->text() : QString());
    if (!link.valid) return {};
    if (link.room.isEmpty() && roomInput_) link.room = roomInput_->text().trimmed();
    if (link.password.isEmpty() && passwordInput_) link.password = passwordInput_->text();

    share::AudioParams audio;
    audio.channels = audioChannelsSelect_ ? audioChannelsSelect_->currentData().toInt() : 2;
    if (audio.channels != 1 && audio.channels != 2 && audio.channels != 6) audio.channels = 2;
    audio.pcm = audio.channels != 6 && audioCodecSelect_ &&
                audioCodecSelect_->currentData().toString() == QStringLiteral("pcm");
    audio.red = audio.channels != 6 && !audio.pcm && audioRedCheck_ && audioRedCheck_->isChecked();
    return share::viewerUrlFor(link, audio);
}

void SendTab::updateShareLinkState() {
    if (shareSection_) shareSection_->setVisible(!isLive_);
    if (shareLiveHint_) shareLiveHint_->setVisible(isLive_);
    const QString candidate = candidateShareLink();

    if (shareLabel_) {
        if (candidate.isEmpty()) {
            shareLabel_->clear();
            shareLabel_->hide();
        } else {
            const QString escaped = candidate.toHtmlEscaped();
            shareLabel_->setTextFormat(Qt::RichText);
            shareLabel_->setTextInteractionFlags(Qt::TextBrowserInteraction);
            shareLabel_->setOpenExternalLinks(true);
            shareLabel_->setText(
                QStringLiteral("<a href=\"%1\" style=\"color: %2; text-decoration: underline;\">%1</a>")
                    .arg(escaped, COLOR_ACCENT));
            shareLabel_->show();
        }
    }

    const bool stale = !lastCopiedShareLink_.isEmpty() && !candidate.isEmpty() && candidate != lastCopiedShareLink_;
    if (shareStaleWarning_) {
        shareStaleWarning_->setText(QStringLiteral("Link changed since you copied it — copy again"));
        shareStaleWarning_->setVisible(stale);
    }
    const bool hasCandidate = !candidate.isEmpty();
    if (copyShareLinkButton_) copyShareLinkButton_->setEnabled(hasCandidate);
    if (openShareLinkButton_) openShareLinkButton_->setEnabled(true);
    emit shareLinkStateChanged(deps_.slot);
}

void SendTab::copyShareLink() {
    if (!confirmShareWhileLive()) return;
    const QString shareLink = candidateShareLink();
    if (shareLink.isEmpty()) return;
    QGuiApplication::clipboard()->setText(shareLink);
    lastCopiedShareLink_ = shareLink;
    updateShareLinkState();
    updateStatus("Share link copied to clipboard", isLive_ ? QStringLiteral("live") : QStringLiteral("ready"));
}

void SendTab::openClipboardCollabLink() {
    if (!confirmShareWhileLive()) return;
    const auto result = share::pushUrlFromLink(QGuiApplication::clipboard()->text());
    if (!result.url.isEmpty()) {
        QDesktopServices::openUrl(QUrl(result.url));
        if (shareLinkNotice_) shareLinkNotice_->hide();
        updateStatus(QStringLiteral("Opened a new sender link for this room"),
                     isLive_ ? QStringLiteral("live") : QStringLiteral("ready"));
        return;
    }
    if (shareLinkNotice_) {
        shareLinkNotice_->setText(result.error);
        shareLinkNotice_->show();
        QTimer::singleShot(5000, this, [this]() {
            if (shareLinkNotice_) shareLinkNotice_->hide();
        });
    }
}

}  // namespace versus::ui

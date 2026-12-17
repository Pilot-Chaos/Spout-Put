#include "versus/ui/stats_panel.h"

#include "versus/webrtc/round_trip_time_policy.h"

#include <QVBoxLayout>

namespace versus::ui {

StatsPanel::StatsPanel(QWidget *parent)
    : QWidget(parent) {
    setupUI();
}

void StatsPanel::setupUI() {
    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);

    auto *titleLabel = new QLabel("Live Statistics:", this);
    QFont titleFont = titleLabel->font();
    titleFont.setBold(true);
    titleLabel->setFont(titleFont);
    mainLayout->addWidget(titleLabel);

    auto *gridLayout = new QGridLayout();
    gridLayout->setColumnStretch(0, 1);
    gridLayout->setColumnStretch(1, 1);
    gridLayout->setSpacing(4);

    auto createLabel = [this](const QString &text) {
        auto *label = new QLabel(text, this);
        label->setStyleSheet("color: #888888;");
        return label;
    };

    auto createValue = [this]() {
        auto *label = new QLabel("-", this);
        return label;
    };

    int row = 0;

    // Video Bitrate
    gridLayout->addWidget(createLabel("Video Bitrate:"), row, 0);
    videoBitrateValue_ = createValue();
    gridLayout->addWidget(videoBitrateValue_, row++, 1);

    // Audio Bitrate
    gridLayout->addWidget(createLabel("Audio Bitrate:"), row, 0);
    audioBitrateValue_ = createValue();
    gridLayout->addWidget(audioBitrateValue_, row++, 1);

    // Frame Rate
    gridLayout->addWidget(createLabel("Frame Rate:"), row, 0);
    frameRateValue_ = createValue();
    gridLayout->addWidget(frameRateValue_, row++, 1);

    // Resolution
    gridLayout->addWidget(createLabel("Resolution:"), row, 0);
    resolutionValue_ = createValue();
    gridLayout->addWidget(resolutionValue_, row++, 1);

    // Codec
    gridLayout->addWidget(createLabel("Codec:"), row, 0);
    codecValue_ = createValue();
    gridLayout->addWidget(codecValue_, row++, 1);

    // Encoder
    gridLayout->addWidget(createLabel("Encoder:"), row, 0);
    encoderValue_ = createValue();
    gridLayout->addWidget(encoderValue_, row++, 1);

    // RTT
    gridLayout->addWidget(createLabel("RTT:"), row, 0);
    rttValue_ = createValue();
    rttValue_->setObjectName("rttValue");
    rttValue_->setAccessibleName("Round-trip network latency");
    gridLayout->addWidget(rttValue_, row++, 1);

    mainLayout->addLayout(gridLayout);
}

void StatsPanel::updateStats(const StreamStats &stats) {
    videoBitrateValue_->setText(QString::number(stats.videoBitrate, 'f', 0) +
        (stats.videoBitrateIsTarget ? " kbps target" : " kbps"));
    audioBitrateValue_->setText(QString::number(static_cast<int>(stats.audioBitrate)) +
        (stats.audioBitrateIsTarget ? " kbps target" : " kbps"));
    frameRateValue_->setText(QString::number(stats.frameRate, 'f', 1) +
        (stats.frameRateIsTarget ? " fps target" : " fps"));
    resolutionValue_->setText(QString::number(stats.width) + "x" + QString::number(stats.height));
    codecValue_->setText(QString::fromStdString(stats.codec));
    encoderValue_->setText(QString::fromStdString(stats.encoder));
    updateRttColor(stats.rtt);
}

void StatsPanel::clear() {
    videoBitrateValue_->setText("-");
    audioBitrateValue_->setText("-");
    frameRateValue_->setText("-");
    resolutionValue_->setText("-");
    codecValue_->setText("-");
    encoderValue_->setText("-");
    rttValue_->setText("-");
    if (!rttValue_->styleSheet().isEmpty()) {
        rttValue_->setStyleSheet(QString());
    }
}

void StatsPanel::updateRttColor(std::optional<int> rtt) {
    // Normalised here as well as at the source: this label is where an absent
    // reading was previously shown as a healthy "0 ms (Good)".
    const std::optional<int> measured = webrtc::measuredRoundTripTimeMs(rtt);
    if (!measured) {
        rttValue_->setText("-");
        rttValue_->setAccessibleDescription(
            QStringLiteral("Network latency has not been measured yet."));
        if (!rttValue_->styleSheet().isEmpty()) {
            rttValue_->setStyleSheet(QString());
        }
        return;
    }

    // A zero can never reach here: the policy reports it as no measurement,
    // because usrsctp truncates a real sub-millisecond RTT to 0 but also zeroes
    // the field when it has nothing to report.
    const int latencyMs = *measured;
    QString color;
    QString severity;
    if (latencyMs > 200) {
        color = "#ff6673";
        severity = "Poor";
    } else if (latencyMs > 100) {
        color = "#f0c95a";
        severity = "Caution";
    } else {
        color = "#4bd98a";
        severity = "Good";
    }
    rttValue_->setText(QString("%1 ms (%2)")
        .arg(latencyMs)
        .arg(severity));
    rttValue_->setAccessibleDescription(QString("Network latency is %1.").arg(severity));
    const QString style = QString("color: %1;").arg(color);
    if (rttValue_->styleSheet() != style) {
        rttValue_->setStyleSheet(style);
    }
}

}  // namespace versus::ui

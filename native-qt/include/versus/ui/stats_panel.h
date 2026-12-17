#pragma once

#include <QWidget>
#include <QLabel>
#include <QGridLayout>

#include <optional>
#include <string>

namespace versus::ui {

struct StreamStats {
    double videoBitrate = 0.0;   // kbps
    bool videoBitrateIsTarget = false;
    bool audioBitrateIsTarget = false;
    double audioBitrate = 0.0;   // kbps
    double frameRate = 0.0;      // fps
    bool frameRateIsTarget = false;
    int width = 0;
    int height = 0;
    std::string codec;
    std::string encoder;
    // Absent when no peer reports a usable round-trip time. An absent reading must
    // never be rendered as a zero-millisecond one, and a zero sample is treated as
    // absent rather than as a sub-millisecond path; see
    // versus/webrtc/round_trip_time_policy.h for why.
    std::optional<int> rtt;      // ms
    int packetsLost = 0;
};

class StatsPanel : public QWidget {
    Q_OBJECT

  public:
    explicit StatsPanel(QWidget *parent = nullptr);

    void updateStats(const StreamStats &stats);
    void clear();

  private:
    void setupUI();
    void updateRttColor(std::optional<int> rtt);

    QLabel *videoBitrateValue_ = nullptr;
    QLabel *audioBitrateValue_ = nullptr;
    QLabel *frameRateValue_ = nullptr;
    QLabel *resolutionValue_ = nullptr;
    QLabel *codecValue_ = nullptr;
    QLabel *encoderValue_ = nullptr;
    QLabel *rttValue_ = nullptr;
};

}  // namespace versus::ui

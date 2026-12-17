#include <QApplication>
#include "versus/diagnostics/codec_probe.h"
#include "versus/sender/sender_worker.h"
#include "versus/ui/source_enumerator.h"

#include <QFileInfo>

#include "versus/receiver/receive_url.h"
#include "versus/receiver/congestion_monitor.h"
#include "versus/receiver/receiver_diagnostics.h"
#include "versus/receiver/receiver_log.h"
#include "versus/receiver/receiver_supervisor.h"
#include "versus/receiver/reader_gate.h"
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QScreen>
#include <QSettings>
#include <QStyleFactory>
#include <QStyleHints>
#include <QThread>
#include <QJsonArray>
#include <QJsonObject>
#include <QLockFile>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <vector>

#include <spdlog/spdlog.h>
#include <atomic>
#include <csignal>
#include <iostream>
#include <thread>

#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_sinks.h>
#include <rtc/rtc.hpp>

#include "versus/app/versus_app.h"
#include "versus/control/local_control_server.h"
#include "versus/diagnostics/crash_reporter.h"
#include "versus/diagnostics/parent_log_path.h"
#include "versus/diagnostics/utf8_paths.h"
#include "versus/ui/main_window.h"
#include "versus/video/sbs_alpha_pack.h"
#include "versus/video/window_capture.h"

namespace {

const char *passwordLogValue(const std::string &password) {
    if (password.empty()) {
        return "(empty)";
    }
    if (password == "false" || password == "0" || password == "off") {
        return "disabled";
    }
    return "(set)";
}

// CLI refusals go to stderr as well as to the log file: the operator typed these arguments on a
// console, and a message that only reaches a rotating file names nothing to the person who ran it.
void cliError(const std::string &message) {
    spdlog::error("{}", message);
    std::cerr << message << std::endl;
}

[[noreturn]] void forceExitProcess(int exitCode) {
    // Force-quit must bypass QApplication teardown because Qt destroys the
    // global QThreadPool on shutdown and waits for active QtConcurrent jobs.
    if (auto logger = spdlog::default_logger()) {
        logger->flush();
    }
    std::_Exit(exitCode);
}

std::optional<int> parseInteger(const std::string &value) {
    try {
        size_t parsed = 0;
        const int result = std::stoi(value, &parsed);
        if (parsed == value.size()) {
            return result;
        }
    } catch (...) {
    }
    return std::nullopt;
}

std::optional<int> parsePositiveInteger(const std::string &value) {
    const auto parsed = parseInteger(value);
    if (parsed && *parsed > 0) {
        return parsed;
    }
    return std::nullopt;
}

std::optional<int> parseNonNegativeInteger(const std::string &value) {
    const auto parsed = parseInteger(value);
    if (parsed && *parsed >= 0) {
        return parsed;
    }
    return std::nullopt;
}

int clampEvenDimension(int value, int minimum, int maximum) {
    const int clamped = std::clamp(value, minimum, maximum);
    return std::max(2, clamped & ~1);
}

int clampStartupWidth(int value) {
    return clampEvenDimension(value, 160, 3840);
}

int clampStartupHeight(int value) {
    return clampEvenDimension(value, 90, 2160);
}

bool boolEnvEnabled(const char *value) {
    if (!value || !*value) {
        return false;
    }
    std::string normalized = value;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on";
}

std::optional<std::array<uint8_t, 3>> parseRgbColor(std::string value) {
    if (!value.empty() && value[0] == '#') {
        value.erase(value.begin());
    }
    if (value.size() != 6) {
        return std::nullopt;
    }
    auto hexByte = [](const std::string &part) -> std::optional<uint8_t> {
        try {
            size_t parsed = 0;
            const int result = std::stoi(part, &parsed, 16);
            if (parsed == part.size() && result >= 0 && result <= 255) {
                return static_cast<uint8_t>(result);
            }
        } catch (...) {
        }
        return std::nullopt;
    };
    const auto r = hexByte(value.substr(0, 2));
    const auto g = hexByte(value.substr(2, 2));
    const auto b = hexByte(value.substr(4, 2));
    if (!r || !g || !b) {
        return std::nullopt;
    }
    return std::array<uint8_t, 3>{*r, *g, *b};
}

QJsonArray sourceListToJson(const std::vector<versus::video::WindowInfo> &sources) {
    QJsonArray items;
    for (const auto &source : sources) {
        QJsonObject item;
        item["id"] = QString::fromStdString(source.id);
        item["name"] = QString::fromStdString(source.name);
        item["executableName"] = QString::fromStdString(source.executableName);
        item["width"] = source.width;
        item["height"] = source.height;
        item["processId"] = static_cast<int>(source.processId);
        items.append(item);
    }
    return items;
}

QJsonArray audioInputListToJson(const std::vector<versus::audio::AudioDeviceInfo> &devices) {
    QJsonArray items;
    for (const auto &device : devices) {
        QJsonObject item;
        item["id"] = QString::fromStdString(device.id);
        item["name"] = QString::fromStdString(device.name);
        item["sampleRate"] = static_cast<int>(device.sampleRate);
        item["channels"] = static_cast<int>(device.channels);
        item["bitsPerSample"] = static_cast<int>(device.bitsPerSample);
        item["validBitsPerSample"] = static_cast<int>(device.validBitsPerSample);
        item["floatingPoint"] = device.floatingPoint;
        item["isDefault"] = device.isDefault;
        items.append(item);
    }
    return items;
}

}  // namespace

// Headless receive (Task 12b): the supervisor and one worker, no window, no card UI.
//
// The event loop lives here because QProcess needs it; what does NOT exist in this mode is a
// MainWindow or a ReceiveTab, so a headless run cannot show anything or depend on a desktop session
// being interactive. Stop and restart arrive on stdin ("stop" / "restart"), which is the seam the
// binary-driven test drives, and Ctrl+C does the same through a handler.
//
// Exit codes: 0 after a clean stop, 4 when the worker reported Failed (a script watching this process
// needs a distinct code, and Failed must never look like a clean run), 2 for a bad link or a missing
// worker.
namespace {

QString receiveStateName(versus::receiver::ReceiveCardState state)
{
    switch (state) {
        case versus::receiver::ReceiveCardState::Stopped:
            return QStringLiteral("stopped");
        case versus::receiver::ReceiveCardState::Starting:
            return QStringLiteral("starting");
        case versus::receiver::ReceiveCardState::Live:
            return QStringLiteral("live");
        case versus::receiver::ReceiveCardState::Reconnecting:
            return QStringLiteral("reconnecting");
        case versus::receiver::ReceiveCardState::Failed:
            return QStringLiteral("failed");
    }
    return QStringLiteral("unknown");
}

std::atomic<bool> g_receiveStopRequested{false};

void onReceiveSignal(int)
{
    g_receiveStopRequested.store(true, std::memory_order_relaxed);
}

int runHeadlessReceive(int argc, char **argv, const std::string &urlText, const std::string &label,
                       const std::string &senderName, const std::string &audioDevice, int bufferMs,
                       bool localControlWanted, int localControlPort,
                       const std::string &localControlToken, const std::string &localControlDiscovery,
                       const std::string &parentLogPath)
{
    const auto parsed = versus::receiver::parseReceiveUrl(urlText);
    if (!parsed) {
        // Redacted: a link can carry a password or a salt, and this line reaches the parent log and
        // the console.
        cliError("--receive: \"" + versus::receiver::redactUrl(urlText) +
                 "\" is not a VDO.Ninja link this app can play (it needs a view= stream)");
        return 2;
    }
    if (parsed->streamId.empty()) {
        cliError("--receive: \"" + versus::receiver::redactUrl(urlText) +
                 "\" has no view= stream id (room-only links are not supported in 0.3.0)");
        return 2;
    }

    // QCoreApplication, not QApplication: this mode has no widgets, so it needs no platform plugin
    // and must not fail on a session without an interactive window station.
    QCoreApplication app(argc, argv);

    // After QApplication exists: applicationDirPath() needs the app object, and a headless run is the
    // only mode where this path is resolved before any window would have been created.
    const QString worker =
        QCoreApplication::applicationDirPath() + QStringLiteral("/spout-put-receiver.exe");
    if (!QFileInfo::exists(worker)) {
        cliError("--receive: the receiver worker is missing at " + worker.toStdString());
        return 2;
    }

    versus::receiver::ReceiveCardConfig config;
    config.streamId = parsed->streamId;
    config.room = parsed->room;
    config.password = parsed->password;
    config.passwordDisabled = parsed->passwordDisabled;
    config.salt = parsed->salt;
    config.wss = parsed->wss;
    // A room-only link carries no stream id, and the old fallback then produced "SpoutPut: " with a
    // trailing space and no name at all. The room is the only identity such a link has.
    const std::string suffix = !label.empty()
                                   ? label
                                   : (!parsed->streamId.empty() ? parsed->streamId : parsed->room);
    config.senderName = senderName.empty() ? ("SpoutPut: " + suffix) : senderName;
    config.audioDeviceId = audioDevice;
    config.bufferMs = bufferMs;
    config.redactedUrl = versus::receiver::redactUrl(urlText);

    versus::receiver::ReceiverSupervisor supervisor(worker);
    const int card = supervisor.addCard(config);
    if (card < 0) {
        cliError("--receive: the supervisor refused the card");
        return 2;
    }

    bool stopRequested = false;
    bool sawStarting = false;
    auto requestStop = [&app, &supervisor, &stopRequested, card]() {
        if (stopRequested) {
            return;
        }
        stopRequested = true;
        supervisor.deactivate(card);
        // The worker holds its Spout sender for the 1000 ms clear frame and the supervisor reports
        // Stopped only when the process is gone. Exiting the loop here would close the
        // kill-on-close job handle and kill the worker mid-clear, so wait for the exit - bounded,
        // because a wedged worker must not hang the process for ever.
        if (!supervisor.workerRunning(card)) {
            QCoreApplication::exit(0);
            return;
        }
        auto *deadline = new QTimer(&app);
        deadline->setSingleShot(true);
        deadline->setInterval(2500);
        QObject::connect(deadline, &QTimer::timeout, &app, []() { QCoreApplication::exit(0); });
        auto *poll = new QTimer(&app);
        poll->setInterval(50);
        QObject::connect(poll, &QTimer::timeout, &app, [&supervisor, card, poll]() {
            if (!supervisor.workerRunning(card)) {
                poll->stop();
                QCoreApplication::exit(0);
            }
        });
        poll->start();
        deadline->start();
    };

    QObject::connect(&supervisor, &versus::receiver::ReceiverSupervisor::cardStateChanged, &app,
                     [&](int index, versus::receiver::ReceiveCardState state, QString detail) {
                         if (index != card) {
                             return;
                         }
                         if (state == versus::receiver::ReceiveCardState::Starting) {
                             sawStarting = true;
                         }
                         std::cout << "receive: state=" << receiveStateName(state).toStdString();
                         if (!detail.isEmpty()) {
                             std::cout << " detail=\"" << detail.toStdString() << "\"";
                         }
                         std::cout << std::endl;
                         if (state == versus::receiver::ReceiveCardState::Failed) {
                             // A named failure, not a silent exit and not a fake live.
                             QCoreApplication::exit(4);
                         } else if (state == versus::receiver::ReceiveCardState::Stopped &&
                                    stopRequested) {
                             QCoreApplication::exit(0);
                         }
                     });

    // Local control for the headless run: the same supervisor answers, so a script can read the card
    // and start/stop/restart it without a window. Nothing here touches a worker directly.
    std::unique_ptr<versus::control::LocalControlServer> localControl;
    versus::receiver::WorkerStats lastStats;
    // The counters the congestion monitor last saw. The worker reports cumulative totals, so the
    // interval is current - previous (see congestionSampleForInterval); a restart starts the count
    // again, which is why the baseline is part of the same reset as the monitor itself.
    versus::receiver::CongestionCounters previousCongestionCounters;
    // The congestion judgement is drops-only: per-interval frame drops drive Unknown/Clear/DecoderSlow
    // and diagnostics carry the monitor's reason and advice. No decode time is invented from 1000/fps,
    // which false-positives on healthy <24 fps feeds.
    versus::receiver::CongestionMonitor congestion;
    auto resetCongestionBaselines = [&]() {
        previousCongestionCounters = {};
        congestion.reset();
    };
    QObject::connect(&supervisor, &versus::receiver::ReceiverSupervisor::cardStats, &app,
                     [&lastStats, &previousCongestionCounters, &congestion](
                         int index, versus::receiver::WorkerStats stats) {
                         if (index == 0) {
                             lastStats = stats;
                             // The sampled math is the tested math: one pure helper builds the
                             // interval's sample, so the <24 fps and cumulative-drop cases are
                             // pinned by CongestionMonitorTest rather than by this lambda.
                             const versus::receiver::CongestionCounters currentCounters{
                                 stats.framesDecoded, stats.framesDropped};
                             congestion.sample(versus::receiver::congestionSampleForInterval(
                                 previousCongestionCounters, currentCounters));
                             previousCongestionCounters = currentCounters;
                         }
                     });
    auto cardObject = [&](bool includeStats) {
        QJsonObject entry;
        if (includeStats) {
            // Start from ReceiverSupervisor::receiveDiagnostics() so headless receive[] carries the
            // exact canonical schema documented in docs/local-control-api.md (pid, url, sender_name,
            // codec, decoder_backend, coded_*, display_*, late_drops, decode_ms, av_offset_ms,
            // reconnects, last_error, log_path), then overlay the headless-specific fields.
            const nlohmann::json diag = supervisor.receiveDiagnostics();
            if (diag.is_array() && !diag.empty()) {
                entry = QJsonDocument::fromJson(QByteArray::fromStdString(diag[0].dump())).object();
            }
        }
        entry["card"] = 0;
        entry["index"] = 0;
        entry["label"] = QString::fromStdString(label);
        entry["state"] = receiveStateName(supervisor.state(0));
        entry["detail"] = supervisor.stateDetail(0);
        entry["spout_name"] = QString::fromStdString(config.senderName);
        entry["audio_device"] = QString::fromStdString(config.audioDeviceId);
        entry["buffer_ms"] = config.bufferMs;
        entry["auto_start"] = false;
        entry["redacted_url"] = QString::fromStdString(
            versus::receiver::redactUrl(urlText));
        QJsonObject congestionReport;
        congestionReport["level"] = QString::fromLatin1(congestion.levelName());
        congestionReport["reason"] = QString::fromStdString(congestion.reason());
        congestionReport["advice"] = QString::fromStdString(congestion.advice());
        entry["congestion"] = congestionReport;
        if (includeStats) {
            entry["restarts"] = supervisor.restartCount(0);
            entry["fps"] = lastStats.fps;
            entry["bitrate_kbps"] = lastStats.bitrateKbps;
            entry["frames_decoded"] = static_cast<double>(lastStats.framesDecoded);
            entry["frames_dropped"] = static_cast<double>(lastStats.framesDropped);
            entry["buffer_ms"] = lastStats.bufferMs > 0 ? lastStats.bufferMs : config.bufferMs;
            entry["log_path"] = supervisor.cardLogPath(card);
            entry["last_error"] = supervisor.state(0) == versus::receiver::ReceiveCardState::Failed
                                      ? supervisor.stateDetail(0)
                                      : QString();
        }
        return entry;
    };

    if (localControlWanted) {
        localControl = std::make_unique<versus::control::LocalControlServer>();
        localControl->setDiagnosticsProvider([]() {
            // No VersusApp in this mode, so there are no send-side counters; the document is still the
            // diagnostics one, with the real hardware block a consumer expects.
            QJsonObject document{{"ok", true}, {"schema", "spout-put-diagnostics-v1"}};
            const std::string hwJson = versus::receiver::hardwareReport().dump();
            document["hardware"] = QJsonDocument::fromJson(QByteArray::fromStdString(hwJson)).object();
            return QJsonDocument(document).toJson(QJsonDocument::Compact);
        });
        localControl->setReceiveSnapshotProvider(
            [&cardObject]() { return QJsonObject{{"cards", QJsonArray{cardObject(false)}}}; });
        localControl->setReceiveDiagnosticsProvider(
            [&cardObject]() { return QJsonArray{cardObject(true)}; });
        localControl->setReceiveCommandHandler(
            [&app, &supervisor, &requestStop, &resetCongestionBaselines](
                const QString &action, int card) {
                if (card != 0) {
                    return QStringLiteral("receive card %1 does not exist").arg(card);
                }
                if (action == QStringLiteral("receive_stop")) {
                    QMetaObject::invokeMethod(&app, [&requestStop]() { requestStop(); },
                                              Qt::QueuedConnection);
                    return QString();
                }
                if (action == QStringLiteral("receive_restart")) {
                    QMetaObject::invokeMethod(
                        &app,
                        [&supervisor, &resetCongestionBaselines]() {
                            resetCongestionBaselines();
                            supervisor.deactivate(0);
                            supervisor.activate(0);
                        },
                        Qt::QueuedConnection);
                    return QString();
                }
                // The control server only forwards receive_stop and receive_restart; this is the
                // defensive answer for a command it does not know.
                return QStringLiteral("unknown receive command: %1").arg(action);
            });
        versus::control::LocalControlServerConfig serverConfig;
        serverConfig.port = static_cast<quint16>(localControlPort);
        serverConfig.token = QString::fromStdString(localControlToken);
        serverConfig.discoveryPath = QString::fromStdString(localControlDiscovery);
        // The per-instance parent log the server reads for /logs/recent and for the report tails.
        serverConfig.logPath = QString::fromStdString(parentLogPath);
        // stop and quit route through the same supervisor teardown as the stdin seam.
        localControl->setStopCallback([&app, &requestStop]() {
            QMetaObject::invokeMethod(&app, [&requestStop]() { requestStop(); }, Qt::QueuedConnection);
        });
        localControl->setQuitCallback([&app, &requestStop]() {
            QMetaObject::invokeMethod(&app, [&requestStop]() { requestStop(); }, Qt::QueuedConnection);
        });
        if (!localControl->start(serverConfig)) {
            cliError("[Main] receive: local control could not start on port " +
                     std::to_string(localControlPort));
        } else {
            cliError("[Main] receive: local control listening on http://127.0.0.1:" +
                     std::to_string(localControl->port()));
        }
    }

    cliError("[Main] receive: headless start, link=\"" + versus::receiver::redactUrl(urlText) +
             "\" label=\"" + label +
             "\" sender=\"" + config.senderName + "\" audio-device=\"" + audioDevice +
             "\" buffer=" + std::to_string(bufferMs) + " ms");

    // The command seam. A reader thread, because a blocking read on stdin would freeze the loop that
    // is driving the worker. A shared ReaderGate guards &app so a detached reader never invokes
    // QMetaObject::invokeMethod on a destroyed QCoreApplication during teardown (review 04#5).
    auto readerGate = std::make_shared<versus::receiver::ReaderGate>();
    readerGate->attach(&app);

    std::thread commandReader([readerGate, &supervisor, &requestStop, &resetCongestionBaselines, card]() {
        std::string line;
        while (std::getline(std::cin, line)) {
            const bool delivered = readerGate->deliver(
                [&supervisor, &requestStop, &resetCongestionBaselines, card, line](
                    QCoreApplication *application) {
                    QMetaObject::invokeMethod(
                        application,
                        [&supervisor, &requestStop, &resetCongestionBaselines, card, line]() {
                            if (line == "restart") {
                                resetCongestionBaselines();
                                supervisor.deactivate(card);
                                supervisor.activate(card);
                            } else if (line == "stop" || line == "quit") {
                                requestStop();
                            }
                        },
                        Qt::QueuedConnection);
                });
            if (!delivered) {
                return;
            }
        }
        // stdin closed. That is NOT a stop: a headless receiver started by a service or a shortcut
        // has no stdin at all, and exiting on the first EOF would make it useless in exactly the mode
        // it exists for. Ctrl+C and a signal are the documented ways to stop it.
        readerGate->deliver([](QCoreApplication *application) {
            QMetaObject::invokeMethod(
                application,
                []() { cliError("[Main] receive: stdin closed; stop with Ctrl+C (the command seam is gone)"); },
                Qt::QueuedConnection);
        });
    });

    std::signal(SIGINT, onReceiveSignal);
    std::signal(SIGTERM, onReceiveSignal);
    QTimer signalPoller;
    QObject::connect(&signalPoller, &QTimer::timeout, &app, [&requestStop]() {
        if (g_receiveStopRequested.load(std::memory_order_relaxed)) {
            requestStop();
        }
    });
    signalPoller.start(100);

    supervisor.activate(card);
    // A refused-stream card can reach Failed inside activate(), before any event loop exists. The
    // handler's QCoreApplication::exit(4) would then have nothing to unwind and the process would sit
    // on stdin instead of leaving, so a card that is already Failed exits here with the same code.
    int code = 0;
    if (supervisor.state(card) == versus::receiver::ReceiveCardState::Failed) {
        code = 4;
    } else {
        code = app.exec();
    }

    signalPoller.stop();
    readerGate->detach();
    supervisor.deactivate(card);
    if (commandReader.joinable()) {
        // The reader may still be blocked on stdin; the gate is closed above so it cannot touch
        // QCoreApplication or supervisor after we unwind.
        commandReader.detach();
    }
    cliError("[Main] receive: headless run finished with exit code " + std::to_string(code) +
             (sawStarting ? "" : " (the card never reached starting)"));
    return code;
}

}  // namespace
int main(int argc, char *argv[]) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--sender-worker") {
            // WHIP's QNetworkAccessManager/QEventLoop need a Qt application object; no widgets.
            QCoreApplication app(argc, argv);
            return versus::sender::runSenderWorker(argc, argv);
        }
        if (arg == "--codec-probe") {
            return versus::diag::runCodecProbeCli(argc, argv);
        }
    }
    // Check for --headless mode
    bool headless = false;
    bool temporarySettings = false;
    QString settingsDirectory;
    versus::output::Config outputConfig;
    std::string streamId = "steve123";
    std::string password;
    std::string room;
    std::string label;
    std::string server = "wss://wss.vdo.ninja:443";
    std::string salt = "vdo.ninja";
    std::string videoEncoderArg;
    std::string videoCodecArg;
    std::string ffmpegPathArg;
    std::string ffmpegOptionsArg;
    std::string windowFilterArg;
    std::string videoSourceArg = "window";
    std::string spoutSenderArg;
    std::string cameraFilterArg;
    std::string cameraIdArg;
    versus::app::VideoSourceMode videoSourceMode = versus::app::VideoSourceMode::Window;
    versus::app::AudioSourceMode audioSourceMode = versus::app::AudioSourceMode::SelectedWindow;
    std::string audioSourceArg = "selected-window";
    versus::webrtc::IceMode iceMode = versus::webrtc::IceMode::All;
    int width = 0;
    int height = 0;
    int fps = 0;
    int bitrateKbps = 0;
    int audioBitrateKbps = versus::defaults::AudioBitrateKbps;
    int audioChannels = 2;
    bool pcmAudio = false;
    bool audioRed = false;
    bool audioRedSpecified = false;
    int durationMs = 120000;
    int maxViewers = 10;
    bool remoteControlEnabled = false;
    bool roomModeLqEnabled = true;
    std::string remoteControlToken;
    bool alphaWorkflowEnabled = false;
    bool alphaBackgroundConfigured = false;
    versus::video::AlphaBackgroundMode alphaBackgroundMode = versus::video::AlphaBackgroundMode::None;
    std::array<uint8_t, 3> alphaBackgroundColor = {0, 255, 0};
    bool alphaPackingConfigured = false;
    versus::video::AlphaPacking alphaPacking = versus::video::AlphaPacking::None;
    bool includeMicrophone = false;
    std::string microphoneDeviceId;
    std::string diagnosticsOutArg;
    bool localControlEnabled = false;
    int localControlPort = 0;
    bool localControlPortSpecified = false;
    std::string localControlTokenArg;
    std::string localControlDiscoveryArg;

    // Headless receive (Task 12a): these flags are parsed and validated here, and the process stops
    // before QApplication exists. The supervisor, the worker and the window arrive in the next
    // slice, so nothing is started and nothing is claimed to be running.
    bool receiveMode = false;
    std::string receiveUrl;
    std::string receiveLabel;
    std::string receiveSpoutName;
    std::string receiveAudioDevice;
    int receiveBufferMs = -1;  // -1: not given; otherwise 0-250
    bool receiveBufferGiven = false;

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--temporary-settings") {
            temporarySettings = true;
        } else if (arg.rfind("--settings-dir=", 0) == 0) {
            const auto value = arg.substr(15);
            if (value.empty()) {
                spdlog::error("--settings-dir requires a nonempty directory");
                return 2;
            }
            settingsDirectory = QFileInfo(QString::fromStdString(value)).absoluteFilePath();
        } else if (arg == "--headless") {
            headless = true;
        } else if (arg.rfind("--output=", 0) == 0) {
            try { outputConfig.protocol = versus::output::parseProtocol(arg.substr(9)); }
            catch (const std::exception &error) { spdlog::error("{}", error.what()); return 2; }
        } else if (arg.rfind("--output-url=", 0) == 0) {
            outputConfig.url = arg.substr(13);
        } else if (arg.rfind("--output-token=", 0) == 0) {
            outputConfig.bearerToken = arg.substr(15);
        } else if (arg.rfind("--output-key=", 0) == 0) {
            outputConfig.streamKey = arg.substr(13);
        } else if (arg.rfind("--srt-stream-id=", 0) == 0) {
            outputConfig.streamId = arg.substr(16);
        } else if (arg.rfind("--srt-passphrase=", 0) == 0) {
            outputConfig.passphrase = arg.substr(17);
        } else if (arg.rfind("--srt-latency-ms=", 0) == 0) {
            const auto value = parsePositiveInteger(arg.substr(17));
            if (!value || *value < 20 || *value > 8000) { spdlog::error("SRT latency must be 20 to 8000 ms"); return 2; }
            outputConfig.latencyMs = *value;
        } else if (arg.rfind("--aac-bitrate-kbps=", 0) == 0) {
            const auto value = parsePositiveInteger(arg.substr(19));
            if (!value || *value < 32 || *value > 320) { spdlog::error("AAC bitrate must be 32 to 320 kbps"); return 2; }
            outputConfig.aacBitrateKbps = *value;
        } else if (arg.find("--stream=") == 0) {
            streamId = arg.substr(9);
        } else if (arg == "--receive" || arg.rfind("--receive=", 0) == 0) {
            // --receive accepts both `--receive <url>` and `--receive=<url>`: one card, one link.
            std::string urlValue;
            if (arg == "--receive") {
                if (i + 1 >= argc || std::string(argv[i + 1]).rfind("--", 0) == 0) {
                    cliError("--receive requires a VDO.Ninja link, for example --receive \"https://vdo.ninja/?view=abc123\"");
                    return 2;
                }
                urlValue = argv[++i];
            } else {
                urlValue = arg.substr(10);
                if (urlValue.empty()) {
                    cliError("--receive requires a VDO.Ninja link, for example --receive \"https://vdo.ninja/?view=abc123\"");
                    return 2;
                }
            }
            if (receiveMode) {
                // The second --receive used to overwrite the first silently: a command line that asked
                // for two streams got one, with no warning. Headless mode runs one card, so say so.
                cliError("--receive runs one card per process: a second --receive is not supported. "
                         "Start another spout-put process for the second stream, or use the Receive page "
                         "for multiple cards.");
                return 2;
            }
            receiveMode = true;
            receiveUrl = std::move(urlValue);
        } else if (arg == "--receive-label" || arg.rfind("--receive-label=", 0) == 0) {
            if (arg == "--receive-label") {
                if (i + 1 >= argc || std::string(argv[i + 1]).rfind("--", 0) == 0) {
                    cliError("--receive-label requires a nonempty text");
                    return 2;
                }
                receiveLabel = argv[++i];
            } else {
                receiveLabel = arg.substr(16);
            }
            if (receiveLabel.empty()) { cliError("--receive-label requires a nonempty text"); return 2; }
        } else if (arg == "--receive-spout-name" || arg.rfind("--receive-spout-name=", 0) == 0) {
            if (arg == "--receive-spout-name") {
                if (i + 1 >= argc || std::string(argv[i + 1]).rfind("--", 0) == 0) {
                    cliError("--receive-spout-name requires a nonempty name");
                    return 2;
                }
                receiveSpoutName = argv[++i];
            } else {
                receiveSpoutName = arg.substr(21);
            }
            if (receiveSpoutName.empty()) { cliError("--receive-spout-name requires a nonempty name"); return 2; }
            // SpoutDX registers the sender in a fixed-size character array; a longer name is truncated by the
            // SDK rather than refused, so two senders could collide on the truncated prefix.
            if (receiveSpoutName.size() > 255) { cliError("--receive-spout-name must be 1 to 255 characters, got " + std::to_string(receiveSpoutName.size())); return 2; }
        } else if (arg == "--receive-audio-device" || arg.rfind("--receive-audio-device=", 0) == 0) {
            if (arg == "--receive-audio-device") {
                if (i + 1 >= argc || std::string(argv[i + 1]).rfind("--", 0) == 0) {
                    cliError("--receive-audio-device requires a nonempty endpoint id, or omit it for the system default");
                    return 2;
                }
                receiveAudioDevice = argv[++i];
            } else {
                receiveAudioDevice = arg.substr(23);
            }
            if (receiveAudioDevice.empty()) { cliError("--receive-audio-device requires a nonempty endpoint id, or omit it for the system default"); return 2; }
        } else if (arg == "--receive-buffer-ms" || arg.rfind("--receive-buffer-ms=", 0) == 0) {
            std::string raw;
            if (arg == "--receive-buffer-ms") {
                if (i + 1 >= argc || std::string(argv[i + 1]).rfind("--", 0) == 0) {
                    cliError("--receive-buffer-ms requires a whole number of milliseconds");
                    return 2;
                }
                raw = argv[++i];
            } else {
                raw = arg.substr(20);
            }
            const auto value = parseNonNegativeInteger(raw);
            if (!value) { cliError("--receive-buffer-ms requires a whole number of milliseconds, got \"" + raw + "\""); return 2; }
            if (*value > 250) { cliError("--receive-buffer-ms must be 0 to 250 ms, got " + std::to_string(*value)); return 2; }
            receiveBufferMs = *value;
            receiveBufferGiven = true;
        } else if (arg.find("--password=") == 0) {
            password = arg.substr(11);
        } else if (arg.find("--room=") == 0) {
            room = arg.substr(7);
        } else if (arg.find("--label=") == 0) {
            label = arg.substr(8);
        } else if (arg.find("--server=") == 0) {
            server = arg.substr(9);
        } else if (arg.find("--salt=") == 0) {
            salt = arg.substr(7);
        } else if (arg.find("--video-encoder=") == 0) {
            videoEncoderArg = arg.substr(16);
        } else if (arg.find("--video-codec=") == 0) {
            videoCodecArg = arg.substr(14);
        } else if (arg.find("--ffmpeg-path=") == 0) {
            ffmpegPathArg = arg.substr(14);
        } else if (arg.find("--ffmpeg-options=") == 0) {
            ffmpegOptionsArg = arg.substr(17);
        } else if (arg.find("--ice-mode=") == 0) {
            std::string normalized = arg.substr(11);
            std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (normalized.empty() || normalized == "all") {
                iceMode = versus::webrtc::IceMode::All;
            } else if (normalized == "host" || normalized == "host-only" || normalized == "host_only") {
                iceMode = versus::webrtc::IceMode::HostOnly;
            } else if (normalized == "relay" || normalized == "turn") {
                iceMode = versus::webrtc::IceMode::Relay;
            } else if (normalized == "stun" || normalized == "stun-only" || normalized == "stun_only") {
                iceMode = versus::webrtc::IceMode::StunOnly;
            }
        } else if (arg.find("--window=") == 0) {
            windowFilterArg = arg.substr(9);
        } else if (arg.find("--source=") == 0) {
            videoSourceArg = arg.substr(9);
            std::string normalized = videoSourceArg;
            std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (normalized == "spout" || normalized == "spout2") {
                videoSourceMode = versus::app::VideoSourceMode::Spout;
                videoSourceArg = "spout";
            } else if (normalized == "camera" || normalized == "webcam" || normalized == "video-input") {
                videoSourceMode = versus::app::VideoSourceMode::Camera;
                videoSourceArg = "camera";
            } else if (normalized == "window" || normalized == "game" || normalized == "app") {
                videoSourceMode = versus::app::VideoSourceMode::Window;
                videoSourceArg = "window";
            } else {
                spdlog::warn("[Main] Unknown --source value '{}'; expected window|camera|spout", videoSourceArg);
                videoSourceArg = "window";
                videoSourceMode = versus::app::VideoSourceMode::Window;
            }
        } else if (arg.find("--spout-sender=") == 0) {
            spoutSenderArg = arg.substr(15);
        } else if (arg.find("--camera=") == 0) {
            cameraFilterArg = arg.substr(9);
        } else if (arg.find("--camera-id=") == 0) {
            cameraIdArg = arg.substr(12);
            if (cameraIdArg.empty()) {
                spdlog::error("--camera-id requires an exact, nonempty device ID");
                return 2;
            }
        } else if (arg.find("--audio-codec=") == 0) {
            const auto codec = arg.substr(14);
            if (codec != "opus" && codec != "pcm") {
                spdlog::error("--audio-codec must be opus|pcm");
                return 2;
            }
            pcmAudio = codec == "pcm";
        } else if (arg == "--audio-red") {
            audioRed = true;
            audioRedSpecified = true;
        } else if (arg == "--no-audio-red") {
            audioRed = false;
            audioRedSpecified = true;
        } else if (arg.find("--audio-bitrate-kbps=") == 0) {
            const auto parsed = parsePositiveInteger(arg.substr(21));
            if (!parsed || *parsed < 6 || *parsed > 510) {
                spdlog::error("--audio-bitrate-kbps must be an integer from 6 to 510");
                return 2;
            }
            audioBitrateKbps = *parsed;
        } else if (arg.find("--audio-channels=") == 0) {
            const std::string value = arg.substr(17);
            if (value == "mono" || value == "1") {
                audioChannels = 1;
            } else if (value == "stereo" || value == "2") {
                audioChannels = 2;
            } else if (value == "6") {
                audioChannels = 6;
            } else {
                spdlog::error("--audio-channels must be mono|stereo|1|2|6");
                return 2;
            }
        } else if (arg.find("--audio-source=") == 0) {
            audioSourceArg = arg.substr(15);
            std::string normalized = audioSourceArg;
            std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (normalized == "selected" || normalized == "selected-window" || normalized == "window" ||
                normalized == "app" || normalized == "process") {
                audioSourceMode = versus::app::AudioSourceMode::SelectedWindow;
            } else if (normalized == "default-output" || normalized == "output" || normalized == "system" ||
                       normalized == "system-output") {
                audioSourceMode = versus::app::AudioSourceMode::DefaultOutput;
            } else if (normalized == "communications-output" || normalized == "communication-output" ||
                       normalized == "communications" || normalized == "voip") {
                audioSourceMode = versus::app::AudioSourceMode::CommunicationsOutput;
            } else if (normalized == "default-microphone" || normalized == "microphone" || normalized == "mic" ||
                       normalized == "input" || normalized == "default-input") {
                audioSourceMode = versus::app::AudioSourceMode::DefaultMicrophone;
            } else if (normalized == "none" || normalized == "off" || normalized == "disabled") {
                audioSourceMode = versus::app::AudioSourceMode::None;
            } else {
                spdlog::warn("[Main] Unknown --audio-source value '{}'; expected selected-window|default-output|communications-output|default-microphone|none", audioSourceArg);
                audioSourceArg = "selected-window";
                audioSourceMode = versus::app::AudioSourceMode::SelectedWindow;
            }
        } else if (arg.find("--resolution=") == 0) {
            const std::string resolution = arg.substr(13);
            const auto xPos = resolution.find('x');
            if (xPos != std::string::npos) {
                const auto parsedWidth = parsePositiveInteger(resolution.substr(0, xPos));
                const auto parsedHeight = parsePositiveInteger(resolution.substr(xPos + 1));
                if (parsedWidth && parsedHeight) {
                    width = clampStartupWidth(*parsedWidth);
                    height = clampStartupHeight(*parsedHeight);
                }
            }
        } else if (arg.find("--width=") == 0) {
            const auto parsed = parsePositiveInteger(arg.substr(8));
            if (parsed) {
                width = clampStartupWidth(*parsed);
            }
        } else if (arg.find("--height=") == 0) {
            const auto parsed = parsePositiveInteger(arg.substr(9));
            if (parsed) {
                height = clampStartupHeight(*parsed);
            }
        } else if (arg.find("--fps=") == 0) {
            const auto parsed = parsePositiveInteger(arg.substr(6));
            if (parsed) {
                fps = std::clamp(*parsed, 1, 120);
            }
        } else if (arg.find("--bitrate-kbps=") == 0) {
            const auto parsed = parsePositiveInteger(arg.substr(15));
            if (parsed) {
                bitrateKbps = std::clamp(*parsed, 250, 100000);
            }
        } else if (arg.find("--duration-ms=") == 0) {
            const auto parsed = parsePositiveInteger(arg.substr(14));
            if (parsed) {
                durationMs = std::max(1000, *parsed);
            }
        } else if (arg.find("--max-viewers=") == 0) {
            const auto parsed = parseNonNegativeInteger(arg.substr(14));
            if (parsed) {
                maxViewers = *parsed;
            }
        } else if (arg == "--remote-control") {
            remoteControlEnabled = true;
        } else if (arg == "--disable-room-lq") {
            roomModeLqEnabled = false;
        } else if (arg.find("--remote-token=") == 0) {
            remoteControlToken = arg.substr(15);
        } else if (arg == "--include-microphone" || arg == "--include-mic") {
            includeMicrophone = true;
        } else if (arg.find("--microphone-device=") == 0) {
            microphoneDeviceId = arg.substr(20);
            includeMicrophone = true;
        } else if (arg.find("--mic-device=") == 0) {
            microphoneDeviceId = arg.substr(13);
            includeMicrophone = true;
        } else if (arg.find("--diagnostics-out=") == 0) {
            diagnosticsOutArg = arg.substr(18);
        } else if (arg == "--alpha-workflow") {
            alphaWorkflowEnabled = true;
        } else if (arg.find("--alpha-packing=") == 0) {
            std::string normalized = arg.substr(16);
            std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            alphaPackingConfigured = true;
            if (normalized == "side-by-side-horizontal" || normalized == "side-by-side" ||
                normalized == "sbs") {
                alphaPacking = versus::video::AlphaPacking::SideBySideHorizontal;
            } else {
                // Any other value, "none" included, means "do not pack". A value
                // this ambiguous is not rejected outright because the flag is
                // also how packing is turned back off.
                alphaPacking = versus::video::AlphaPacking::None;
            }
        } else if (arg.find("--alpha-background=") == 0) {
            std::string normalized = arg.substr(19);
            std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            alphaBackgroundConfigured = true;
            if (normalized == "chroma" || normalized == "green" || normalized == "greenscreen") {
                alphaBackgroundMode = versus::video::AlphaBackgroundMode::Chroma;
            } else if (normalized == "opaque" || normalized == "solid" || normalized == "background") {
                alphaBackgroundMode = versus::video::AlphaBackgroundMode::Opaque;
            } else {
                alphaBackgroundMode = versus::video::AlphaBackgroundMode::None;
            }
        } else if (arg.find("--alpha-background-color=") == 0) {
            const auto parsed = parseRgbColor(arg.substr(25));
            if (parsed) {
                alphaBackgroundColor = *parsed;
                alphaBackgroundConfigured = true;
            } else {
                spdlog::warn("[Main] Ignoring invalid --alpha-background-color value '{}'", arg.substr(25));
            }
        } else if (arg == "--local-control") {
            localControlEnabled = true;
        } else if (arg.find("--local-control-port=") == 0) {
            const auto parsed = parseNonNegativeInteger(arg.substr(21));
            if (parsed) {
                localControlPort = std::clamp(*parsed, 0, 65535);
                localControlPortSpecified = true;
                localControlEnabled = true;
            }
        } else if (arg.find("--local-control-token=") == 0) {
            localControlTokenArg = arg.substr(22);
            localControlEnabled = true;
        } else if (arg.find("--local-control-discovery=") == 0) {
            localControlDiscoveryArg = arg.substr(26);
            localControlEnabled = true;
        }
    }
    // SPOUT_PUT_* is the primary name; GAME_CAPTURE_* is the pre-rename alias, only consulted when
    // SPOUT_PUT_LOCAL_CONTROL is unset so SPOUT_PUT_LOCAL_CONTROL=0 wins over GAME_CAPTURE_*.
    if (!localControlEnabled) {
        const char *envLocalControl = std::getenv("SPOUT_PUT_LOCAL_CONTROL");
        if (envLocalControl == nullptr) {
            envLocalControl = std::getenv("GAME_CAPTURE_LOCAL_CONTROL");
        }
        if (boolEnvEnabled(envLocalControl)) {
            localControlEnabled = true;
        }
    }
    if (!localControlPortSpecified) {
        const char *envPort = std::getenv("SPOUT_PUT_LOCAL_CONTROL_PORT");
        if (envPort == nullptr) {
            envPort = std::getenv("GAME_CAPTURE_LOCAL_CONTROL_PORT");
        }
        if (envPort != nullptr) {
            const auto parsed = parseNonNegativeInteger(envPort);
            if (parsed) {
                localControlPort = std::clamp(*parsed, 0, 65535);
            }
        }
    }
    if (localControlTokenArg.empty()) {
        const char *envToken = std::getenv("SPOUT_PUT_LOCAL_CONTROL_TOKEN");
        if (envToken == nullptr) {
            envToken = std::getenv("GAME_CAPTURE_LOCAL_CONTROL_TOKEN");
        }
        if (envToken != nullptr) {
            localControlTokenArg = envToken;
        }
    }
    if (localControlDiscoveryArg.empty()) {
        const char *envDiscovery = std::getenv("SPOUT_PUT_LOCAL_CONTROL_DISCOVERY");
        if (envDiscovery == nullptr) {
            envDiscovery = std::getenv("GAME_CAPTURE_LOCAL_CONTROL_DISCOVERY");
        }
        if (envDiscovery != nullptr) {
            localControlDiscoveryArg = envDiscovery;
        }
    }

    // Set up logging - console for headless, file otherwise
    std::string logPath = versus::diagnostics::parentLogFilePath();
    // Preserve the conventional log name for the first publisher. Other
    // publishers must not truncate or mix records into its active log.
    QLockFile logLock(QString::fromStdString(logPath) + ".lock");
    logLock.setStaleLockTime(0); // Held for the process lifetime, not a short write.
    if (!logLock.tryLock(0)) {
        logPath = versus::diagnostics::uniqueParentLogFilePath(
            logPath, QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
    }
    try {
        std::vector<spdlog::sink_ptr> sinks;
        // Roll the previous run aside on start (rotating_file_sink rotates the
        // existing file to .1) instead of truncating it, so the log of a run
        // that crashed survives the next launch. Verbose logging runs at roughly
        // 3 GB/hour, so the history is capped at 4 x 512 MB and the oldest file
        // is dropped once the cap is reached.
        constexpr std::size_t kLogFileBytes = 512 * 1024 * 1024;
        constexpr std::size_t kLogFileCount = 4;
        sinks.push_back(std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
            versus::diagnostics::spdlogFilename(logPath), kLogFileBytes, kLogFileCount, true));
        if (headless) {
            sinks.push_back(std::make_shared<spdlog::sinks::stdout_sink_mt>());
        }
        auto logger = std::make_shared<spdlog::logger>("spout-put", sinks.begin(), sinks.end());
        spdlog::set_default_logger(logger);
        spdlog::set_level(spdlog::level::debug);
        spdlog::flush_on(spdlog::level::debug);
        spdlog::info("Logging to {}", logPath);
        spdlog::info("Spout Put app starting (headless={})", headless);
    } catch (...) {
        // Fall back to default logger
    }

    // One place for Qt's diagnostics: qWarning/qCritical (the receiver supervisor's card messages
    // and Qt's own warnings, such as a QProcess destroyed while still running) go into the same log
    // as everything else. The text is passed through unchanged; there is no second format.
    qInstallMessageHandler([](QtMsgType type, const QMessageLogContext &, const QString &message) {
        const QByteArray text = message.toUtf8();
        switch (type) {
            case QtDebugMsg:
                spdlog::debug("{}", text.constData());
                break;
            case QtInfoMsg:
                spdlog::info("{}", text.constData());
                break;
            case QtWarningMsg:
                spdlog::warn("{}", text.constData());
                break;
            case QtCriticalMsg:
                spdlog::error("{}", text.constData());
                break;
            case QtFatalMsg:
                spdlog::critical("{}", text.constData());
                // qFatal's own contract is to abort. Installing this handler replaced that, so
                // without the flush and the abort a fatal Qt message would only be logged and the
                // process would keep running in whatever state produced it.
                if (spdlog::default_logger()) {
                    spdlog::default_logger()->flush();
                }
                std::abort();
        }
    });
    if (const char *rtcLog = std::getenv("GAME_CAPTURE_RTC_LOG"); rtcLog != nullptr) {
        std::string normalized = rtcLog;
        std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        if (boolEnvEnabled(rtcLog) || normalized == "verbose") {
            const rtc::LogLevel rtcLevel = normalized == "verbose"
                ? rtc::LogLevel::Verbose
                : rtc::LogLevel::Debug;
            rtc::InitLogger(rtcLevel, [](rtc::LogLevel level, std::string message) {
                if (level <= rtc::LogLevel::Error) {
                    spdlog::error("[libdatachannel] {}", message);
                } else if (level == rtc::LogLevel::Warning) {
                    spdlog::warn("[libdatachannel] {}", message);
                } else {
                    spdlog::debug("[libdatachannel] {}", message);
                }
            });
            spdlog::info("[Main] libdatachannel diagnostic logging enabled ({})", normalized);
        }
    }
    versus::diagnostics::installCrashReporter({
        versus::diagnostics::defaultCrashDirectory(),
        logPath,
        APP_VERSION
    });

    if (windowFilterArg.empty()) {
        const char *envWindowFilter = std::getenv("GAME_CAPTURE_WINDOW_FILTER");
        if (envWindowFilter && *envWindowFilter) {
            windowFilterArg = envWindowFilter;
            spdlog::info("[Main] Using capture window filter from GAME_CAPTURE_WINDOW_FILTER");
        }
    }
    if (spoutSenderArg.empty()) {
        const char *envSpoutSender = std::getenv("GAME_CAPTURE_SPOUT_SENDER");
        if (envSpoutSender && *envSpoutSender) {
            spoutSenderArg = envSpoutSender;
            spdlog::info("[Main] Using Spout sender from GAME_CAPTURE_SPOUT_SENDER");
        }
    }
    if (cameraFilterArg.empty()) {
        const char *envCameraFilter = std::getenv("GAME_CAPTURE_CAMERA");
        if (envCameraFilter && *envCameraFilter) {
            cameraFilterArg = envCameraFilter;
            spdlog::info("[Main] Using camera filter from GAME_CAPTURE_CAMERA");
        }
    }
    if (!settingsDirectory.isEmpty()) {
        if (temporarySettings || headless || !QDir().mkpath(settingsDirectory)) {
            spdlog::error("--settings-dir requires GUI mode, writable storage, and cannot be combined "
                          "with --temporary-settings");
            return 2;
        }
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDirectory);
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settingsDirectory);
    }
    if (videoSourceMode == versus::app::VideoSourceMode::Spout && audioSourceArg == "selected-window") {
        audioSourceArg = "none";
        audioSourceMode = versus::app::AudioSourceMode::None;
        spdlog::info("[Main] Defaulting audio source to none for Spout video source");
    } else if (videoSourceMode == versus::app::VideoSourceMode::Camera &&
               audioSourceArg == "selected-window") {
        audioSourceArg = "none";
        audioSourceMode = versus::app::AudioSourceMode::None;
        spdlog::info("[Main] Camera audio is off unless explicitly selected");
    }

    if (receiveMode) {
        return runHeadlessReceive(argc, argv, receiveUrl, receiveLabel, receiveSpoutName,
                                  receiveAudioDevice, receiveBufferGiven ? receiveBufferMs : 0,
                                  localControlEnabled, localControlPort, localControlTokenArg,
                                  localControlDiscoveryArg, logPath);
    }
    QApplication app(argc, argv);
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    if (QStyleHints *hints = QGuiApplication::styleHints()) {
        hints->setColorScheme(Qt::ColorScheme::Dark);
    }
#endif
    if (QStyleFactory::keys().contains(QStringLiteral("Fusion"), Qt::CaseInsensitive)) {
        app.setStyle(QStringLiteral("Fusion"));
    }
    app.setWindowIcon(QIcon(":/icons/spout-put.ico"));
    app.setProperty("force_exit_without_shutdown", false);
    auto coreHolder = std::make_unique<versus::app::VersusApp>();
    auto &core = *coreHolder;
    core.initialize();
    auto writeDiagnostics = [&core, &diagnosticsOutArg](const char *reason) {
        if (diagnosticsOutArg.empty()) {
            return;
        }
        if (core.writeDiagnosticsJson(diagnosticsOutArg)) {
            spdlog::info("[Diagnostics] Exported diagnostics reason={} path={}",
                         reason ? reason : "unspecified",
                         diagnosticsOutArg);
        } else {
            spdlog::warn("[Diagnostics] Failed to export diagnostics reason={} path={}",
                         reason ? reason : "unspecified",
                         diagnosticsOutArg);
        }
    };
    core.onRuntimeEvent([headless](const std::string &message, bool fatal) {
        if (message.empty()) {
            return;
        }
        if (fatal) {
            spdlog::error("[Runtime] {}", message);
        } else {
            spdlog::warn("[Runtime] {}", message);
        }
        if (headless && fatal) {
            QMetaObject::invokeMethod(qApp, []() { QApplication::exit(3); }, Qt::QueuedConnection);
        }
    });

    QPointer<versus::ui::MainWindow> guiWindow;
    auto invokeOnGui = [&guiWindow, headless](auto &&fn, auto fallback) {
        if (headless || !guiWindow) {
            return fallback();
        }
        using Ret = decltype(fn());
        if (QThread::currentThread() == guiWindow->thread()) {
            return fn();
        }
        Ret out{};
        QMetaObject::invokeMethod(
            guiWindow.data(),
            [&out, &fn]() { out = fn(); },
            Qt::BlockingQueuedConnection);
        return out;
    };
    std::unique_ptr<versus::control::LocalControlServer> localControlServer;
    if (localControlEnabled) {
        localControlServer = std::make_unique<versus::control::LocalControlServer>();
        localControlServer->setDiagnosticsProvider([&core, &guiWindow, &invokeOnGui]() {
            return invokeOnGui(
                [&guiWindow]() { return guiWindow->buildCombinedDiagnosticsJson(); },
                [&core]() { return QByteArray::fromStdString(core.buildDiagnosticsJson()); });
        });
        localControlServer->setWindowSourcesProvider([&core, &guiWindow, &invokeOnGui]() {
            return invokeOnGui(
                [&guiWindow]() {
                    return sourceListToJson(guiWindow->sourceEnumerator()->listWindows());
                },
                [&core]() { return sourceListToJson(core.listWindows()); });
        });
        localControlServer->setCameraSourcesProvider([&core, &guiWindow, &invokeOnGui]() {
            return invokeOnGui(
                [&guiWindow]() {
                    return sourceListToJson(guiWindow->sourceEnumerator()->listCameras());
                },
                [&core]() { return sourceListToJson(core.listCameras()); });
        });
        localControlServer->setSpoutSourcesProvider([&core, &guiWindow, &invokeOnGui]() {
            return invokeOnGui(
                [&guiWindow]() {
                    return sourceListToJson(guiWindow->sourceEnumerator()->listSpoutSenders());
                },
                [&core]() { return sourceListToJson(core.listSpoutSenders()); });
        });
        localControlServer->setAudioInputSourcesProvider([&core, &guiWindow, &invokeOnGui]() {
            return invokeOnGui(
                [&guiWindow]() {
                    return audioInputListToJson(
                        guiWindow->sourceEnumerator()->listAudioInputDevices());
                },
                [&core]() { return audioInputListToJson(core.listAudioInputDevices()); });
        });
        localControlServer->setStopCallback([&core, &guiWindow, headless]() {
            QMetaObject::invokeMethod(qApp, [&core, &guiWindow, headless]() {
                if (!headless && guiWindow) {
                    guiWindow->stopAllSenders();
                    return;
                }
                core.stopLive();
                core.stopCapture();
            }, Qt::QueuedConnection);
        });
        localControlServer->setQuitCallback([&core, &guiWindow, headless]() {
            QMetaObject::invokeMethod(qApp, [&core, &guiWindow, headless]() {
                if (!headless && guiWindow) {
                    guiWindow->requestQuit();
                    return;
                }
                core.stopLive();
                core.stopCapture();
                QApplication::quit();
            }, Qt::QueuedConnection);
        });
        localControlServer->setRefreshPeerTransportsCallback([&core, &guiWindow, &invokeOnGui]() {
            return invokeOnGui(
                [&guiWindow]() {
                    guiWindow->refreshPeerTransportsAll();
                    return guiWindow->senderTabCount();
                },
                [&core]() { return core.refreshPeerTransportsForLocalControl(); });
        });

        versus::control::LocalControlServerConfig controlConfig;
        controlConfig.port = static_cast<quint16>(localControlPort);
        controlConfig.token = QString::fromStdString(localControlTokenArg);
        controlConfig.discoveryPath = QString::fromStdString(localControlDiscoveryArg);
        controlConfig.logPath = QString::fromStdString(logPath);
        if (!localControlServer->start(controlConfig)) {
            spdlog::warn("[Main] Local control server was requested but could not start");
            localControlServer.reset();
        }
    }

    bool hasVideoConfigOverride = false;
    versus::video::EncoderConfig encoderOverride;
    if (!videoEncoderArg.empty()) {
        std::string normalized = videoEncoderArg;
        std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });

        if (normalized == "nvenc" || normalized == "nvidia") {
            encoderOverride.preferredHardware = versus::video::HardwareEncoder::NVENC;
            encoderOverride.explicitEncoderSelection = true;
            hasVideoConfigOverride = true;
        } else if (normalized == "ffmpeg" || normalized == "ffmpeg_nvenc") {
            encoderOverride.preferredHardware = versus::video::HardwareEncoder::NVENC;
            encoderOverride.explicitEncoderSelection = true;
            encoderOverride.forceFfmpegNvenc = true;
            spdlog::warn("[Main] External FFmpeg NVENC mode is experimental; prefer --video-encoder=nvenc for production.");
            hasVideoConfigOverride = true;
        } else if (normalized == "qsv" || normalized == "quicksync" || normalized == "intel") {
            encoderOverride.preferredHardware = versus::video::HardwareEncoder::QuickSync;
            encoderOverride.explicitEncoderSelection = true;
            hasVideoConfigOverride = true;
        } else if (normalized == "amf" || normalized == "amd") {
            encoderOverride.preferredHardware = versus::video::HardwareEncoder::AMF;
            encoderOverride.explicitEncoderSelection = true;
            hasVideoConfigOverride = true;
        } else if (normalized == "software" || normalized == "none") {
            encoderOverride.preferredHardware = versus::video::HardwareEncoder::None;
            encoderOverride.explicitEncoderSelection = true;
            hasVideoConfigOverride = true;
        } else if (normalized == "auto") {
            encoderOverride.explicitEncoderSelection = false;
            hasVideoConfigOverride = true;
        } else {
            spdlog::warn("[Main] Unknown --video-encoder value '{}'; expected auto|nvenc|qsv|amf|software|ffmpeg", videoEncoderArg);
        }
    }

    // An unknown codec leaves the encoder at its default. Only a recognized
    // H.264 request (or no override) is valid for an external destination.
    bool externalCodecAllowed = videoCodecArg.empty();
    if (!videoCodecArg.empty()) {
        std::string normalized = videoCodecArg;
        std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });

        if (normalized == "h264" || normalized == "avc") {
            externalCodecAllowed = true;
            encoderOverride.codec = versus::video::VideoCodec::H264;
            hasVideoConfigOverride = true;
        } else if (normalized == "h265" || normalized == "hevc") {
            encoderOverride.codec = versus::video::VideoCodec::H265;
            hasVideoConfigOverride = true;
        } else if (normalized == "av1") {
            encoderOverride.codec = versus::video::VideoCodec::AV1;
            hasVideoConfigOverride = true;
        } else if (normalized == "vp9") {
            encoderOverride.codec = versus::video::VideoCodec::VP9;
            hasVideoConfigOverride = true;
        } else {
            spdlog::warn("[Main] Unknown --video-codec value '{}'; expected h264|h265|av1|vp9", videoCodecArg);
        }
    }

    // Apply packing consequences before the two flags it overrides, in this one
    // deferred block, so the result is independent of command-line order. Packing
    // and the VP9 alpha track are mutually exclusive (the track would encode a mask
    // the receiver never reads), and a background fill would flatten the packed
    // frame. Clearing enableAlpha explicitly keeps usesVp9AlphaTrack() from running
    // both.
    if (alphaPackingConfigured) {
        encoderOverride.alphaPacking = alphaPacking;
        if (alphaPacking != versus::video::AlphaPacking::None) {
            alphaWorkflowEnabled = false;
            encoderOverride.enableAlpha = false;
            alphaBackgroundMode = versus::video::AlphaBackgroundMode::None;
        }
        hasVideoConfigOverride = true;
    }
    if (alphaWorkflowEnabled) {
        encoderOverride.enableAlpha = true;
        hasVideoConfigOverride = true;
    }
    if (alphaBackgroundConfigured) {
        encoderOverride.alphaBackgroundMode = alphaBackgroundMode;
        encoderOverride.alphaBackgroundRed = alphaBackgroundColor[0];
        encoderOverride.alphaBackgroundGreen = alphaBackgroundColor[1];
        encoderOverride.alphaBackgroundBlue = alphaBackgroundColor[2];
        if (alphaBackgroundMode != versus::video::AlphaBackgroundMode::None) {
            encoderOverride.enableAlpha = false;
        }
        hasVideoConfigOverride = true;
    }

    if (width > 0) {
        encoderOverride.width = width;
        hasVideoConfigOverride = true;
    }
    if (height > 0) {
        encoderOverride.height = height;
        hasVideoConfigOverride = true;
    }
    if (fps > 0) {
        encoderOverride.frameRate = fps;
        encoderOverride.gopSize = fps;
        hasVideoConfigOverride = true;
    }
    if (bitrateKbps > 0) {
        encoderOverride.bitrate = bitrateKbps;
        encoderOverride.minBitrate = std::min(bitrateKbps, std::max(500, bitrateKbps / 2));
        encoderOverride.maxBitrate = bitrateKbps;
        hasVideoConfigOverride = true;
    }
    if (!ffmpegPathArg.empty()) {
        encoderOverride.ffmpegPath = ffmpegPathArg;
        hasVideoConfigOverride = true;
    }
    if (!ffmpegOptionsArg.empty()) {
        encoderOverride.ffmpegOptions = ffmpegOptionsArg;
        hasVideoConfigOverride = true;
    }

    if (outputConfig.protocol == versus::output::Protocol::VdoNinja &&
        (!outputConfig.url.empty() || !outputConfig.bearerToken.empty() || !outputConfig.streamKey.empty() ||
         !outputConfig.streamId.empty() || !outputConfig.passphrase.empty())) {
        spdlog::error("Select --output=whip, srt, rtmp, rtsp, rtsp-udp, udp or rist when supplying external output settings"); return 2;
    }
    if (outputConfig.protocol != versus::output::Protocol::VdoNinja) {
        if (!headless) { spdlog::error("Use advanced output settings in the GUI, or add --headless for output arguments"); return 2; }
        const auto error = versus::output::validateConfig(outputConfig);
        if (!error.empty()) { spdlog::error("{}", error); return 2; }
        if (!externalCodecAllowed || alphaWorkflowEnabled || pcmAudio || audioRed) {
            spdlog::error("External outputs require H.264 and Opus/AAC; alpha, PCM and RED are available with VDO.Ninja"); return 2;
        }
        encoderOverride.codec = versus::video::VideoCodec::H264;
        encoderOverride.enableAlpha = false;
        encoderOverride.bFrames = 0;
        hasVideoConfigOverride = true;
    }
    if (hasVideoConfigOverride) {
        spdlog::info("[Main] Applying video config override: encoder={} codec={} resolution={}x{} fps={} bitrate={}kbps alpha={} alphaBackground={} alphaPacking={}",
                     videoEncoderArg.empty() ? "default" : videoEncoderArg,
                     videoCodecArg.empty() ? "default" : videoCodecArg,
                     encoderOverride.width,
                     encoderOverride.height,
                     encoderOverride.frameRate,
                     encoderOverride.bitrate,
                     encoderOverride.enableAlpha,
                     static_cast<int>(encoderOverride.alphaBackgroundMode),
                     static_cast<int>(encoderOverride.alphaPacking));
        core.setVideoConfig(encoderOverride);
    }
    core.setAudioSourceMode(audioSourceMode);
    // Protect ordinary Opus publishing against isolated loss. External
    // protocols and PCM retain their own transport/negotiation contracts.
    if (!audioRedSpecified && !pcmAudio &&
        outputConfig.protocol == versus::output::Protocol::VdoNinja) {
        audioRed = true;
    }
    if (audioChannels == 6 && pcmAudio) {
        spdlog::error("--audio-channels=6 requires Opus; --audio-codec=pcm supports mono and stereo only");
        return 2;
    }
    if (audioChannels == 6 && audioRedSpecified && audioRed) {
        spdlog::error("--audio-red is not available with --audio-channels=6; six-channel Opus is sent without RED");
        return 2;
    }
    if (pcmAudio && audioRed) {
        spdlog::error("--audio-red currently supports Opus only; PCM RED is not negotiated by the viewer");
        return 2;
    }
    if (!core.setAudioEncodingConfig(audioBitrateKbps, audioChannels, pcmAudio, audioRed)) {
        spdlog::error("Failed to apply audio encoding settings");
        return 2;
    }
    core.setVideoSourceMode(videoSourceMode);
    core.setIncludeMicrophone(includeMicrophone);
    core.setMicrophoneDeviceId(microphoneDeviceId);

    if (headless) {
        // Headless mode - auto-configure and start streaming
        spdlog::info("[Headless] Auto-starting streamId={} room={} password={} server={} durationMs={} maxViewers={} remoteControl={} roomModeLq={} iceMode={} source={} camera={} spoutSender={} audioSource={} includeMicrophone={} microphoneDevice={}",
                     streamId,
                     room.empty() ? "(none)" : room,
                     passwordLogValue(password),
                     server,
                     durationMs,
                     maxViewers,
                     remoteControlEnabled,
                     roomModeLqEnabled,
                     versus::webrtc::iceModeName(iceMode),
                     videoSourceArg,
                     cameraFilterArg.empty() ? "(auto)" : cameraFilterArg,
                     spoutSenderArg.empty() ? "(auto)" : spoutSenderArg,
                     audioSourceArg,
                     includeMicrophone,
                     microphoneDeviceId.empty() ? "(default)" : "(selected)");

        QTimer diagnosticsTimer;
        if (!diagnosticsOutArg.empty()) {
            QObject::connect(&diagnosticsTimer, &QTimer::timeout, [&writeDiagnostics]() {
                writeDiagnostics("headless-periodic");
            });
            diagnosticsTimer.start(5000);
        }

        // Configure
        versus::app::StartOptions options;
        options.output = outputConfig;
        options.server = server;
        options.streamId = streamId;
        options.password = password;
        options.room = room;
        options.label = label;
        options.salt = salt;
        options.maxViewers = maxViewers;
        options.remoteControlEnabled = remoteControlEnabled;
        options.remoteControlToken = remoteControlToken;
        options.roomModeLqEnabled = roomModeLqEnabled;
        options.iceMode = iceMode;
        if (outputConfig.protocol != versus::output::Protocol::VdoNinja) {
            options.streamId.clear(); options.room.clear(); options.password.clear();
            options.remoteControlEnabled = false; options.remoteControlToken.clear(); options.roomModeLqEnabled = false;
        }
        QTimer outputHealthTimer;
        if (outputConfig.protocol != versus::output::Protocol::VdoNinja) {
            QObject::connect(&outputHealthTimer, &QTimer::timeout, [&core, &writeDiagnostics]() {
                const auto status = core.getOutputStatus();
                if (status.state == versus::output::State::Error) {
                    spdlog::error("[Output] {}", status.message);
                    writeDiagnostics("output-error");
                    QApplication::exit(3);
                }
            });
            outputHealthTimer.start(500);
        }

        QTimer::singleShot(
            1000,
            [&core,
             options,
             windowFilterArg,
             videoSourceMode,
             spoutSenderArg,
             cameraFilterArg,
             cameraIdArg]() {
            if (videoSourceMode == versus::app::VideoSourceMode::Camera) {
                auto cameras = core.listCameras();
                if (cameras.empty()) {
                    spdlog::warn("[Headless] No cameras found for capture!");
                    spdlog::default_logger()->flush();
                    QApplication::exit(2);
                    return;
                }

                const versus::video::WindowInfo *selected = nullptr;
                if (!cameraIdArg.empty()) {
                    const auto match = std::find_if(cameras.begin(), cameras.end(), [&](const auto &camera) {
                        return camera.id == cameraIdArg;
                    });
                    if (match == cameras.end()) {
                        spdlog::error("[Headless] No camera has the exact requested --camera-id; no "
                                      "replacement camera will be opened");
                        spdlog::default_logger()->flush();
                        QApplication::exit(2);
                        return;
                    }
                    selected = &*match;
                } else if (!cameraFilterArg.empty()) {
                    selected = versus::video::findBestWindowMatch(cameras, cameraFilterArg);
                    if (!selected) {
                        spdlog::error(
                            "[Headless] No camera matched --camera={} ({} cameras available)",
                            cameraFilterArg,
                            cameras.size());
                        spdlog::default_logger()->flush();
                        QApplication::exit(2);
                        return;
                    }
                } else {
                    selected = &cameras[0];
                }

                spdlog::info(
                    "[Headless] Found {} cameras, capturing: {}",
                    cameras.size(),
                    selected->name);
                core.setVideoSourceMode(versus::app::VideoSourceMode::Camera);
                if (!core.startCapture(versus::app::VideoSourceMode::Camera, selected->id)) {
                    spdlog::error("[Headless] Camera startCapture failed");
                    spdlog::default_logger()->flush();
                    QApplication::exit(3);
                    return;
                }
            } else if (videoSourceMode == versus::app::VideoSourceMode::Spout) {
                auto senders = core.listSpoutSenders();
                if (senders.empty()) {
                    spdlog::warn("[Headless] No Spout2 senders found for capture!");
                    spdlog::default_logger()->flush();
                    QApplication::exit(2);
                    return;
                }

                const versus::video::WindowInfo *selected = nullptr;
                if (!spoutSenderArg.empty()) {
                    selected = versus::video::findBestWindowMatch(senders, spoutSenderArg);
                    if (!selected) {
                        spdlog::error("[Headless] No Spout2 sender matched --spout-sender={} ({} senders available)",
                                      spoutSenderArg,
                                      senders.size());
                        spdlog::default_logger()->flush();
                        QApplication::exit(2);
                        return;
                    }
                } else {
                    selected = &senders[0];
                }

                spdlog::info("[Headless] Found {} Spout2 senders, capturing: {} [{}x{}]",
                             senders.size(),
                             selected->name,
                             selected->width,
                             selected->height);
                core.setVideoSourceMode(versus::app::VideoSourceMode::Spout);
                if (!core.startCapture(versus::app::VideoSourceMode::Spout, selected->id)) {
                    spdlog::error("[Headless] Spout startCapture failed");
                    spdlog::default_logger()->flush();
                    QApplication::exit(3);
                    return;
                }
            } else {
                // Auto-select first available window for capture
                auto windows = core.listWindows();
                if (!windows.empty()) {
                    const versus::video::WindowInfo *selected = nullptr;

                    if (!windowFilterArg.empty()) {
                        selected = versus::video::findBestWindowMatch(windows, windowFilterArg);
                        if (!selected) {
                            spdlog::error("[Headless] No window matched --window={} ({} windows available)",
                                          windowFilterArg,
                                          windows.size());
                            spdlog::default_logger()->flush();
                            QApplication::exit(2);
                            return;
                        }
                    } else {
                        selected = &windows[0];
                    }

                    spdlog::info("[Headless] Found {} windows, capturing: {} [{} {}x{}]",
                                 windows.size(),
                                 selected->name,
                                 selected->executableName,
                                 selected->width,
                                 selected->height);
                    if (!core.startCapture(selected->id)) {
                        spdlog::error("[Headless] startCapture failed");
                        spdlog::default_logger()->flush();
                        QApplication::exit(3);
                        return;
                    }
                } else {
                    spdlog::warn("[Headless] No windows found for capture!");
                    spdlog::default_logger()->flush();
                    QApplication::exit(2);
                    return;
                }
            }

            spdlog::info("[Headless] Going live...");
            spdlog::default_logger()->flush();
            if (!core.goLive(options)) {
                spdlog::error("[Headless] goLive failed!");
                spdlog::default_logger()->flush();
                QApplication::exit(3);
                return;
            }
            spdlog::info("[Headless] Stream started, waiting for connections...");
            spdlog::default_logger()->flush();
        });

        // Run for configurable duration then exit
        QTimer::singleShot(durationMs, [&writeDiagnostics]() {
            spdlog::info("[Headless] Timeout, exiting");
            writeDiagnostics("headless-timeout");
            QApplication::quit();
        });

        const int result = app.exec();
        if (app.property("force_exit_without_shutdown").toBool()) {
            forceExitProcess(result);
        }
        writeDiagnostics("headless-exit");
        core.shutdown();
        return result;
    }

    // Normal GUI mode
    versus::ui::MainWindow::RuntimeOptions runtimeOptions;
    runtimeOptions.persistedSettingsEnabled = !temporarySettings;
    versus::ui::MainWindow window(nullptr, runtimeOptions);
    guiWindow = &window;
    // Keep first launch usable on small screens and at high display scaling.
    // The content already scrolls; maximize rather than shrink its controls.
    const auto *screen = window.screen();
    const auto available = screen ? screen->availableGeometry().size() - QSize(16, 48) : QSize();
    if (screen && (window.width() > available.width() || window.height() > available.height()))
        window.showMaximized();
    else
        window.show();
    const int result = app.exec();
    if (app.property("force_exit_without_shutdown").toBool()) {
        forceExitProcess(result);
    }
    writeDiagnostics("gui-exit");
    core.shutdown();
    return result;
}

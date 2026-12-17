#include "versus/sender/sender_worker.h"

#include "versus/app/versus_app.h"
#include "versus/diagnostics/crash_reporter.h"
#include "versus/output/output_session.h"
#include "versus/receiver/receiver_log.h"
#include "versus/sender/sender_worker_protocol.h"
#include "versus/video/encoder_output_config.h"
#include "versus/video/encoder_selection.h"
#include "versus/video/video_encoder.h"

#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#ifndef APP_VERSION
#define APP_VERSION "dev"
#endif

namespace versus::sender {

namespace {

std::string defaultSenderLogPath(int slot)
{
    const std::filesystem::path dir =
        std::filesystem::path(versus::receiver::logDirectory()) / "sender";
    const auto u8 = (dir / ("sender-" + std::to_string(slot) + "-default.log")).u8string();
    return std::string(u8.begin(), u8.end());
}

bool isMuxedExternalProtocol(output::Protocol protocol)
{
    return protocol == output::Protocol::Srt || protocol == output::Protocol::Udp ||
           protocol == output::Protocol::Rist || protocol == output::Protocol::Rtmp ||
           output::isRtsp(protocol);
}

SenderLiveStateInfo captureLiveState(const app::VersusApp &core)
{
    SenderLiveStateInfo info;
    info.isExternalOutput = core.isExternalOutput();
    info.encoderName = core.getVideoEncoderName();
    info.requestedEncoderMode = core.getRequestedVideoEncoderMode();
    info.encoderCategory = core.getVideoEncoderCategory();
    info.encoderFallbackReason = core.getVideoEncoderFallbackReason();
    info.codecName = core.getVideoCodecName();
    info.hardwareEncoder = core.isHardwareVideoEncoder();
    info.shareLink = core.getShareLink();
    return info;
}

SenderWorkerStats captureStats(app::VersusApp &core)
{
    SenderWorkerStats stats;
    stats.metrics = core.getStreamMetrics();
    stats.health = core.getConnectionHealth();
    stats.sourceHealth = core.getSourceHealth();
    stats.outputStatus = core.getOutputStatus();
    stats.isExternalOutput = core.isExternalOutput();
    stats.encoderName = core.getVideoEncoderName();
    stats.requestedEncoderMode = core.getRequestedVideoEncoderMode();
    stats.encoderCategory = core.getVideoEncoderCategory();
    stats.encoderFallbackReason = core.getVideoEncoderFallbackReason();
    stats.codecName = core.getVideoCodecName();
    stats.hardwareEncoder = core.isHardwareVideoEncoder();
    stats.shareLink = core.getShareLink();
    stats.audioRms = core.getAudioLevelRms();
    stats.audioPeak = core.getAudioPeak();
    stats.primaryAudioRms = core.getPrimaryAudioLevelRms();
    stats.primaryAudioPeak = core.getPrimaryAudioPeak();
    stats.additionalAudioRms = core.getAdditionalAudioLevelRms();
    stats.additionalAudioPeak = core.getAdditionalAudioPeak();
    return stats;
}

}  // namespace

bool senderStartRequiresFfmpeg(const SenderStartConfig &start)
{
    const auto &enc = start.encoderConfig;
    if (isMuxedExternalProtocol(start.startOptions.output.protocol) || enc.enableAlpha) {
        return true;
    }
    return versus::video::detail::requiresExternalFfmpeg(
        versus::video::primaryVideoEncoderConfig(enc));
}

int runSenderWorker(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    std::mutex stdoutMutex;
    const auto emitEvent = [&stdoutMutex](const SenderEvent &event) {
        const std::string line = encodeSenderEvent(event);
        std::lock_guard<std::mutex> lock(stdoutMutex);
        std::cout << line << '\n' << std::flush;
    };

    const auto emitState = [&emitEvent](const std::string &state,
                                        const std::string &detail = {},
                                        const SenderLiveStateInfo &liveInfo = {}) {
        SenderEvent event;
        event.kind = SenderEventKind::State;
        event.state = state;
        event.detail = detail;
        event.liveInfo = liveInfo;
        emitEvent(event);
    };

    SenderStartConfig startConfig;
    bool gotStart = false;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto cmd = decodeSenderCommand(line);
        if (!cmd.has_value()) {
            continue;
        }
        if (cmd->kind == SenderCommandKind::Stop) {
            emitState("stopped");
            return 0;
        }
        if (cmd->kind == SenderCommandKind::Start) {
            startConfig = cmd->start;
            gotStart = true;
            break;
        }
    }

    if (!gotStart) {
        return 0;
    }

    const std::string logPath =
        startConfig.logPath.empty() ? defaultSenderLogPath(startConfig.slot) : startConfig.logPath;
    std::string logError;
    auto logger = versus::receiver::makeReceiverLogger(
        logPath, "spout-put-sender-" + std::to_string(startConfig.slot), &logError);
    spdlog::set_default_logger(logger);
    if (!logError.empty()) {
        std::cerr << "[SenderWorker] Failed to open log '" << logPath << "': " << logError << std::endl;
    }
    spdlog::info("[SenderWorker] Starting slot={} log={}", startConfig.slot, logPath);

    versus::diagnostics::installCrashReporter({
        versus::diagnostics::defaultCrashDirectory(),
        logPath,
        APP_VERSION,
    });

    emitState("starting");

    const auto &enc = startConfig.encoderConfig;
    if (senderStartRequiresFfmpeg(startConfig)) {
        const auto info = versus::video::VideoEncoder::probeFfmpeg(enc.ffmpegPath);
        if (!info.resolved || !info.error.empty()) {
            const std::string reason =
                "FFmpeg unavailable: " + info.error +
                ". Choose a working FFmpeg path or repair the bundled installation.";
            spdlog::error("[SenderWorker] {}", reason);
            emitState("failed", reason);
            logger->flush();
            return 0;
        }
        if (info.bundled && (info.gplEnabled || info.nonfreeEnabled)) {
            const std::string reason =
                "Bundled FFmpeg rejected (GPL/nonfree flags). Repair the installation.";
            spdlog::error("[SenderWorker] {}", reason);
            emitState("failed", reason);
            logger->flush();
            return 0;
        }
        if ((enc.codec == video::VideoCodec::VP9 ||
             (enc.enableAlpha && enc.codec == video::VideoCodec::H264)) &&
            !info.hasLibvpxVp9) {
            const std::string reason =
                "FFmpeg lacks libvpx-vp9. Choose a compatible FFmpeg for the VP9/alpha workflow.";
            spdlog::error("[SenderWorker] {}", reason);
            emitState("failed", reason);
            logger->flush();
            return 0;
        }
    }

    auto core = std::make_unique<app::VersusApp>();

    std::atomic<bool> stopRequested{false};
    std::atomic<bool> fatalTriggered{false};
    std::mutex fatalReasonMutex;
    std::string fatalReason;
    struct CommandState {
        std::mutex mutex;
        std::condition_variable cv;
        std::vector<SenderCommand> commandQueue;
        bool stdinClosed = false;
    };
    auto commandState = std::make_shared<CommandState>();
    const auto fatalReasonText = [&fatalReasonMutex, &fatalReason]() {
        std::lock_guard<std::mutex> lock(fatalReasonMutex);
        return fatalReason;
    };

    // Install the callback before startup: goLive reports why it failed through this callback, so
    // registering it afterwards would replace the actionable reason with a generic failure.
    core->onRuntimeEvent([&emitEvent,
                          &stopRequested,
                          &fatalTriggered,
                          &fatalReasonMutex,
                          &fatalReason,
                          commandState](const std::string &message, bool fatal) {
        if (message.empty()) {
            return;
        }
        SenderEvent ev;
        ev.kind = SenderEventKind::RuntimeEvent;
        ev.message = message;
        ev.fatal = fatal;
        emitEvent(ev);

        if (fatal && !stopRequested.load(std::memory_order_relaxed)) {
            {
                std::lock_guard<std::mutex> lock(fatalReasonMutex);
                if (fatalReason.empty()) {
                    fatalReason = message;
                }
            }
            fatalTriggered.store(true, std::memory_order_relaxed);
            commandState->cv.notify_all();
        }
    });

    if (!core->initialize()) {
        // Detach before the scope unwinds: this callback captures stack locals declared after core.
        core->onRuntimeEvent(nullptr);
        std::string reason = fatalReasonText();
        if (reason.empty()) {
            reason = "Failed to initialize sender runtime";
        }
        spdlog::error("[SenderWorker] {}", reason);
        emitState("failed", reason);
        logger->flush();
        return 0;
    }

    auto cleanupCore = [&core]() {
        if (!core) {
            return;
        }
        try {
            core->onRuntimeEvent(nullptr);
            core->stopLive();
            core->stopCapture();
            core->shutdown();
        } catch (const std::exception &e) {
            spdlog::warn("[SenderWorker] Cleanup exception: {}", e.what());
        } catch (...) {
            spdlog::warn("[SenderWorker] Cleanup unknown exception");
        }
    };

    try {
        core->setSelectedWindow(startConfig.selectedSourceId);
        core->setVideoSourceMode(startConfig.videoSourceMode);
        core->setCameraCaptureConfig(
            startConfig.cameraCaptureWidth,
            startConfig.cameraCaptureHeight,
            startConfig.cameraCaptureFps);
        core->setVideoConfig(startConfig.encoderConfig);
        core->setAudioSourceMode(startConfig.audioSourceMode);
        core->setIncludeMicrophone(startConfig.includeMicrophone);
        core->setMicrophoneDeviceId(startConfig.microphoneDeviceId);
        core->setAudioMixConfig(startConfig.primaryAudioGain,
                                startConfig.microphoneAudioGain,
                                startConfig.audioLimiterEnabled);
        core->setPrimaryAudioMuted(startConfig.primaryMuted);
        core->setMicrophoneMuted(startConfig.microphoneMuted);
        core->setSendPacingMaxQueueMs(startConfig.sendPacingMaxQueueMs);
        core->setSendPacingEnabled(startConfig.sendPacingEnabled);
        core->setPackedAlphaShoulderClampEnabled(startConfig.packedAlphaShoulderClamp);

        if (!core->setAudioEncodingConfig(startConfig.audioBitrateKbps,
                                          startConfig.audioChannels,
                                          startConfig.pcmAudio,
                                          startConfig.audioRed)) {
            std::string reason = fatalReasonText();
            if (reason.empty()) {
                reason = (startConfig.audioChannels == 6 && startConfig.pcmAudio)
                    ? "Six-channel audio requires Opus. Select Opus to start."
                    : "Failed to apply audio encoding settings";
            }
            cleanupCore();
            emitState("failed", reason);
            logger->flush();
            return 0;
        }

        if (!core->startCapture(startConfig.videoSourceMode, startConfig.selectedSourceId)) {
            std::string reason = core->lastCaptureError();
            if (reason.empty()) {
                reason = fatalReasonText();
            }
            if (reason.empty()) {
                reason = "Failed to start capture";
            }
            cleanupCore();
            emitState("failed", reason);
            logger->flush();
            return 0;
        }

        if (!core->goLive(startConfig.startOptions)) {
            std::string reason = fatalReasonText();
            if (reason.empty()) {
                reason = "Failed to connect";
            }
            cleanupCore();
            emitState("failed", reason);
            logger->flush();
            return 0;
        }
    } catch (const std::exception &e) {
        spdlog::error("[SenderWorker] Startup exception: {}", e.what());
        cleanupCore();
        emitState("failed", std::string("Startup failed: ") + e.what());
        logger->flush();
        return 0;
    } catch (...) {
        spdlog::error("[SenderWorker] Startup unknown exception");
        cleanupCore();
        std::string reason = fatalReasonText();
        if (reason.empty()) {
            reason = "Startup failed; see log";
        }
        emitState("failed", reason);
        logger->flush();
        return 0;
    }

    emitState("live", {}, captureLiveState(*core));

    std::thread statsThread([&core,
                             &emitEvent,
                             &stopRequested,
                             &fatalTriggered,
                             &fatalReasonMutex,
                             &fatalReason,
                             commandState]() {
        while (!stopRequested.load(std::memory_order_relaxed) &&
               !fatalTriggered.load(std::memory_order_relaxed)) {
            SenderEvent ev;
            ev.kind = SenderEventKind::Stats;
            ev.stats = captureStats(*core);
            emitEvent(ev);

            if (ev.stats.isExternalOutput &&
                ev.stats.outputStatus.state == output::State::Error) {
                {
                    std::lock_guard<std::mutex> lock(fatalReasonMutex);
                    if (fatalReason.empty()) {
                        fatalReason = ev.stats.outputStatus.message.empty()
                                          ? "External output failed"
                                          : ev.stats.outputStatus.message;
                    }
                }
                fatalTriggered.store(true, std::memory_order_relaxed);
                commandState->cv.notify_all();
                break;
            }

            std::unique_lock<std::mutex> waitLock(commandState->mutex);
            commandState->cv.wait_for(waitLock, std::chrono::milliseconds(1000), [&]() {
                return stopRequested.load(std::memory_order_relaxed) ||
                       fatalTriggered.load(std::memory_order_relaxed);
            });
        }
    });

    // Read stdin on a dedicated thread so fatal runtime/output errors unwind immediately
    // even while stdin is idle. The reader owns shared state only, so detaching it on a fatal exit
    // cannot leave it touching this function's stack.
    auto readerStopFlag = std::make_shared<std::atomic<bool>>(false);
    std::thread stdinReader([readerStopFlag, commandState]() {
        std::string cmdLine;
        while (!readerStopFlag->load(std::memory_order_relaxed) && std::getline(std::cin, cmdLine)) {
            if (!cmdLine.empty() && cmdLine.back() == '\r') {
                cmdLine.pop_back();
            }
            const auto parsed = decodeSenderCommand(cmdLine);
            if (!parsed.has_value()) {
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(commandState->mutex);
                commandState->commandQueue.push_back(*parsed);
            }
            commandState->cv.notify_all();
            if (parsed->kind == SenderCommandKind::Stop) {
                return;
            }
        }
        {
            std::lock_guard<std::mutex> lock(commandState->mutex);
            commandState->stdinClosed = true;
        }
        commandState->cv.notify_all();
    });

    while (!stopRequested.load(std::memory_order_relaxed) &&
           !fatalTriggered.load(std::memory_order_relaxed)) {
        std::vector<SenderCommand> pending;
        {
            std::unique_lock<std::mutex> lock(commandState->mutex);
            commandState->cv.wait(lock, [&]() {
                return stopRequested.load(std::memory_order_relaxed) ||
                       fatalTriggered.load(std::memory_order_relaxed) ||
                       commandState->stdinClosed ||
                       !commandState->commandQueue.empty();
            });
            pending.swap(commandState->commandQueue);
            if (commandState->stdinClosed && pending.empty()) {
                stopRequested.store(true, std::memory_order_relaxed);
                break;
            }
        }

        for (const auto &cmd : pending) {
            switch (cmd.kind) {
                case SenderCommandKind::Start:
                    break;
                case SenderCommandKind::Stop:
                    stopRequested.store(true, std::memory_order_relaxed);
                    commandState->cv.notify_all();
                    break;
                case SenderCommandKind::SetLiveBitrate:
                    if (!core->setRuntimeVideoBitrate(cmd.liveBitrateKbps)) {
                        SenderEvent ev;
                        ev.kind = SenderEventKind::RuntimeEvent;
                        ev.message = "Live bitrate change was rejected by the encoder.";
                        ev.fatal = false;
                        emitEvent(ev);
                    }
                    break;
                case SenderCommandKind::SetMutes:
                    core->setPrimaryAudioMuted(cmd.primaryMuted);
                    core->setMicrophoneMuted(cmd.microphoneMuted);
                    break;
                case SenderCommandKind::SetSendPacing:
                    core->setSendPacingMaxQueueMs(cmd.sendPacingMaxQueueMs);
                    core->setSendPacingEnabled(cmd.sendPacingEnabled);
                    break;
                case SenderCommandKind::SetShoulderClamp:
                    core->setPackedAlphaShoulderClampEnabled(cmd.packedAlphaShoulderClamp);
                    break;
                case SenderCommandKind::RefreshPeerTransports:
                    core->refreshPeerTransportsForLocalControl();
                    break;
                case SenderCommandKind::GetDiagnostics: {
                    SenderEvent ev;
                    ev.kind = SenderEventKind::Diagnostics;
                    ev.diagnosticsJson = core->buildDiagnosticsJson();
                    emitEvent(ev);
                    break;
                }
            }
            if (stopRequested.load(std::memory_order_relaxed)) {
                break;
            }
        }
    }

    stopRequested.store(true, std::memory_order_relaxed);
    readerStopFlag->store(true, std::memory_order_relaxed);
    commandState->cv.notify_all();
    if (statsThread.joinable()) {
        statsThread.join();
    }
    bool stdinClosed = false;
    {
        std::lock_guard<std::mutex> lock(commandState->mutex);
        stdinClosed = commandState->stdinClosed;
    }
    bool detachedReader = false;
    if (stdinReader.joinable()) {
        // If exiting on fatal error while stdin is still open and idle, detach so cleanup never
        // hangs. The reader holds a shared_ptr to the state it uses, never a pointer here.
        if (fatalTriggered.load(std::memory_order_relaxed) && !stdinClosed) {
            stdinReader.detach();
            detachedReader = true;
        } else {
            stdinReader.join();
        }
    }

    cleanupCore();

    if (fatalTriggered.load(std::memory_order_relaxed)) {
        const std::string reason = fatalReasonText();
        emitState("failed", reason.empty() ? "Stream ended unexpectedly" : reason);
        logger->flush();
        if (detachedReader) {
            // The detached reader can still be blocked in std::getline on std::cin; exit without
            // running static destructors underneath it.
            std::_Exit(0);
        }
        return 0;
    }
    emitState("stopped");
    logger->flush();
    return 0;
}

}  // namespace versus::sender

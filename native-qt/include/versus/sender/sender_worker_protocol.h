#pragma once

#include "versus/app/versus_app.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// Worker protocol for isolated sender processes: JSON lines over stdin/stdout.
//
// The parent (SenderSupervisor) writes commands; the worker answers with events.
// Qt-free so both the worker runner and unit tests link cleanly without UI dependencies.
// One compact JSON object per line.

namespace versus::sender {

enum class SenderCommandKind {
    Start,
    Stop,
    SetLiveBitrate,
    SetMutes,
    SetSendPacing,
    SetShoulderClamp,
    RefreshPeerTransports,
    GetDiagnostics,
};

struct SenderStartConfig {
    int slot = 0;
    std::string logPath;
    app::VideoSourceMode videoSourceMode = app::VideoSourceMode::Window;
    std::string selectedSourceId;
    int cameraCaptureWidth = 0;
    int cameraCaptureHeight = 0;
    int cameraCaptureFps = 0;
    video::EncoderConfig encoderConfig;
    app::StartOptions startOptions;
    app::AudioSourceMode audioSourceMode = app::AudioSourceMode::SelectedWindow;
    bool includeMicrophone = false;
    std::string microphoneDeviceId;
    float primaryAudioGain = 1.0f;
    float microphoneAudioGain = 1.0f;
    bool audioLimiterEnabled = true;
    bool primaryMuted = false;
    bool microphoneMuted = false;
    int audioBitrateKbps = defaults::AudioBitrateKbps;
    int audioChannels = 2;
    bool pcmAudio = false;
    bool audioRed = true;
    bool sendPacingEnabled = false;
    int sendPacingMaxQueueMs = 50;
    bool packedAlphaShoulderClamp = false;
};

struct SenderCommand {
    SenderCommandKind kind = SenderCommandKind::Stop;

    SenderStartConfig start;

    // SetLiveBitrate
    int liveBitrateKbps = 0;

    // SetMutes
    bool primaryMuted = false;
    bool microphoneMuted = false;

    // SetSendPacing
    bool sendPacingEnabled = false;
    int sendPacingMaxQueueMs = 50;

    // SetShoulderClamp
    bool packedAlphaShoulderClamp = false;
};

struct SenderLiveStateInfo {
    bool isExternalOutput = false;
    std::string encoderName;
    std::string requestedEncoderMode;
    std::string encoderCategory;
    std::string encoderFallbackReason;
    std::string codecName;
    bool hardwareEncoder = false;
    std::string shareLink;
};

struct SenderWorkerStats {
    app::StreamMetrics metrics;
    app::ConnectionHealth health;
    app::SourceHealth sourceHealth;
    output::Status outputStatus;
    bool isExternalOutput = false;
    std::string encoderName;
    std::string requestedEncoderMode;
    std::string encoderCategory;
    std::string encoderFallbackReason;
    std::string codecName;
    bool hardwareEncoder = false;
    std::string shareLink;
    float audioRms = 0.0f;
    float audioPeak = 0.0f;
    float primaryAudioRms = 0.0f;
    float primaryAudioPeak = 0.0f;
    float additionalAudioRms = 0.0f;
    float additionalAudioPeak = 0.0f;
};

enum class SenderEventKind {
    State,
    Stats,
    RuntimeEvent,
    Diagnostics,
};

struct SenderEvent {
    SenderEventKind kind = SenderEventKind::State;

    // State: "starting", "live", "stopped", "failed"
    std::string state;
    std::string detail;
    SenderLiveStateInfo liveInfo;

    // Stats
    SenderWorkerStats stats;

    // RuntimeEvent
    std::string message;
    bool fatal = false;

    // Diagnostics
    std::string diagnosticsJson;
};

std::string encodeSenderCommand(const SenderCommand &command);
std::string encodeSenderEvent(const SenderEvent &event);

// Returns nullopt for malformed or unknown messages.
std::optional<SenderCommand> decodeSenderCommand(std::string_view line);
std::optional<SenderEvent> decodeSenderEvent(std::string_view line);

}  // namespace versus::sender

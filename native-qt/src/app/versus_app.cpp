#include "versus/app/versus_app.h"

#include "versus/receiver/receiver_diagnostics.h"

#include "versus/app/video_control_snapshot.h"
#include "versus/app/encoder_recovery_policy.h"
#include "versus/app/frame_trace.h"
#include "versus/video/frame_waiter.h"
#include "versus/app/keyframe_request_policy.h"
#include "versus/receiver/packed_alpha_protocol.h"
#include "versus/app/remote_control_policy.h"

#include "versus/audio/audio_format_converter.h"
#include "versus/video/aspect_fit.h"
#include "versus/video/encoder_output_config.h"
#include "versus/webrtc/round_trip_time_policy.h"

#include <mfapi.h>
#include <objbase.h>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <QtCore/QCryptographicHash>
#include <QtCore/QSaveFile>

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstddef>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

namespace versus::app {

namespace detail {

std::string sha256Hex(const std::string &value) {
    return QCryptographicHash::hash(
               QByteArray::fromStdString(value),
               QCryptographicHash::Sha256)
        .toHex()
        .toStdString();
}

}  // namespace detail

namespace {

// packed-sbs-v1 announcement state.
//
// The token is sent once per connection, and its gen counts announcements for this process, so a
// receiver can tell a fresh announcement from a replayed one. Both live here rather than on
// PeerSession because the announcement is a wire detail of this translation unit: a peer that
// closes forgets its entry, and the next connection announces again with a higher gen.
std::mutex g_packedAlphaAnnounceMutex;
versus::receiver::PackedAlphaAnnouncer g_packedAlphaAnnouncer;
// Which connection announced which transport generation. The policy itself is
// PackedAlphaAnnounceTracker, unit-tested next to the codec; this translation unit owns only the
// lock around it, because the callbacks that reach it arrive on WebRTC threads.
versus::receiver::PackedAlphaAnnounceTracker g_packedAlphaAnnounceTracker;

std::string packedAlphaAnnounceKey(const std::string &uuid, const std::string &session)
{
    return uuid + ":" + session;
}

// The encoder-config derivation rules used to live here. They moved to
// versus/video/encoder_output_config.h when the packed alpha mode made them
// worth gating directly; these declarations keep every existing call site in
// this file unchanged.
using versus::video::alphaTrackDimensions;
using versus::video::alphaVideoEncoderConfig;
using versus::video::lqVideoEncoderConfig;
using versus::video::packedFrameWidth;
using versus::video::packedFrameHeight;
using versus::video::packedGeometryFitsEncoder;
using versus::video::packedGeometryWarning;
using versus::video::primaryVideoEncoderConfig;
using versus::video::supportsVp9AlphaTrack;
using versus::video::usesVp9AlphaTrack;

// The concurrent stereo fallback a six-channel stream carries for receivers that
// cannot take multiopus. It is a second encoded stream, so it must not be given
// the full target bitrate as well: that would silently double the uplink. The
// quarter share is bounded so a low target still gets an intelligible fallback
// and a high one does not spend more than 96 kbps on a fallback nobody may use.
int stereoFallbackBitrateKbps(int sixChannelKbps) {
    return std::clamp(sixChannelKbps / 4, 32, 96);
}

#ifndef APP_VERSION
#define APP_VERSION "dev"
#endif

constexpr int64_t kPeriodicKeyframeMs = 2500;
constexpr int64_t kDataInfoIntervalMs = 2000;
constexpr int64_t kPrimaryAudioActiveWindowMs = 250;
constexpr int64_t kRoomInitGracePeriodMs = 1500;
constexpr int64_t kDirectInitGracePeriodMs = 1000;
constexpr int64_t kDisconnectedPeerPruneMs = 90000;
constexpr int64_t kResizeKeyframeCooldownMs = 700;
constexpr int64_t kPendingRemoteCandidateTtlMs = 15000;
constexpr int kHardwareFailSampleWindow = 300;
constexpr double kHardwareFailRatioThreshold = 0.35;
constexpr int kHardwareMaxSelfRecoveries = 2;
constexpr int kLqWidth = 640;
constexpr int kLqHeight = 360;
constexpr int kLqFps = 30;
constexpr int kLqBitrateKbps = 2000;
constexpr std::size_t kPendingRemoteCandidatesMaxPerPeer = 100;

int64_t steadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

float currentAudioMeter(const std::atomic<float> &level, const std::atomic<int64_t> &lastChunk) {
    const auto last = lastChunk.load(std::memory_order_relaxed);
    // A dead device does not deliver zero-valued samples. Expire its last
    // reading so the UI/API never present a frozen meter as live audio.
    return last > 0 && steadyNowMs() - last <= kPrimaryAudioActiveWindowMs
        ? level.load(std::memory_order_relaxed) : 0.0f;
}

struct PeerCallbackSchedule {
    GenerationTaggedPeerOperationExecutor::Priority priority =
        GenerationTaggedPeerOperationExecutor::Priority::Ordinary;
    GenerationTaggedPeerOperationExecutor::Criticality criticality =
        GenerationTaggedPeerOperationExecutor::Criticality::State;
    std::string coalesceKey;
};

PeerCallbackSchedule schedulePeerDataMessage(const std::string &message) {
    using Priority = GenerationTaggedPeerOperationExecutor::Priority;
    using Criticality = GenerationTaggedPeerOperationExecutor::Criticality;
    const auto msg = nlohmann::json::parse(message, nullptr, false);
    if (msg.is_discarded() || !msg.is_object()) {
        return {};
    }
    if (msg.contains("hangup")) {
        return {Priority::Critical, Criticality::Convergent, "remote-hangup"};
    }
    bool cleanupRequested = false;
    if (msg.contains("request") && msg["request"].is_string()) {
        std::string request = msg["request"].get<std::string>();
        std::transform(
            request.begin(),
            request.end(),
            request.begin(),
            [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
        cleanupRequested = request == "cleanup";
    }
    if (msg.contains("bye") || cleanupRequested) {
        return {Priority::Critical, Criticality::Convergent, "peer-cleanup"};
    }
    if (msg.contains("iceRestartRequest")) {
        return {Priority::Critical, Criticality::Convergent, "ice-restart"};
    }
    if (msg.contains("refreshAll")) {
        return {Priority::Critical, Criticality::Convergent, "refresh-all"};
    }
    if (msg.contains("refreshConnection")) {
        return {Priority::Critical, Criticality::Convergent, "refresh-connection"};
    }
    if (msg.contains("description")) {
        // Only the newest queued answer/offer description for one peer can
        // describe the recoverable transport state. Trickle candidates remain
        // ordinary, bounded per peer, and ordered within that peer's queue.
        return {Priority::Critical, Criticality::Replaceable, "signal-description"};
    }
    return {Priority::Ordinary, Criticality::State, videoControlSnapshotKey(msg)};
}

const char *peerOperationEnqueueResultName(
    GenerationTaggedPeerOperationExecutor::EnqueueResult result) {
    using Result = GenerationTaggedPeerOperationExecutor::EnqueueResult;
    switch (result) {
        case Result::Queued:
            return "queued";
        case Result::CoalescedCritical:
            return "coalesced-critical";
        case Result::CoalescedOrdinary:
            return "coalesced-ordinary";
        case Result::QueuedAfterEvictingOrdinary:
            return "queued-after-ordinary-eviction";
        case Result::QueuedAfterEvictingCritical:
            return "queued-after-critical-eviction";
        case Result::RejectedInvalid:
            return "rejected-invalid";
        case Result::RejectedStopped:
            return "rejected-stopped";
        case Result::RejectedOrdinaryCapacity:
            return "rejected-ordinary-capacity";
        case Result::RejectedCriticalCapacity:
            return "rejected-critical-capacity";
    }
    return "unknown";
}

void advanceMonotonic(std::atomic<int64_t> &target, int64_t value) {
    int64_t current = target.load(std::memory_order_relaxed);
    while (value > current &&
           !target.compare_exchange_weak(
               current,
               value,
               std::memory_order_relaxed,
               std::memory_order_relaxed)) {
    }
}

void advanceMonotonic(std::atomic<uint64_t> &target, uint64_t value) {
    uint64_t current = target.load(std::memory_order_relaxed);
    while (value > current &&
           !target.compare_exchange_weak(
               current,
               value,
               std::memory_order_relaxed,
               std::memory_order_relaxed)) {
    }
}

std::string generatePeerSessionId() {
    static std::atomic<uint64_t> sequence{0};
    return "gc-" + std::to_string(steadyNowMs()) + "-" +
        std::to_string(sequence.fetch_add(1, std::memory_order_relaxed) + 1);
}

#ifdef _WIN32
uint64_t fileTimeToUint64(const FILETIME &value) {
    ULARGE_INTEGER converted{};
    converted.LowPart = value.dwLowDateTime;
    converted.HighPart = value.dwHighDateTime;
    return converted.QuadPart;
}
#endif

std::string toLowerCopy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

const char *hardwareEncoderLabel(video::HardwareEncoder encoder) {
    switch (encoder) {
        case video::HardwareEncoder::NVENC:
            return "NVENC";
        case video::HardwareEncoder::QuickSync:
            return "QuickSync";
        case video::HardwareEncoder::AMF:
            return "AMF";
        case video::HardwareEncoder::None:
        default:
            return "Software";
    }
}

bool encoderNameMatchesHardwarePreference(const std::string &encoderName, video::HardwareEncoder mode) {
    const std::string lower = toLowerCopy(encoderName);
    switch (mode) {
        case video::HardwareEncoder::NVENC:
            return lower.find("nvidia") != std::string::npos ||
                   lower.find("nvenc") != std::string::npos ||
                   lower.find("geforce") != std::string::npos;
        case video::HardwareEncoder::QuickSync:
            return lower.find("intel") != std::string::npos ||
                   lower.find("quick sync") != std::string::npos ||
                   lower.find("qsv") != std::string::npos;
        case video::HardwareEncoder::AMF:
            return lower.find("amd") != std::string::npos ||
                   lower.find("amf") != std::string::npos ||
                   lower.find("radeon") != std::string::npos;
        case video::HardwareEncoder::None:
        default:
            return false;
    }
}

bool isStreamIdInUseAlert(const std::string &messageLower) {
    return messageLower.find("streamid-already-published") != std::string::npos ||
           messageLower.find("already in use") != std::string::npos ||
           messageLower.find("already has this stream id") != std::string::npos ||
           messageLower.find("already has this streamid") != std::string::npos ||
           messageLower.find("duplicate stream") != std::string::npos ||
           ((messageLower.find("stream") != std::string::npos ||
             messageLower.find("stream id") != std::string::npos ||
             messageLower.find("streamid") != std::string::npos) &&
            (messageLower.find("in use") != std::string::npos ||
             messageLower.find("already has") != std::string::npos));
}

bool jsonBoolLike(const nlohmann::json &value, bool defaultValue) {
    if (value.is_boolean()) {
        return value.get<bool>();
    }
    if (value.is_number_integer()) {
        if (value.is_number_unsigned()) {
            return value.get<uint64_t>() != 0;
        }
        return value.get<int64_t>() != 0;
    }
    if (value.is_number_float()) {
        const double numeric = value.get<double>();
        return std::isfinite(numeric) ? numeric != 0.0 : defaultValue;
    }
    if (value.is_string()) {
        const std::string lower = toLowerCopy(value.get<std::string>());
        if (lower == "1" || lower == "true" || lower == "yes" || lower == "on") {
            return true;
        }
        if (lower == "0" || lower == "false" || lower == "no" || lower == "off") {
            return false;
        }
    }
    return defaultValue;
}

bool jsonToggleBool(const nlohmann::json &value, bool currentValue, bool defaultValue) {
    if (value.is_string()) {
        const std::string lower = toLowerCopy(value.get<std::string>());
        if (lower == "toggle") {
            return !currentValue;
        }
    }
    return jsonBoolLike(value, defaultValue);
}

int jsonIntLike(const nlohmann::json &value, int defaultValue = 0) {
    if (value.is_number_integer()) {
        if (value.is_number_unsigned()) {
            const auto numeric = value.get<uint64_t>();
            if (numeric > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
                return std::numeric_limits<int>::max();
            }
            return static_cast<int>(numeric);
        }
        const auto numeric = value.get<int64_t>();
        if (numeric > static_cast<int64_t>(std::numeric_limits<int>::max())) {
            return std::numeric_limits<int>::max();
        }
        if (numeric < static_cast<int64_t>(std::numeric_limits<int>::min())) {
            return std::numeric_limits<int>::min();
        }
        return static_cast<int>(numeric);
    }
    if (value.is_number_float()) {
        const double rounded = std::round(value.get<double>());
        if (!std::isfinite(rounded)) {
            return defaultValue;
        }
        if (rounded > static_cast<double>(std::numeric_limits<int>::max())) {
            return std::numeric_limits<int>::max();
        }
        if (rounded < static_cast<double>(std::numeric_limits<int>::min())) {
            return std::numeric_limits<int>::min();
        }
        return static_cast<int>(rounded);
    }
    if (value.is_string()) {
        try {
            return std::stoi(value.get<std::string>());
        } catch (...) {
            return defaultValue;
        }
    }
    return defaultValue;
}

bool parseResolutionString(const std::string &value, int &width, int &height) {
    const auto xPos = value.find('x');
    if (xPos == std::string::npos) {
        return false;
    }
    try {
        width = std::stoi(value.substr(0, xPos));
        height = std::stoi(value.substr(xPos + 1));
        return width > 0 && height > 0;
    } catch (...) {
        width = 0;
        height = 0;
        return false;
    }
}

std::string resolutionLabel(int width, int height) {
    if (width <= 0 || height <= 0) {
        return {};
    }
    return std::to_string(width) + " x " + std::to_string(height);
}

bool sdpAnswerRejectsVideoMLine(const std::string &sdp) {
    std::istringstream stream(sdp);
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("m=video ", 0) != 0) {
            continue;
        }

        std::istringstream media(line);
        std::string mediaType;
        int port = -1;
        media >> mediaType >> port;
        return port == 0;
    }
    return false;
}

int clampEvenDimension(int value, int minimum, int maximum) {
    const int clamped = std::clamp(value, minimum, maximum);
    return std::max(2, clamped & ~1);
}

int deriveAspectDimension(int knownValue, int knownAspect, int derivedAspect) {
    if (knownValue <= 0 || knownAspect <= 0 || derivedAspect <= 0) {
        return 0;
    }
    return std::max(1, static_cast<int>(std::lround(
                           static_cast<double>(knownValue) *
                           static_cast<double>(derivedAspect) /
                           static_cast<double>(knownAspect))));
}

struct CompletedResolution {
    int width = 0;
    int height = 0;
};

CompletedResolution completeResolutionRequest(int requestedWidth,
                                              int requestedHeight,
                                              int aspectWidth,
                                              int aspectHeight) {
    constexpr int kMinWidth = 160;
    constexpr int kMaxWidth = 3840;
    constexpr int kMinHeight = 90;
    constexpr int kMaxHeight = 2160;

    CompletedResolution result;
    const bool widthRequested = requestedWidth > 0;
    const bool heightRequested = requestedHeight > 0;
    if (!widthRequested && !heightRequested) {
        return result;
    }

    const int baseWidth = aspectWidth > 0 ? aspectWidth : 16;
    const int baseHeight = aspectHeight > 0 ? aspectHeight : 9;

    if (widthRequested && heightRequested) {
        result.width = clampEvenDimension(requestedWidth, kMinWidth, kMaxWidth);
        result.height = clampEvenDimension(requestedHeight, kMinHeight, kMaxHeight);
        return result;
    }

    if (heightRequested) {
        result.height = clampEvenDimension(requestedHeight, kMinHeight, kMaxHeight);
        const int derivedWidth = deriveAspectDimension(result.height, baseHeight, baseWidth);
        if (derivedWidth > kMaxWidth) {
            result.width = kMaxWidth;
            result.height = clampEvenDimension(
                deriveAspectDimension(result.width, baseWidth, baseHeight),
                kMinHeight,
                kMaxHeight);
        } else if (derivedWidth < kMinWidth) {
            result.width = kMinWidth;
            result.height = clampEvenDimension(
                deriveAspectDimension(result.width, baseWidth, baseHeight),
                kMinHeight,
                kMaxHeight);
        } else {
            result.width = clampEvenDimension(derivedWidth, kMinWidth, kMaxWidth);
        }
        return result;
    }

    result.width = clampEvenDimension(requestedWidth, kMinWidth, kMaxWidth);
    const int derivedHeight = deriveAspectDimension(result.width, baseWidth, baseHeight);
    if (derivedHeight > kMaxHeight) {
        result.height = kMaxHeight;
        result.width = clampEvenDimension(
            deriveAspectDimension(result.height, baseHeight, baseWidth),
            kMinWidth,
            kMaxWidth);
    } else if (derivedHeight < kMinHeight) {
        result.height = kMinHeight;
        result.width = clampEvenDimension(
            deriveAspectDimension(result.height, baseHeight, baseWidth),
            kMinWidth,
            kMaxWidth);
    } else {
        result.height = clampEvenDimension(derivedHeight, kMinHeight, kMaxHeight);
    }
    return result;
}

CompletedResolution completeVdoScaleResolutionRequest(int requestedWidth,
                                                      int requestedHeight,
                                                      bool cover,
                                                      int nativeWidth,
                                                      int nativeHeight) {
    const int baseWidth = nativeWidth > 0 ? nativeWidth : 16;
    const int baseHeight = nativeHeight > 0 ? nativeHeight : 9;
    const bool widthRequested = requestedWidth > 0;
    const bool heightRequested = requestedHeight > 0;
    if (!widthRequested && !heightRequested) {
        return {};
    }

    double scale = 1.0;
    if (!widthRequested) {
        scale = static_cast<double>(requestedHeight) / static_cast<double>(baseHeight);
    } else if (!heightRequested) {
        scale = static_cast<double>(requestedWidth) / static_cast<double>(baseWidth);
    } else {
        const double widthScale = static_cast<double>(requestedWidth) / static_cast<double>(baseWidth);
        const double heightScale = static_cast<double>(requestedHeight) / static_cast<double>(baseHeight);
        scale = cover ? std::max(widthScale, heightScale) : std::min(widthScale, heightScale);
    }
    if (!(scale > 0.0)) {
        return {};
    }
    scale = std::min(scale, 1.0);

    const int scaledWidth = std::max(2, static_cast<int>(std::lround(static_cast<double>(baseWidth) * scale)) & ~1);
    const int scaledHeight = std::max(2, static_cast<int>(std::lround(static_cast<double>(baseHeight) * scale)) & ~1);
    return completeResolutionRequest(scaledWidth, scaledHeight, baseWidth, baseHeight);
}

bool buildAspectFitAlphaPlane(const video::CapturedFrame &frame,
                              int dstW,
                              int dstH,
                              std::vector<uint8_t> &out) {
    if (frame.format != video::CapturedFrame::Format::BGRA ||
        frame.width <= 0 ||
        frame.height <= 0 ||
        frame.stride < frame.width * 4 ||
        dstW <= 0 ||
        dstH <= 0 ||
        frame.data.size() < static_cast<size_t>(frame.stride) * static_cast<size_t>(frame.height)) {
        return false;
    }

    const size_t outputSize = static_cast<size_t>(dstW) * static_cast<size_t>(dstH);
    const video::AspectFitRect fit = video::computeAspectFitRect(frame.width, frame.height, dstW, dstH);
    if (fit.width <= 0 || fit.height <= 0) {
        return false;
    }

    const uint8_t *src = frame.data.data();
    if (fit.x == 0 && fit.y == 0 &&
        fit.width == dstW && fit.height == dstH &&
        frame.width == dstW && frame.height == dstH) {
        out.resize(outputSize);
        for (int y = 0; y < dstH; ++y) {
            const size_t srcRow = static_cast<size_t>(y) * static_cast<size_t>(frame.stride);
            const size_t dstRow = static_cast<size_t>(y) * static_cast<size_t>(dstW);
            for (int x = 0; x < dstW; ++x) {
                out[dstRow + static_cast<size_t>(x)] =
                    src[srcRow + static_cast<size_t>(x) * 4 + 3];
            }
        }
        return true;
    }

    out.assign(outputSize, 0);
    for (int y = 0; y < fit.height; ++y) {
        const int srcY = (y * frame.height) / fit.height;
        const size_t srcRow = static_cast<size_t>(srcY) * static_cast<size_t>(frame.stride);
        const size_t dstRow = static_cast<size_t>(fit.y + y) * static_cast<size_t>(dstW) +
                              static_cast<size_t>(fit.x);
        for (int x = 0; x < fit.width; ++x) {
            const int srcX = (x * frame.width) / fit.width;
            out[dstRow + static_cast<size_t>(x)] =
                src[srcRow + static_cast<size_t>(srcX) * 4 + 3];
        }
    }
    return true;
}

bool convertNv12ToBgra(const uint8_t *nv12,
                       size_t nv12Bytes,
                       int width,
                       int height,
                       std::vector<uint8_t> &bgraOut) {
    if (!nv12 || width <= 0 || height <= 0 || (width & 1) != 0 || (height & 1) != 0) {
        return false;
    }
    const size_t yPlaneBytes = static_cast<size_t>(width) * static_cast<size_t>(height);
    const size_t expectedBytes = yPlaneBytes + yPlaneBytes / 2u;
    if (nv12Bytes < expectedBytes) {
        return false;
    }
    bgraOut.resize(yPlaneBytes * 4u);
    const uint8_t *uvPlane = nv12 + yPlaneBytes;
    for (int y = 0; y < height; ++y) {
        const uint8_t *yRow = nv12 + static_cast<size_t>(y) * static_cast<size_t>(width);
        const uint8_t *uvRow = uvPlane + static_cast<size_t>(y / 2) * static_cast<size_t>(width);
        uint8_t *dstRow = bgraOut.data() + static_cast<size_t>(y) * static_cast<size_t>(width) * 4u;
        for (int x = 0; x < width; ++x) {
            const int c = static_cast<int>(yRow[x]) - 16;
            const int uvIdx = (x & ~1);
            const int d = static_cast<int>(uvRow[uvIdx]) - 128;
            const int e = static_cast<int>(uvRow[uvIdx + 1]) - 128;
            const int r = (298 * c + 409 * e + 128) >> 8;
            const int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            const int b = (298 * c + 516 * d + 128) >> 8;
            uint8_t *px = dstRow + static_cast<size_t>(x) * 4u;
            px[0] = static_cast<uint8_t>(std::clamp(b, 0, 255));
            px[1] = static_cast<uint8_t>(std::clamp(g, 0, 255));
            px[2] = static_cast<uint8_t>(std::clamp(r, 0, 255));
            px[3] = 255;
        }
    }
    return true;
}

bool compositeAlphaBackground(video::CapturedFrame &frame,
                              const video::EncoderConfig &config) {
    // Packing carries alpha as pixels in the frame itself, and the receiver
    // recovers it from the packed mask. Compositing here would flatten every
    // pixel to opaque and the mask with it, so packing must win over a
    // background mode no matter how the config was built - not only when it
    // came from the UI, which clamps the mode itself. This guard also covers a
    // future CLI flag or any other programmatic config.
    if (config.alphaBackgroundMode == video::AlphaBackgroundMode::None ||
        config.alphaPacking != video::AlphaPacking::None ||
        config.enableAlpha ||
        frame.format != video::CapturedFrame::Format::BGRA ||
        frame.width <= 0 ||
        frame.height <= 0 ||
        frame.stride < frame.width * 4 ||
        frame.data.size() < static_cast<size_t>(frame.stride) * static_cast<size_t>(frame.height)) {
        return false;
    }

    const int bgR = std::clamp<int>(config.alphaBackgroundRed, 0, 255);
    const int bgG = std::clamp<int>(config.alphaBackgroundGreen, 0, 255);
    const int bgB = std::clamp<int>(config.alphaBackgroundBlue, 0, 255);

    for (int y = 0; y < frame.height; ++y) {
        uint8_t *row = frame.data.data() + static_cast<size_t>(y) * static_cast<size_t>(frame.stride);
        for (int x = 0; x < frame.width; ++x) {
            uint8_t *pixel = row + static_cast<size_t>(x) * 4;
            const int a = pixel[3];
            if (a <= 0) {
                pixel[0] = static_cast<uint8_t>(bgB);
                pixel[1] = static_cast<uint8_t>(bgG);
                pixel[2] = static_cast<uint8_t>(bgR);
            } else if (a < 255) {
                const int invA = 255 - a;
                pixel[0] = static_cast<uint8_t>((static_cast<int>(pixel[0]) * a + bgB * invA + 127) / 255);
                pixel[1] = static_cast<uint8_t>((static_cast<int>(pixel[1]) * a + bgG * invA + 127) / 255);
                pixel[2] = static_cast<uint8_t>((static_cast<int>(pixel[2]) * a + bgR * invA + 127) / 255);
            }
            pixel[3] = 255;
        }
    }
    return true;
}

std::string redactPasswordQueryValue(std::string url) {
    constexpr const char *kPasswordParam = "password=";
    constexpr size_t kPasswordParamLength = 9;

    size_t searchFrom = 0;
    while (true) {
        const size_t paramPos = url.find(kPasswordParam, searchFrom);
        if (paramPos == std::string::npos) {
            break;
        }

        const size_t valueStart = paramPos + kPasswordParamLength;
        const size_t valueEnd = url.find('&', valueStart);
        const std::string value = url.substr(
            valueStart,
            valueEnd == std::string::npos ? std::string::npos : valueEnd - valueStart);
        if (value != "false" && value != "0" && value != "off") {
            url.replace(
                valueStart,
                valueEnd == std::string::npos ? std::string::npos : valueEnd - valueStart,
                "<redacted>");
        }

        if (valueEnd == std::string::npos) {
            break;
        }
        searchFrom = valueEnd + 1;
    }
    return url;
}

const char *videoCodecName(video::VideoCodec codec) {
    switch (codec) {
        case video::VideoCodec::H264:
            return "H.264";
        case video::VideoCodec::H265:
            return "H.265";
        case video::VideoCodec::VP8:
            return "VP8";
        case video::VideoCodec::VP9:
            return "VP9";
        case video::VideoCodec::AV1:
            return "AV1";
        default:
            return "Unknown";
    }
}

// The lowercase codec token the packed-sbs-v1 alpha_meta carries (spec §5.1: "h264"). The display
// name above is for logs and UI; the wire value is never a display string.
const char *videoCodecWireName(video::VideoCodec codec) {
    switch (codec) {
        case video::VideoCodec::H264:
            return "h264";
        case video::VideoCodec::H265:
            return "hevc";
        case video::VideoCodec::VP8:
            return "vp8";
        case video::VideoCodec::VP9:
            return "vp9";
        case video::VideoCodec::AV1:
            return "av1";
        default:
            return "unknown";
    }
}

const char *alphaBackgroundModeName(video::AlphaBackgroundMode mode) {
    switch (mode) {
        case video::AlphaBackgroundMode::Chroma:
            return "chroma";
        case video::AlphaBackgroundMode::Opaque:
            return "opaque";
        case video::AlphaBackgroundMode::None:
        default:
            return "none";
    }
}

const char *alphaPackingName(video::AlphaPacking packing) {
    switch (packing) {
        case video::AlphaPacking::SideBySideHorizontal:
            return "side-by-side-horizontal";
        case video::AlphaPacking::None:
        default:
            return "none";
    }
}

// Names the geometry the selected encoder cannot encode.
//
// Two things matter to whoever reads it: the width that was actually asked for
// (the packed one, not the base width in the config) and which encoder refused
// it. Without both, the operator is left with the encoder's own generic
// "No capable devices found".
std::string packedGeometryErrorText(const video::EncoderConfig &config) {
    // Both axes and every backend, because a software H.264 encoder shares the same level ceiling:
    // falling back to it for an oversized packed frame only hides the failure. The packed WIDTH is
    // the doubled one the primary encoder is handed; the height is the display height.
    return video::packedGeometryWarning(packedFrameWidth(config, config.width),
                                        packedFrameHeight(config, config.height),
                                        config.codec, config.preferredHardware);
}

const char *connectionStateName(webrtc::ConnectionState state) {
    switch (state) {
        case webrtc::ConnectionState::Disconnected:
            return "disconnected";
        case webrtc::ConnectionState::Connecting:
            return "connecting";
        case webrtc::ConnectionState::Connected:
            return "connected";
        case webrtc::ConnectionState::Failed:
            return "failed";
        case webrtc::ConnectionState::Closed:
            return "closed";
        default:
            return "unknown";
    }
}

GenerationTaggedPeerOperationExecutor::Criticality connectionStateCriticality(
    webrtc::ConnectionState state) {
    using Criticality = GenerationTaggedPeerOperationExecutor::Criticality;
    switch (state) {
        case webrtc::ConnectionState::Disconnected:
        case webrtc::ConnectionState::Failed:
        case webrtc::ConnectionState::Closed:
            // These states drive retention, transport retirement, and recovery.
            return Criticality::Convergent;
        case webrtc::ConnectionState::Connecting:
        case webrtc::ConnectionState::Connected:
        default:
            return Criticality::State;
    }
}

const char *audioSourceModeName(AudioSourceMode mode) {
    switch (mode) {
        case AudioSourceMode::SelectedWindow:
            return "selected-window";
        case AudioSourceMode::DefaultOutput:
            return "default-output";
        case AudioSourceMode::CommunicationsOutput:
            return "communications-output";
        case AudioSourceMode::DefaultMicrophone:
            return "default-microphone";
        case AudioSourceMode::None:
        default:
            return "none";
    }
}

const char *videoSourceModeName(VideoSourceMode mode) {
    switch (mode) {
        case VideoSourceMode::Camera:
            return "camera";
        case VideoSourceMode::Spout:
            return "spout";
        case VideoSourceMode::Window:
        default:
            return "window";
    }
}

nlohmann::json integerRange(int minValue, int maxValue, int step = 0) {
    nlohmann::json range = {
        {"min", minValue},
        {"max", maxValue}
    };
    if (step > 0) {
        range["step"] = step;
    }
    return range;
}

std::string publisherVersionTag() {
    return std::string("game-capture-native-qt/") + APP_VERSION;
}

webrtc::PeerConfig::VideoCodec toPeerVideoCodec(video::VideoCodec codec) {
    switch (codec) {
        case video::VideoCodec::H265:
            return webrtc::PeerConfig::VideoCodec::H265;
        case video::VideoCodec::AV1:
            return webrtc::PeerConfig::VideoCodec::AV1;
        case video::VideoCodec::VP9:
            return webrtc::PeerConfig::VideoCodec::VP9;
        case video::VideoCodec::H264:
        case video::VideoCodec::VP8:
        default:
            return webrtc::PeerConfig::VideoCodec::H264;
    }
}

// The pacer's rate for one encoder configuration, in kbps. sendPacingKbps() owns
// the headroom, the floor and the only kbps-to-bytes conversion, so this passes
// the configured rates straight through and adds no unit of its own.
int sendPacingKbpsForEncoderConfig(const video::EncoderConfig &encoderConfig) {
    return webrtc::sendPacingKbps(encoderConfig.maxBitrate, encoderConfig.bitrate);
}

}  // namespace

ProcessMediaRuntime::ProcessMediaRuntime()
{
    // COM first: Media Foundation refuses to start in an apartment it was not told to live in, and a
    // caller that already chose one (RPC_E_CHANGED_MODE) is not an error - the apartment exists either
    // way, which is all the media stack needs.
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // FULL, not LITE: the encoder and the D3D11-aware decoders use the work queues and the transform
    // loader that LITE withholds, and starting it once for the process means every member below can
    // rely on it without unbalanced refcount increments across multiple VersusApp constructions.
    static const HRESULT mfStarted = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    (void)mfStarted;
}

VersusApp::VersusApp(std::size_t peerOperationMaxQueued)
    : peerOperationExecutor_(peerOperationMaxQueued) {}
VersusApp::~VersusApp() { shutdown(); }

bool VersusApp::initialize() {
    if (!peerOperationExecutor_.start()) {
        return false;
    }
    if (!startDuplicateOfferRecheckScheduler()) {
        peerOperationExecutor_.stop();
        return false;
    }
    setupCallbacks();
    return true;
}

void VersusApp::shutdown() {
    stopDuplicateOfferRecheckScheduler();
    stopLive();
    stopCapture();
    waitForPendingPeerShutdowns();
    if (pacerScheduler_) {
        pacerScheduler_->stop();
    }
    peerOperationExecutor_.stop();
}

std::vector<versus::video::WindowInfo> VersusApp::listWindows() {
    return windowCapture_.getWindows();
}

std::vector<versus::video::WindowInfo> VersusApp::listSpoutSenders() {
    return spoutCapture_.getSenders();
}

std::vector<versus::video::WindowInfo> VersusApp::listCameras() {
    return cameraCapture_.getCameras();
}

std::vector<versus::audio::AudioDeviceInfo> VersusApp::listAudioInputDevices() {
    return audioCapture_.GetInputDevices();
}

std::string VersusApp::lastCaptureError() const {
    {
        std::lock_guard<std::mutex> lock(captureErrorMutex_);
        if (!lastCaptureError_.empty()) {
            return lastCaptureError_;
        }
    }
    if (lifecycleStateSnapshot().videoSourceMode == VideoSourceMode::Camera) {
        return cameraCapture_.lastError();
    }
    return {};
}

bool VersusApp::startCapture(const std::string &windowId) {
    return startCapture(lifecycleStateSnapshot().videoSourceMode, windowId);
}

bool VersusApp::startCapture(VideoSourceMode mode, const std::string &sourceId) {
    // A previous startup can fail after one of the capture backends has
    // already opened but before capturing_ becomes true. Always begin from a
    // fully stopped state, then arm a rollback for every early return below.
    stopCapture();
    {
        std::lock_guard<std::mutex> lock(captureErrorMutex_);
        lastCaptureError_.clear();
    }
    struct StartupRollback {
        VersusApp *app = nullptr;
        bool armed = true;
        ~StartupRollback() {
            if (armed && app) {
                app->stopCapture();
            }
        }
    } startupRollback{this};

    audioPts100ns_.store(0);
    {
        std::lock_guard<std::mutex> encodeLock(audioEncodeMutex_);
        audioPtsFraction_.reset();
    }
    audioLevelRms_.store(0.0f);
    audioPeak_.store(0.0f);
    primaryAudioLevelRms_.store(0.0f, std::memory_order_relaxed);
    primaryAudioPeak_.store(0.0f, std::memory_order_relaxed);
    additionalAudioLevelRms_.store(0.0f, std::memory_order_relaxed);
    additionalAudioPeak_.store(0.0f, std::memory_order_relaxed);
    lastPrimaryAudioChunkMs_.store(0, std::memory_order_relaxed);
    lastAdditionalAudioChunkMs_.store(0, std::memory_order_relaxed);
    lastMixedAudioChunkMs_.store(0, std::memory_order_relaxed);
    videoBytesSent_.store(0, std::memory_order_relaxed);
    audioBytesSent_.store(0, std::memory_order_relaxed);
    videoFramesCaptured_.store(0, std::memory_order_relaxed);
    videoFramesSent_.store(0, std::memory_order_relaxed);
    videoFramesDropped_.store(0, std::memory_order_relaxed);
    videoFramesDroppedExpiredSlot_.store(0, std::memory_order_relaxed);
    primaryFramesDeliveredToPeers_.store(0, std::memory_order_relaxed);
    audioPacketsSent_.store(0, std::memory_order_relaxed);
    videoEncodeFailures_.store(0, std::memory_order_relaxed);
    videoEncodeTimeouts_.store(0, std::memory_order_relaxed);
    videoEncodeHardFailures_.store(0, std::memory_order_relaxed);
    videoSendFailures_.store(0, std::memory_order_relaxed);
    for (auto &counter : peerVideoSendFailures_) {
        counter.store(0, std::memory_order_relaxed);
    }
    alphaPacketsSent_.store(0, std::memory_order_relaxed);
    alphaEncodeFailures_.store(0, std::memory_order_relaxed);
    alphaEncodeTimeouts_.store(0, std::memory_order_relaxed);
    alphaFramesQueued_.store(0, std::memory_order_relaxed);
    alphaFramesDropped_.store(0, std::memory_order_relaxed);
    alphaSendFailures_.store(0, std::memory_order_relaxed);
    alphaContractRecovery_.reset();
    lastAlphaContractDiagnosticMs_.store(0, std::memory_order_relaxed);
    audioSendFailures_.store(0, std::memory_order_relaxed);
    const int64_t metricsStartMs = steadyNowMs();
    metricsStartMs_.store(metricsStartMs, std::memory_order_relaxed);
    resetMetricsWindow(metricsStartMs);
    lastSentWidth_.store(0, std::memory_order_relaxed);
    lastSentHeight_.store(0, std::memory_order_relaxed);
    videoTrackActive_.store(false);
    pendingGlobalKeyframe_.store(false);
    captureBackendFailureNotified_.store(false, std::memory_order_relaxed);
    lastKeyframeSendMs_.store(0);
    {
        std::lock_guard<std::mutex> lock(videoSendMutex_);
        activeHqWidth_ = 0;
        activeHqHeight_ = 0;
        lastCaptureWidth_ = 0;
        lastCaptureHeight_ = 0;
        lastCaptureResizeMs_ = 0;
        lastHqReconfigureMs_ = 0;
        lastResizeKeyframeRequestMs_ = 0;
        hardwareEncodeSampleCount_ = 0;
        hardwareEncodeFailCount_ = 0;
        hardwareRecoveryAttemptCount_ = 0;
        hardwareAutoFallbackTriggered_ = false;
        softwareExternalEncodeFailCount_ = 0;
        softwareExternalFailWindowStartMs_ = 0;
        hqAspectLocked_ = false;
        // A new capture is a new sender, so its alpha convention has to be
        // detected again rather than inherited from the previous one.
        packedAlphaAssociation_.store(
            AlphaSourceAssociation::Undecided,
            std::memory_order_relaxed);
        packedGeometryLogged_.store(false, std::memory_order_relaxed);
        lqEncoderInitialized_.store(false, std::memory_order_relaxed);
        lastLqFrameSlot_ = std::numeric_limits<int64_t>::min();
        publishVideoStateSnapshotLocked();
    }
    {
        std::lock_guard<std::mutex> lock(latestVideoFrameMutex_);
        pendingVideoFrames_.clear();
        cachedVideoFrame_.reset();
    }
    const auto frameCallback = [this](video::CapturedFrame frame) {
        handleVideoFrame(std::move(frame));
    };
    windowCapture_.setFrameCallback(frameCallback);
    windowCapture_.setFrameAdmissionCallback([this]() {
        // Capture is rate-limited before readback and handleVideoFrame retains
        // at most two pending images. Keep fresh images even while encoding;
        // rejecting it based on output-thread phase lowers motion cadence.
        return !live_.load(std::memory_order_acquire) ||
            encodeThreadRunning_.load(std::memory_order_acquire);
    });
    spoutCapture_.setFrameCallback(frameCallback);
    cameraCapture_.setFrameCallback(frameCallback);
    {
        std::lock_guard<std::mutex> lock(lifecycleStateMutex_);
        selectedWindowId_ = sourceId;
        videoSourceMode_ = mode;
        activeVideoSourceMode_.store(mode, std::memory_order_release);
    }
    resetSourceHealth(mode, sourceId);
    uint32_t selectedWindowProcessId = 0;
    if (mode == VideoSourceMode::Window && !sourceId.empty()) {
        video::EncoderConfig captureConfig;
        {
            std::lock_guard<std::mutex> lock(videoSendMutex_);
            captureConfig = videoConfig_;
        }
        // Share the GPU packer's D3D11 device with WGC so opaque window frames
        // stay on the GPU (eliminating per-frame 8.3 MB staging readbacks and
        // page-fault churn). Skipped automatically inside WindowCapture when
        // preserveAlpha is enabled or compatibility PrintWindow capture is active.
        windowCapture_.setGpuPacker(
            gpuPacker_.available() ? &gpuPacker_ : nullptr,
            [this]() {
                const video::EncoderConfig cfg = videoStateSnapshot().config;
                return !video::usesVp9AlphaTrack(cfg) &&
                    cfg.alphaBackgroundMode == video::AlphaBackgroundMode::None;
            });
        if (!windowCapture_.startCapture(
                sourceId,
                captureConfig.width > 0 ? captureConfig.width : 1920,
                captureConfig.height > 0 ? captureConfig.height : 1080,
                captureConfig.frameRate > 0 ? captureConfig.frameRate : 60,
                captureConfig.enableAlpha ||
                    captureConfig.alphaBackgroundMode != video::AlphaBackgroundMode::None)) {
            std::lock_guard<std::mutex> errorLock(captureErrorMutex_);
            lastCaptureError_ = windowCapture_.lastError();
            return false;
        }
        if (windowCapture_.usingCompatibilityCapture()) {
            emitRuntimeEvent("Using compatibility window capture (up to 30 FPS). If the video is blank, try a different video renderer in the player.", false);
        }
        auto windows = windowCapture_.getWindows();
        for (const auto &info : windows) {
            if (info.id == sourceId) {
                selectedWindowProcessId = info.processId;
                break;
            }
        }
    } else if (mode == VideoSourceMode::Spout) {
        video::EncoderConfig captureConfig;
        {
            std::lock_guard<std::mutex> lock(videoSendMutex_);
            captureConfig = videoConfig_;
        }
        // Hand the receive this packer's device, so a Spout frame can stay on the
        // GPU. This must precede startCapture(), which opens the receiver's own
        // device. The predicate is asked once per frame on the capture thread and
        // keeps the texture route only while the frame is a packer input: that
        // route publishes no host bytes, and with packing off the bytes ARE the
        // payload. A separate VP9 alpha track is the other byte consumer of the
        // base frame, so it turns the route off too.
        spoutCapture_.setGpuPacker(
            gpuPacker_.available() ? &gpuPacker_ : nullptr,
            [this]() {
                const video::EncoderConfig config = videoStateSnapshot().config;
                return config.alphaPacking == video::AlphaPacking::SideBySideHorizontal &&
                    !video::usesVp9AlphaTrack(config);
            });
        if (!spoutCapture_.startCapture(
                sourceId,
                captureConfig.width,
                captureConfig.height,
                captureConfig.frameRate > 0 ? captureConfig.frameRate : 60)) {
            return false;
        }
    } else if (mode == VideoSourceMode::Camera) {
        video::EncoderConfig captureConfig;
        int cameraCaptureWidth = 0;
        int cameraCaptureHeight = 0;
        int cameraCaptureFps = 0;
        {
            std::lock_guard<std::mutex> lock(videoSendMutex_);
            captureConfig = videoConfig_;
            cameraCaptureWidth = cameraCaptureWidth_;
            cameraCaptureHeight = cameraCaptureHeight_;
            cameraCaptureFps = cameraCaptureFps_;
        }
        // Share the GPU packer's D3D11 device with Media Foundation camera
        // capture so NV12 webcam frames stay on the GPU (or upload via a single
        // reusable staging texture) with zero per-frame host allocations.
        cameraCapture_.setGpuPacker(
            gpuPacker_.available() ? &gpuPacker_ : nullptr,
            [this]() {
                const video::EncoderConfig cfg = videoStateSnapshot().config;
                return cfg.alphaPacking == video::AlphaPacking::None &&
                    !video::usesVp9AlphaTrack(cfg) &&
                    cfg.alphaBackgroundMode == video::AlphaBackgroundMode::None;
            });
        const int reqCamW = cameraCaptureWidth > 0
            ? cameraCaptureWidth
            : (captureConfig.width > 0 ? captureConfig.width : 1920);
        const int reqCamH = cameraCaptureHeight > 0
            ? cameraCaptureHeight
            : (captureConfig.height > 0 ? captureConfig.height : 1080);
        const int reqCamFps = cameraCaptureFps > 0
            ? cameraCaptureFps
            : (captureConfig.frameRate > 0 ? captureConfig.frameRate : 30);
        if (!cameraCapture_.startCapture(sourceId, reqCamW, reqCamH, reqCamFps)) {
            const std::string detail = cameraCapture_.lastError();
            spdlog::warn("[App] Camera capture failed: {}",
                         detail.empty() ? "unknown error" : detail);
            emitRuntimeEvent(
                detail.empty()
                    ? "Failed to open the selected camera."
                    : detail,
                false);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(videoSendMutex_);
            const int targetFps = videoConfig_.frameRate > 0
                ? videoConfig_.frameRate
                : defaults::VideoFps;
            const int camCap = activeCameraFpsCapLocked();
            if (camCap > 0 && camCap < targetFps) {
                spdlog::info(
                    "[App] Capping encoded FPS from {} to {} to match camera capture rate ({:.2f} fps)",
                    targetFps,
                    camCap,
                    cameraCapture_.activeFps());
                videoConfig_.frameRate = camCap;
                videoConfig_.gopSize = camCap;
                publishVideoStateSnapshotLocked();
            }
        }
    } else {
        return false;
    }
    startAudioCapture(selectedWindowProcessId);

    video::EncoderConfig config;
    {
        std::lock_guard<std::mutex> lock(videoSendMutex_);
        if (mode != VideoSourceMode::Spout &&
            videoConfig_.alphaPacking != video::AlphaPacking::None) {
            spdlog::info("[App] Disabling side-by-side alpha packing for non-Spout source");
            videoConfig_.alphaPacking = video::AlphaPacking::None;
            publishVideoStateSnapshotLocked();
        }
        config = videoConfig_;
    }
    if (config.width == 0 || config.height == 0) {
        config.width = defaults::VideoWidth;
        config.height = defaults::VideoHeight;
        config.frameRate = defaults::VideoFps;
        config.bitrate = defaults::VideoBitrateKbps;
        config.minBitrate = config.bitrate / 2;
        config.maxBitrate = config.bitrate;
        config.gopSize = config.frameRate;
    }
    const video::EncoderConfig requestedConfig = config;
    const bool alphaRequested = usesVp9AlphaTrack(requestedConfig);
    video::EncoderConfig primaryConfig = primaryEncoderConfigForActiveSource(config);
    std::string activeEncoderName;
    bool alphaEncoderOk = false;
    {
        std::lock_guard<std::mutex> lock(videoSendMutex_);
        // Packing doubles the width the primary encoder is handed, so the
        // geometry has to be checked against the encoder that will receive it.
        // A strict hardware selection has no software fallback, which makes a
        // width past that encoder's limit a hard startup failure - and naming
        // the geometry here is the only way to say which width and which
        // encoder, because the encoder's own refusal ("No capable devices
        // found") says neither.
        if (!packedGeometryFitsEncoder(packedFrameWidth(config, config.width),
                                       packedFrameHeight(config, config.height),
                                       config.codec)) {
            const std::string geometryError = packedGeometryErrorText(config);
            if (config.explicitEncoderSelection) {
                {
                    std::lock_guard<std::mutex> errorLock(captureErrorMutex_);
                    lastCaptureError_ = geometryError;
                }
                spdlog::error("[App] {}", geometryError);
                emitRuntimeEvent(geometryError, true);
                windowCapture_.stopCapture();
                spoutCapture_.stopCapture();
                cameraCapture_.stopCapture();
                return false;
            }
            // Auto is vendor-neutral: it tries other hardware then software, so a
            // width the preferred hardware cannot take is a downgrade, not a refusal.
            // Surface it because the cascade ends at software H.264, unlikely to hold
            // real time at this width. F105: this checks the REQUESTED size before
            // capture geometry exists and can only be too strict (output is clamped to
            // the capture), so it names its basis and the capture-time check
            // re-evaluates.
            spdlog::warn("[App] {} (checked against the requested size; if the capture is smaller the "
                         "output is scaled down to it and this limit may not apply)",
                         geometryError);
            emitRuntimeEvent(
                geometryError + " Auto encoder selection will continue and fall back to software H.264, "
                "which may not hold real time at this width.",
                false);
        }
        // The encoder's ingest counters render on this object's [PipelineDiag]
        // line, so the measured bytes the encoder is handed appear beside the
        // wire geometry's prediction in the same 5s window.
        videoEncoder_.setPipelineDiag(&pipelineDiag_);
        // Adopt the GPU packer's device: a DXGI surface buffer is only usable by
        // the device its manager holds. Given once; the encoder keeps it across its
        // re-initialisations, and external/software routes ignore it. This also
        // enables D3D11 multithread protection (a lock on every immediate-context
        // call), paid once at startup even on runs that never hand off. Asking the
        // config first would leave the hand-off unavailable after a runtime switch to
        // H.264, a worse trade.
        videoEncoder_.adoptD3D11Device(gpuPacker_.available() ? gpuPacker_.device() : nullptr);
        if (!videoEncoder_.initialize(primaryConfig)) {
            const std::string requestedEncoder = videoEncoder_.requestedEncoderMode();
            const bool explicitAmfFailure =
                config.explicitEncoderSelection &&
                config.preferredHardware == video::HardwareEncoder::AMF;
            const std::string encoderError = explicitAmfFailure
                ? "AMD AMF was requested but the FFmpeg AMF encoder could not start. Check that the configured FFmpeg includes AMF and that the AMD driver supports this codec, or select Auto."
                : ("Requested " + requestedEncoder + " encoder could not start with " +
                   videoCodecName(config.codec) + ". No different encoder category was selected.");
            {
                std::lock_guard<std::mutex> errorLock(captureErrorMutex_);
                lastCaptureError_ = encoderError;
            }
            spdlog::error("[App] {}", encoderError);
            if (alphaRequested) {
                spdlog::error("[App] Primary encoder failed to initialize for explicit VP9 alpha workflow");
                emitRuntimeEvent(
                    "Primary encoder failed to initialize for VP9 alpha workflow. Use bundled FFmpeg/libvpx, lower FPS/resolution, or use chroma background mode.",
                    true);
                windowCapture_.stopCapture();
                spoutCapture_.stopCapture();
                cameraCapture_.stopCapture();
                return false;
            }
            if (config.codec == video::VideoCodec::H264 || config.explicitEncoderSelection) {
                if (explicitAmfFailure) {
                    emitRuntimeEvent(encoderError, true);
                }
                windowCapture_.stopCapture();
                spoutCapture_.stopCapture();
                cameraCapture_.stopCapture();
                return false;
            }

            const video::VideoCodec selectedCodec = config.codec;
            spdlog::warn("[App] Selected {} encoder failed to initialize; trying H.264 fallback",
                         videoCodecName(selectedCodec));

            video::EncoderConfig fallbackConfig = config;
            fallbackConfig.codec = video::VideoCodec::H264;
            fallbackConfig.enableAlpha = false;
            fallbackConfig.forceFfmpegNvenc = false;

            videoEncoder_.shutdown();
            // The fallback switches codec, not geometry: it still hands the
            // primary encoder a config derived through the packing seam, so the
            // encoder width matches the doubled width the rest of the pipeline
            // expects in packed mode. `fallbackConfig` itself stays BASE and is
            // what gets stored back into videoConfig_.
            if (!videoEncoder_.initialize(primaryEncoderConfigForActiveSource(fallbackConfig))) {
                spdlog::error("[App] H.264 fallback encoder failed to initialize after {} startup failure",
                              videoCodecName(selectedCodec));
                windowCapture_.stopCapture();
                spoutCapture_.stopCapture();
                cameraCapture_.stopCapture();
                return false;
            }

            config = fallbackConfig;
            videoConfig_ = fallbackConfig;
            updateRoomQualityDecisionForCodecLocked();
            emitRuntimeEvent(
                std::string("Selected ") + videoCodecName(selectedCodec) +
                    " encoder failed to initialize; switched to H.264 fallback.",
                false);
        }
        // BASE dimensions, deliberately: `config` (not primaryConfig) is the only
        // config in scope that reflects the effective pre-pack geometry, whether
        // or not the H.264 fallback above replaced it. primaryConfig carries the
        // doubled packed width and must never reach this assignment.
        activeHqWidth_ = std::max(2, config.width & ~1);
        activeHqHeight_ = std::max(2, config.height & ~1);
        hqAspectLocked_ = false;
        activeEncoderName = videoEncoder_.activeEncoderName();

        // VP9 alpha: initialize a separate encoder instance for the alpha (gray) track.
        {
            std::lock_guard<std::mutex> alphaLock(alphaEncoderMutex_);
            videoEncoderAlpha_.shutdown();
            if (alphaRequested) {
                alphaEncoderOk = videoEncoderAlpha_.initialize(alphaVideoEncoderConfig(config));
            }
        }
        if (alphaRequested && !alphaEncoderOk) {
            config.enableAlpha = false;
            videoConfig_.enableAlpha = false;
            updateRoomQualityDecisionForCodecLocked();
        }
        clearAlphaEncodeQueues();
        publishVideoStateSnapshotLocked();
    }
    syncRoomQualityDecision();
    if (activeEncoderName.empty()) {
        windowCapture_.stopCapture();
        spoutCapture_.stopCapture();
        cameraCapture_.stopCapture();
        return false;
    }
    const VideoStateSnapshot activeVideoState = videoStateSnapshot();
    spdlog::info(
        "[App] Video encoder selected requested={} active='{}' category={} fallbackReason='{}'",
        activeVideoState.requestedEncoderMode,
        activeEncoderName,
        activeVideoState.encoderCategory,
        activeVideoState.encoderFallbackReason.empty()
            ? "none"
            : activeVideoState.encoderFallbackReason);

    if (alphaRequested) {
        if (!alphaEncoderOk) {
            spdlog::warn("[App] VP9 alpha encoder init failed; streaming without alpha channel");
            emitRuntimeEvent(
                "VP9 alpha track encoder failed to initialize. Transparency is not being sent; use bundled FFmpeg/libvpx, lower FPS/resolution, or use chroma background mode.",
                false);
        } else {
            const auto [alphaWidth, alphaHeight] = alphaTrackDimensions(
                requestedConfig, requestedConfig.width, requestedConfig.height);
            spdlog::info("[App] VP9 alpha encoder active: {} kbps {}x{}",
                         std::max(500, requestedConfig.bitrate / 4),
                         alphaWidth,
                         alphaHeight);
        }
    }

    {
        std::lock_guard<std::mutex> encodeLock(audioEncodeMutex_);
        audio::AudioEncoderConfig audioConfig;
        audioConfig.bitrate = configuredAudioBitrateKbps_.load(std::memory_order_relaxed);
        audioConfig.outputChannels = audioOutputChannels_.load(std::memory_order_relaxed);
        audioConfig.channels = audioConfig.outputChannels == 6 ? 6 : 2;
        // Keep both RED copies below the MTU even at the highest Opus bitrate.
        audioConfig.packetDurationMs = audioRed_.load(std::memory_order_relaxed) ? 5 : 10;
        pcmEncoder_.reset(audioConfig.outputChannels == 1 ? 1 : 2);
        if (!opusEncoder_.initialize(audioConfig)) {
            spdlog::error("[App] Failed to initialize audio encoder");
            return false;
        }
        if (audioConfig.channels == 6) {
            auto fallbackConfig = audioConfig;
            fallbackConfig.channels = fallbackConfig.outputChannels = 2;
            // The fallback exists only for receivers that cannot take multiopus.
            // Giving it the full six-channel budget would double the uplink for
            // every 6ch stream; it gets a smaller share instead.
            fallbackConfig.bitrate = stereoFallbackBitrateKbps(audioConfig.bitrate);
            if (!stereoFallbackEncoder_.initialize(fallbackConfig)) {
                opusEncoder_.shutdown();
                return false;
            }
        }
        audioEncoderBitrateKbps_.store(audioConfig.bitrate, std::memory_order_relaxed);
        capturing_ = true;
    }
    startEncodeThread();
    startVideoMaintenanceThread();
    startupRollback.armed = false;
    return true;
}

void VersusApp::stopCapture() {
    spdlog::info("[App] stopCapture: stopping capture and encoders");
    stopVideoMaintenanceThread();
    stopEncodeThread();
    windowCapture_.stopCapture();
    spoutCapture_.stopCapture();
    cameraCapture_.stopCapture();
    {
        std::lock_guard<std::mutex> lock(videoSendMutex_);
        videoEncoder_.shutdown();
        {
            std::lock_guard<std::mutex> alphaLock(alphaEncoderMutex_);
            videoEncoderAlpha_.shutdown();
        }
        clearAlphaEncodeQueues();
        shutdownLqEncoderLocked();
        handedSourceTexture_.reset();
        activeHqWidth_ = 0;
        activeHqHeight_ = 0;
        lastCaptureWidth_ = 0;
        lastCaptureHeight_ = 0;
        lastCaptureResizeMs_ = 0;
        lastHqReconfigureMs_ = 0;
        lastResizeKeyframeRequestMs_ = 0;
        hardwareEncodeSampleCount_ = 0;
        hardwareEncodeFailCount_ = 0;
        hardwareRecoveryAttemptCount_ = 0;
        hardwareAutoFallbackTriggered_ = false;
        softwareExternalEncodeFailCount_ = 0;
        softwareExternalFailWindowStartMs_ = 0;
        hqAspectLocked_ = false;
        publishVideoStateSnapshotLocked();
    }
    audioCapture_.StopCapture();
    microphoneAudioCapture_.StopCapture();
    primaryAudioResampler_ = {};
    additionalAudioResampler_ = {};
    {
        std::lock_guard<std::mutex> lock(additionalAudioMutex_);
        additionalAudioBuffer_.clear();
        additionalAudioSampleRate_ = 0;
        additionalAudioChannels_ = 0;
    }
    {
        std::lock_guard<std::mutex> encodeLock(audioEncodeMutex_);
        opusEncoder_.shutdown();
        stereoFallbackEncoder_.shutdown();
        capturing_ = false;
        audioEncoderBitrateKbps_.store(
            configuredAudioBitrateKbps_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    audioLevelRms_.store(0.0f, std::memory_order_relaxed);
    audioPeak_.store(0.0f, std::memory_order_relaxed);
    primaryAudioLevelRms_.store(0.0f, std::memory_order_relaxed);
    primaryAudioPeak_.store(0.0f, std::memory_order_relaxed);
    additionalAudioLevelRms_.store(0.0f, std::memory_order_relaxed);
    additionalAudioPeak_.store(0.0f, std::memory_order_relaxed);
    lastPrimaryAudioChunkMs_.store(0, std::memory_order_relaxed);
    lastAdditionalAudioChunkMs_.store(0, std::memory_order_relaxed);
    lastMixedAudioChunkMs_.store(0, std::memory_order_relaxed);
    videoTrackActive_.store(false);
    pendingGlobalKeyframe_.store(false);
    captureBackendFailureNotified_.store(false, std::memory_order_relaxed);
    lastKeyframeSendMs_.store(0);
    resetMetricsWindow(steadyNowMs());
    capturing_ = false;
    {
        std::lock_guard<std::mutex> lock(latestVideoFrameMutex_);
        pendingVideoFrames_.clear();
        cachedVideoFrame_.reset();
    }
    spdlog::info("[App] stopCapture: complete");
}

void VersusApp::setSelectedWindow(const std::string &windowId) {
    std::lock_guard<std::mutex> lock(lifecycleStateMutex_);
    selectedWindowId_ = windowId;
}

void VersusApp::setVideoSourceMode(VideoSourceMode mode) {
    std::lock_guard<std::mutex> lock(lifecycleStateMutex_);
    videoSourceMode_ = mode;
}

void VersusApp::setCameraCaptureConfig(int width, int height, int fps) {
    std::lock_guard<std::mutex> lock(videoSendMutex_);
    cameraCaptureWidth_ = std::max(0, width);
    cameraCaptureHeight_ = std::max(0, height);
    cameraCaptureFps_ = std::max(0, fps);
}

int VersusApp::activeCameraFpsCapLocked() const {
    const double negotiated = cameraCapture_.activeFps();
    if (cameraCaptureFps_ <= 0 && negotiated < 5.0) {
        return 0;
    }
    return video::effectiveCameraEncodeFps(0, cameraCaptureFps_, negotiated);
}

void VersusApp::setVideoConfig(const versus::video::EncoderConfig &config) {
    bool enteredCodecUnavailable = false;
    video::VideoCodec committedCodec = config.codec;
    uint64_t committedGeneration = 0;
    {
        std::lock_guard<std::mutex> lock(videoSendMutex_);
        if (videoConfig_.alphaPacking != config.alphaPacking) {
            // The cached alpha convention belongs to one packed stream. A changed
            // packing mode is a different stream, so classify the sender again
            // instead of carrying a verdict across it.
            packedAlphaAssociation_.store(
                AlphaSourceAssociation::Undecided,
                std::memory_order_relaxed);
            // The packed geometry belongs to one packed stream too: a later
            // stream states its own dimensions rather than inheriting the
            // silence of the first.
            packedGeometryLogged_.store(false, std::memory_order_relaxed);
        }
        videoConfig_ = config;
        if (config.bitrate > 0) {
            configuredVideoBitrateKbps_.store(config.bitrate, std::memory_order_relaxed);
        }
        if (!capturing_) {
            activeHqWidth_ = std::max(2, videoConfig_.width & ~1);
            activeHqHeight_ = std::max(2, videoConfig_.height & ~1);
            hqAspectLocked_ = false;
        }
        updateRoomQualityDecisionForCodecLocked(
            &enteredCodecUnavailable,
            &committedGeneration);
        committedCodec = videoConfig_.codec;
        publishVideoStateSnapshotLocked();
    }
    emitRoomQualityCodecUnavailable({
        enteredCodecUnavailable,
        committedCodec,
        committedGeneration});
    // The pacer's budget is derived from the bitrate that was just committed, so
    // it has to be re-pushed: a rate left below the encoder's output would let the
    // queue outgrow its latency bound and release the excess unpaced while the
    // metrics still reported pacing. A no-op while pacing is off. videoSendMutex_
    // is released above, because the walk takes the peer map lock and then each
    // peer's clientOperationMutex.
    reapplySendPacingRate();
}

void VersusApp::setAudioSourceMode(AudioSourceMode mode) {
    std::lock_guard<std::mutex> lock(lifecycleStateMutex_);
    audioSourceMode_ = mode;
}

void VersusApp::setIncludeMicrophone(bool enabled) {
    std::lock_guard<std::mutex> lock(lifecycleStateMutex_);
    includeMicrophone_ = enabled;
}

void VersusApp::setMicrophoneMuted(bool muted) {
    microphoneMuted_.store(muted, std::memory_order_relaxed);
    if (muted) {
        std::lock_guard<std::mutex> lock(additionalAudioMutex_);
        additionalAudioBuffer_.clear();
    }
}

void VersusApp::setPrimaryAudioMuted(bool muted) {
    primaryAudioMuted_.store(muted, std::memory_order_relaxed);
}

bool VersusApp::setRuntimeVideoBitrate(int kbps) {
    if (kbps <= 0) {
        return false;
    }
    int width = 0;
    int height = 0;
    return applyRuntimeVideoControl(kbps, width, height, 0);
}

void VersusApp::setMicrophoneDeviceId(const std::string &deviceId) {
    std::lock_guard<std::mutex> lock(lifecycleStateMutex_);
    microphoneDeviceId_ = deviceId == "none" ? std::string() : deviceId;
    if (deviceId == "none") {
        includeMicrophone_ = false;
        if (audioSourceMode_ == AudioSourceMode::DefaultMicrophone) audioSourceMode_ = AudioSourceMode::None;
    }
}

void VersusApp::setAudioMixConfig(float primaryGain, float additionalGain, bool limiterEnabled) {
    primaryAudioGain_.store(std::clamp(primaryGain, 0.0f, 2.0f), std::memory_order_relaxed);
    additionalAudioGain_.store(std::clamp(additionalGain, 0.0f, 2.0f), std::memory_order_relaxed);
    audioLimiterEnabled_.store(limiterEnabled, std::memory_order_relaxed);
}

bool VersusApp::setAudioEncodingConfig(int bitrateKbps, int channels, bool pcm, bool red) {
    std::lock_guard<std::mutex> encodeLock(audioEncodeMutex_);
    if (capturing_ || bitrateKbps < 6 || bitrateKbps > 510 ||
        (channels != 1 && channels != 2 && channels != 6) || (channels == 6 && pcm)) {
        return false;
    }
    configuredAudioBitrateKbps_.store(bitrateKbps, std::memory_order_relaxed);
    audioEncoderBitrateKbps_.store(bitrateKbps, std::memory_order_relaxed);
    audioOutputChannels_.store(channels, std::memory_order_relaxed);
    pcmAudio_.store(pcm, std::memory_order_relaxed);
    audioRed_.store(red && !pcm && channels != 6, std::memory_order_relaxed);
    return true;
}

bool VersusApp::goLive(const StartOptions &options) {
    if (live_) {
        return true;
    }

    const std::string sessionSalt = options.salt.empty() ? "vdo.ninja" : options.salt;
    const RoomQualityWarningTicket roomQualityWarning =
        transitionRoomQualityLifecycle(&options, sessionSalt);
    stopRequested_.store(false);
    resetDuplicateOfferRecheckSchedulerForLive();
    reconnecting_.store(false);
    videoTrackActive_.store(false);
    pendingGlobalKeyframe_.store(true);
    lastKeyframeSendMs_.store(0);
    lastPacketLossWarningMs_.store(0, std::memory_order_relaxed);
    lastAlphaWarningMs_.store(0, std::memory_order_relaxed);
    pliWindowStartMs_.store(0, std::memory_order_relaxed);
    pliWindowCount_.store(0, std::memory_order_relaxed);
    lastCpuWarningMs_.store(0, std::memory_order_relaxed);
    softwareOverloadSamples_.store(0, std::memory_order_relaxed);
    encodeStage_.store(static_cast<uint8_t>(EncodeStage::Idle), std::memory_order_relaxed);
    encodeStageEnteredMs_.store(0, std::memory_order_relaxed);
    lastEncodeStallWarningMs_.store(0, std::memory_order_relaxed);
    hardwareEncodeSampleCount_ = 0;
    hardwareEncodeFailCount_ = 0;
    hardwareRecoveryAttemptCount_ = 0;
    hardwareAutoFallbackTriggered_ = false;
    softwareExternalEncodeFailCount_ = 0;
    softwareExternalFailWindowStartMs_ = 0;
    videoBytesSent_.store(0, std::memory_order_relaxed);
    audioBytesSent_.store(0, std::memory_order_relaxed);
    videoFramesCaptured_.store(0, std::memory_order_relaxed);
    videoFramesSent_.store(0, std::memory_order_relaxed);
    videoFramesDropped_.store(0, std::memory_order_relaxed);
    videoFramesDroppedExpiredSlot_.store(0, std::memory_order_relaxed);
    primaryFramesDeliveredToPeers_.store(0, std::memory_order_relaxed);
    audioPacketsSent_.store(0, std::memory_order_relaxed);
    videoEncodeFailures_.store(0, std::memory_order_relaxed);
    videoEncodeTimeouts_.store(0, std::memory_order_relaxed);
    videoEncodeHardFailures_.store(0, std::memory_order_relaxed);
    videoSendFailures_.store(0, std::memory_order_relaxed);
    for (auto &counter : peerVideoSendFailures_) {
        counter.store(0, std::memory_order_relaxed);
    }
    alphaPacketsSent_.store(0, std::memory_order_relaxed);
    alphaEncodeFailures_.store(0, std::memory_order_relaxed);
    alphaEncodeTimeouts_.store(0, std::memory_order_relaxed);
    alphaFramesQueued_.store(0, std::memory_order_relaxed);
    alphaFramesDropped_.store(0, std::memory_order_relaxed);
    alphaSendFailures_.store(0, std::memory_order_relaxed);
    alphaContractRecovery_.reset();
    lastAlphaContractDiagnosticMs_.store(0, std::memory_order_relaxed);
    audioSendFailures_.store(0, std::memory_order_relaxed);
    const int64_t metricsStartMs = steadyNowMs();
    metricsStartMs_.store(metricsStartMs, std::memory_order_relaxed);
    resetMetricsWindow(metricsStartMs);
    {
        std::lock_guard<std::mutex> lock(healthStateMutex_);
        lastPeerDisconnectReason_.clear();
    }

    maxViewers_.store(std::max(0, options.maxViewers), std::memory_order_relaxed);
    autoCodecFallbackEnabled_.store(options.autoCodecFallback, std::memory_order_relaxed);
    remoteControlEnabled_.store(options.remoteControlEnabled, std::memory_order_relaxed);
    if (options.output.protocol != output::Protocol::VdoNinja) {
        const auto error = output::validateConfig(options.output);
        const auto videoState = videoStateSnapshot();
        if (!error.empty() || videoState.config.codec != video::VideoCodec::H264 || videoState.config.enableAlpha ||
            pcmAudio_.load() || audioRed_.load()) {
            emitRuntimeEvent(error.empty() ? "External outputs require H.264 video and Opus/AAC audio without alpha or RED." : error, true);
            stopLive(); return false;
        }
        const auto lifecycle = lifecycleStateSnapshot();
        output::MediaConfig media;
        media.width = videoState.config.width; media.height = videoState.config.height; media.fps = videoState.config.frameRate;
        media.videoBitrateKbps = videoState.config.bitrate;
        media.audioChannels = audioOutputChannels_.load();
        media.audioEnabled = lifecycle.audioSourceMode != AudioSourceMode::None || lifecycle.includeMicrophone;
        media.iceMode = options.iceMode;
        media.ffmpegPath = video::VideoEncoder::resolveFfmpegPath(videoState.config.ffmpegPath);
        auto destination = std::make_shared<output::Session>(options.output, media, [this] {
            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
        });
        if (!destination->start()) {
            emitRuntimeEvent(destination->status().message, true);
            stopLive(); return false;
        }
        remoteControlEnabled_.store(false);
        externalOutput_.store(std::move(destination));
        live_ = true;
        startVideoMaintenanceThread();
        spdlog::info("[Output] Starting {}", output::destinationLabel(options.output));
        return true;
    }
    webrtc::ResolvedIceConfig resolvedIce;
    try {
        resolvedIce = webrtc::resolveIceConfig(options.iceMode);
    } catch (const std::exception &error) {
        spdlog::error("[App] ICE configuration resolution failed: {}", error.what());
        emitRuntimeEvent("ICE server configuration could not be resolved; streaming was not started.", true);
        stopLive();
        return false;
    } catch (...) {
        spdlog::error("[App] ICE configuration resolution failed");
        emitRuntimeEvent("ICE server configuration could not be resolved; streaming was not started.", true);
        stopLive();
        return false;
    }

    const webrtc::IceConfigBindingValidation iceBinding = webrtc::validateIceConfigBinding(
        options.iceMode,
        resolvedIce.servers,
        resolvedIce.turn);
    if (!iceBinding.accepted) {
        spdlog::error("[App] ICE configuration rejected mode={} reason={}",
                      webrtc::iceModeName(options.iceMode),
                      iceBinding.failureReason);
        emitRuntimeEvent(
            "The authoritative TURN configuration was unavailable or invalid; streaming was not started.",
            true);
        stopLive();
        return false;
    }
    spdlog::info("{}", webrtc::consumedIceConfigDiagnostic(
                           options.iceMode,
                           iceBinding,
                           resolvedIce.turn));
    {
        std::lock_guard<std::mutex> lock(iceConfigMutex_);
        iceMode_ = options.iceMode;
        resolvedIceServers_ = resolvedIce.servers;
        resolvedTurnRegistry_ = resolvedIce.turn;
    }

    clearPeerSessions();
    setupSignalingCallbacks();

    spdlog::info("[App] Connecting to signaling server: {}", options.server);
    bool signalingConnected = false;
    {
        std::lock_guard<std::mutex> lock(signalingOpsMutex_);
        signalingConnected = signaling_.connect(options.server);
    }
    if (!signalingConnected) {
        spdlog::error("[App] Failed to connect to signaling server");
        stopLive();
        return false;
    }
    spdlog::info("[App] Connected to signaling server");

    {
        std::lock_guard<std::mutex> lock(signalingOpsMutex_);
        signaling_.setPassword(options.password);
        if (options.password == "false" || options.password == "0" || options.password == "off") {
            spdlog::info("[App] Encryption disabled");
            signaling_.disableEncryption();
        }
    }

    if (!options.room.empty()) {
        spdlog::info("[App] Joining room: {}", options.room);
        signaling::RoomConfig roomConfig;
        roomConfig.room = options.room;
        roomConfig.password = options.password;
        roomConfig.label = options.label;
        roomConfig.streamId = options.streamId;
        roomConfig.salt = sessionSalt;
        bool roomJoined = false;
        {
            std::lock_guard<std::mutex> lock(signalingOpsMutex_);
            roomJoined = signaling_.joinRoom(roomConfig);
            if (!roomJoined) {
                signaling_.disconnect();
            }
        }
        if (!roomJoined) {
            spdlog::error("[App] Failed to join room");
            stopLive();
            return false;
        }
    }

    std::string resolvedStreamId;
    if (options.streamId.empty()) {
        std::lock_guard<std::mutex> lock(signalingOpsMutex_);
        resolvedStreamId = signaling_.getStreamId();
    } else {
        // The id the user asked for goes on the wire sanitized, the same rule publish() applies, so the
        // share link and the seeded stream cannot disagree about the name (628a769).
        resolvedStreamId = signaling::VdoSignaling::sanitizeStreamId(options.streamId);
    }
    if (resolvedStreamId.empty()) {
        resolvedStreamId = "spoutput_" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
    }
    std::string resolvedRemoteControlToken = options.remoteControlToken;
    if (resolvedRemoteControlToken.empty() &&
        !options.password.empty() && options.password != "false" && options.password != "0" && options.password != "off") {
        resolvedRemoteControlToken = options.password;
    }
    {
        std::lock_guard<std::mutex> lock(lifecycleStateMutex_);
        streamId_ = resolvedStreamId;
        remoteControlToken_ = resolvedRemoteControlToken;
    }
    if (remoteControlEnabled_.load(std::memory_order_relaxed)) {
        if (resolvedRemoteControlToken.empty()) {
            // Falling back to the stream id would "protect" control with a value
            // every viewer already knows, so refuse control instead.
            spdlog::warn("[App] Remote control is enabled but no --remote-token or stream password is set; "
                         "peer control commands will be denied.");
        } else {
            spdlog::info("[App] Remote control enabled (tokenLength={})", resolvedRemoteControlToken.size());
        }
    }

    spdlog::info("[App] Publishing stream: {}", resolvedStreamId);
    bool streamPublished = false;
    std::string publishedStreamId;
    {
        std::lock_guard<std::mutex> lock(signalingOpsMutex_);
        streamPublished = signaling_.publish(resolvedStreamId, options.label);
        if (streamPublished) {
            publishedStreamId = signaling_.getStreamId();
        } else {
            signaling_.disconnect();
        }
    }
    if (!streamPublished) {
        spdlog::error("[App] Failed to publish stream");
        stopLive();
        return false;
    }
    if (!publishedStreamId.empty()) {
        // publish() re-sanitizes what it seeds, so the id that actually went on the wire is the one the
        // share link, the peer labels and the lifecycle card must use, not the raw input (628a769).
        std::lock_guard<std::mutex> lock(lifecycleStateMutex_);
        streamId_ = publishedStreamId;
    }

    const std::string viewUrl = getShareLink();
    spdlog::info("[App] ========================================");
    spdlog::info("[App] VIEW URL: {}", redactPasswordQueryValue(viewUrl));
    spdlog::info("[App] ========================================");

    live_ = true;
    startVideoMaintenanceThread();
    emitRoomQualityCodecUnavailable(roomQualityWarning);
    return true;
}

void VersusApp::stopLive() {
    const bool wasLive = live_.exchange(false);
    auto external = externalOutput_.exchange({});
    stopRequested_.store(true);
    cancelDuplicateOfferRechecks(true, "stop-live");
    reconnecting_.store(false);
    videoTrackActive_.store(false);
    pendingGlobalKeyframe_.store(false);
    encodeStage_.store(static_cast<uint8_t>(EncodeStage::Idle), std::memory_order_relaxed);
    encodeStageEnteredMs_.store(0, std::memory_order_relaxed);
    lastEncodeStallWarningMs_.store(0, std::memory_order_relaxed);
    stopSignalingRecoveryThread();
    stopVideoMaintenanceThread();
    if (external) {
        external->stop();
        if (!external->usesPcmInput()) {
            const auto status = external->status();
            audioBytesSent_.store(status.audioBytes, std::memory_order_relaxed);
            audioPacketsSent_.store(status.audioPackets, std::memory_order_relaxed);
        }
    }
    if (wasLive && !external) {
        std::lock_guard<std::mutex> lock(signalingOpsMutex_);
        signaling_.unpublish();
        signaling_.disconnect();
    }
    clearPeerSessions();
    transitionRoomQualityLifecycle(nullptr, {});
}

std::string VersusApp::getShareLink() const {
    if (isExternalOutput()) return {};
    std::lock_guard<std::mutex> lock(signalingOpsMutex_);
    std::string url = signaling_.getViewUrl();
    if (!url.empty()) {
        // Browser viewers otherwise default to mono. ab is the receiver's
        // bitrate ceiling, allowing the full encoder range and live overrides;
        // the publisher remains responsible for the actual selected bitrate.
        url += audioOutputChannels_.load(std::memory_order_relaxed) == 1
            ? "&stereo=0&ab=510"
            : audioOutputChannels_.load(std::memory_order_relaxed) == 6
                ? "&stereo=4&ab=510" : "&stereo=1&ab=510";
        // VDO.Ninja now shows a spinner page to a viewer that is not live yet;
        // cleanoutput keeps a dedicated OBS source transparent instead.
        url += "&cleanoutput";
        if (pcmAudio_.load(std::memory_order_relaxed)) url += "&audiocodec=pcm";
        else if (audioRed_.load(std::memory_order_relaxed)) url += "&audiocodec=red";
    }
    return url;
}

output::Status VersusApp::getOutputStatus() const {
    auto external = externalOutput_.load();
    return external ? external->status() : output::Status{};
}

void VersusApp::onRuntimeEvent(RuntimeEventCallback cb) {
    std::lock_guard<std::mutex> lock(runtimeEventMutex_);
    runtimeEventCallback_ = std::move(cb);
}

void VersusApp::emitRuntimeEvent(const std::string &message, bool fatal) {
    RuntimeEventCallback callback;
    {
        std::lock_guard<std::mutex> lock(runtimeEventMutex_);
        callback = runtimeEventCallback_;
    }
    if (callback) {
        callback(message, fatal);
    }
}

void VersusApp::recordPeerEvent(const std::shared_ptr<PeerSession> &peer, const std::string &event) const {
    if (!peer || event.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(peer->diagnosticsMutex);
    peer->timeline.push_back(std::to_string(steadyNowMs()) + " " + event);
    while (peer->timeline.size() > 60) {
        peer->timeline.pop_front();
    }
}

void VersusApp::recordPeerVideoSendFailure(webrtc::VideoSendFailure reason) {
    videoSendFailures_.fetch_add(1, std::memory_order_relaxed);
    const auto index = static_cast<std::size_t>(reason);
    if (index > 0 && index < peerVideoSendFailures_.size()) {
        peerVideoSendFailures_[index].fetch_add(1, std::memory_order_relaxed);
    }
}

std::string VersusApp::getVideoEncoderName() const {
    return videoStateSnapshot().encoderName;
}

std::string VersusApp::getRequestedVideoEncoderMode() const {
    return videoStateSnapshot().requestedEncoderMode;
}

std::string VersusApp::getVideoEncoderCategory() const {
    return videoStateSnapshot().encoderCategory;
}

std::string VersusApp::getVideoEncoderFallbackReason() const {
    return videoStateSnapshot().encoderFallbackReason;
}

std::string VersusApp::getVideoCodecName() const {
    return videoStateSnapshot().codecName;
}

bool VersusApp::isHardwareVideoEncoder() const {
    return videoStateSnapshot().hardwareEncoder;
}

float VersusApp::getAudioLevelRms() const {
    return currentAudioMeter(audioLevelRms_, lastMixedAudioChunkMs_);
}

float VersusApp::getAudioPeak() const {
    return currentAudioMeter(audioPeak_, lastMixedAudioChunkMs_);
}

float VersusApp::getPrimaryAudioLevelRms() const {
    return currentAudioMeter(primaryAudioLevelRms_, lastPrimaryAudioChunkMs_);
}

float VersusApp::getPrimaryAudioPeak() const {
    return currentAudioMeter(primaryAudioPeak_, lastPrimaryAudioChunkMs_);
}

float VersusApp::getAdditionalAudioLevelRms() const {
    return currentAudioMeter(additionalAudioLevelRms_, lastAdditionalAudioChunkMs_);
}

float VersusApp::getAdditionalAudioPeak() const {
    return currentAudioMeter(additionalAudioPeak_, lastAdditionalAudioChunkMs_);
}

void VersusApp::resetMetricsWindow(int64_t nowMs) {
    std::lock_guard<std::mutex> lock(metricsWindowMutex_);
    recentMetricsLastMs_ = nowMs;
    recentMetricsLastVideoBytes_ = videoBytesSent_.load(std::memory_order_relaxed);
    recentMetricsLastAudioBytes_ = audioBytesSent_.load(std::memory_order_relaxed);
    recentMetricsLastVideoFrames_ = videoFramesSent_.load(std::memory_order_relaxed);
    // Baseline the same total the delta below is taken from. Kept consistent so a
    // future reader cannot reintroduce a window that credits prior expiries to the
    // first delta; the re-baseline at `recentMetricsInitialized_ = false` already
    // makes the inconsistency unobservable today.
    recentMetricsLastDroppedFrames_ =
        videoFramesDropped_.load(std::memory_order_relaxed) +
        videoFramesDroppedExpiredSlot_.load(std::memory_order_relaxed);
    recentVideoBitrateKbps_ = 0.0;
    recentAudioBitrateKbps_ = 0.0;
    recentFrameRate_ = 0.0;
    recentDroppedFrameRate_ = 0.0;
    recentMetricsInitialized_ = false;
}

StreamMetrics VersusApp::buildStreamMetricsSnapshot(
    bool updateRecentWindow,
    const PeerCounts *peerCountsOverride) const {
    StreamMetrics metrics;
    const VideoStateSnapshot videoState = videoStateSnapshot();

    const int64_t nowMs = steadyNowMs();
    const int64_t startedMs = metricsStartMs_.load(std::memory_order_relaxed);
    const int64_t elapsedMs = startedMs > 0 ? std::max<int64_t>(1, nowMs - startedMs) : 1;
    const uint64_t videoBytes = videoBytesSent_.load(std::memory_order_relaxed);
    uint64_t audioBytes = audioBytesSent_.load(std::memory_order_relaxed);
    uint64_t audioPackets = audioPacketsSent_.load(std::memory_order_relaxed);
    const auto external = externalOutput_.load();
    const auto outputStatus = external ? external->status() : output::Status{};
    if (external && !external->usesPcmInput()) {
        // WHIP can queue both multiopus and stereo fallback; only the worker
        // knows which packets were negotiated and actually sent.
        audioBytes = outputStatus.audioBytes;
        audioPackets = outputStatus.audioPackets;
    }
    const uint64_t videoFrames = videoFramesSent_.load(std::memory_order_relaxed);
    // Both discard mechanisms are frame loss as the operator experiences it, so
    // the reported total and rate carry their sum; the expiry share is reported
    // separately so a contended send path is not read as an encoder shortfall.
    const uint64_t expiredSlotDroppedFrames =
        videoFramesDroppedExpiredSlot_.load(std::memory_order_relaxed);
    const uint64_t droppedFrames =
        videoFramesDropped_.load(std::memory_order_relaxed) + expiredSlotDroppedFrames;
    const double lifetimeVideoKbps = (static_cast<double>(videoBytes) * 8.0) / static_cast<double>(elapsedMs);
    const double lifetimeAudioKbps = (static_cast<double>(audioBytes) * 8.0) / static_cast<double>(elapsedMs);
    const double lifetimeFps = (static_cast<double>(videoFrames) * 1000.0) / static_cast<double>(elapsedMs);
    const double lifetimeDroppedFps = (static_cast<double>(droppedFrames) * 1000.0) / static_cast<double>(elapsedMs);

    {
        std::lock_guard<std::mutex> lock(metricsWindowMutex_);
        if (!recentMetricsInitialized_) {
            recentMetricsLastMs_ = nowMs;
            recentMetricsLastVideoBytes_ = videoBytes;
            recentMetricsLastAudioBytes_ = audioBytes;
            recentMetricsLastVideoFrames_ = videoFrames;
            recentMetricsLastDroppedFrames_ = droppedFrames;
            recentVideoBitrateKbps_ = lifetimeVideoKbps;
            recentAudioBitrateKbps_ = lifetimeAudioKbps;
            recentFrameRate_ = lifetimeFps;
            recentDroppedFrameRate_ = lifetimeDroppedFps;
            recentMetricsInitialized_ = true;
        } else if (updateRecentWindow) {
            const int64_t deltaMs = nowMs - recentMetricsLastMs_;
            if (deltaMs >= 750) {
                const auto safeDelta = [](uint64_t current, uint64_t previous) {
                    return current >= previous ? current - previous : uint64_t{0};
                };
                const double instantVideoKbps =
                    (static_cast<double>(safeDelta(videoBytes, recentMetricsLastVideoBytes_)) * 8.0) /
                    static_cast<double>(deltaMs);
                const double instantAudioKbps =
                    (static_cast<double>(safeDelta(audioBytes, recentMetricsLastAudioBytes_)) * 8.0) /
                    static_cast<double>(deltaMs);
                const double instantFps =
                    (static_cast<double>(safeDelta(videoFrames, recentMetricsLastVideoFrames_)) * 1000.0) /
                    static_cast<double>(deltaMs);
                const double instantDroppedFps =
                    (static_cast<double>(safeDelta(droppedFrames, recentMetricsLastDroppedFrames_)) * 1000.0) /
                    static_cast<double>(deltaMs);

                constexpr double kSmoothing = 0.35;
                recentVideoBitrateKbps_ =
                    (recentVideoBitrateKbps_ <= 0.0) ? instantVideoKbps
                                                     : (recentVideoBitrateKbps_ * (1.0 - kSmoothing)) +
                                                           (instantVideoKbps * kSmoothing);
                recentAudioBitrateKbps_ =
                    (recentAudioBitrateKbps_ <= 0.0) ? instantAudioKbps
                                                     : (recentAudioBitrateKbps_ * (1.0 - kSmoothing)) +
                                                           (instantAudioKbps * kSmoothing);
                recentFrameRate_ =
                    (recentFrameRate_ <= 0.0) ? instantFps
                                              : (recentFrameRate_ * (1.0 - kSmoothing)) +
                                                    (instantFps * kSmoothing);
                recentDroppedFrameRate_ =
                    (recentDroppedFrameRate_ <= 0.0) ? instantDroppedFps
                                                     : (recentDroppedFrameRate_ * (1.0 - kSmoothing)) +
                                                           (instantDroppedFps * kSmoothing);
                if (recentDroppedFrameRate_ < 1e-6) {
                    recentDroppedFrameRate_ = 0.0;
                }
                recentMetricsLastMs_ = nowMs;
                recentMetricsLastVideoBytes_ = videoBytes;
                recentMetricsLastAudioBytes_ = audioBytes;
                recentMetricsLastVideoFrames_ = videoFrames;
                recentMetricsLastDroppedFrames_ = droppedFrames;
            }
        }

        metrics.videoBitrateKbps = recentVideoBitrateKbps_;
        metrics.audioBitrateKbps = recentAudioBitrateKbps_;
        metrics.frameRate = recentFrameRate_;
        metrics.droppedFrameRate = recentDroppedFrameRate_;
    }

    if (metrics.videoBitrateKbps <= 0.0) {
        metrics.videoBitrateKbps = lifetimeVideoKbps;
    }
    if (metrics.audioBitrateKbps <= 0.0) {
        metrics.audioBitrateKbps = lifetimeAudioKbps;
    }
    if (metrics.frameRate <= 0.0) {
        metrics.frameRate = lifetimeFps;
    }
    if (metrics.droppedFrameRate <= 0.0) {
        metrics.droppedFrameRate = lifetimeDroppedFps;
    }
    metrics.width = lastSentWidth_.load(std::memory_order_relaxed);
    metrics.height = lastSentHeight_.load(std::memory_order_relaxed);
    if (metrics.width <= 0 || metrics.height <= 0) {
        // Stands in for lastSentWidth_/Height_ before the first frame goes out,
        // so it must be the same on-the-wire quantity those hold, not the base
        // width the state keeps.
        metrics.width = packedFrameWidth(videoState.config, videoState.hqWidth);
        metrics.height = packedFrameHeight(videoState.config, videoState.hqHeight);
    }
    metrics.codec = videoState.codecName;
    metrics.encoder = videoState.encoderName;

    const PeerCounts counts = peerCountsOverride
        ? *peerCountsOverride
        : collectPeerCounts();
    metrics.peerCount = counts.total;
    metrics.hqPeerCount = counts.hq;
    metrics.lqPeerCount = counts.lq;
    metrics.activeVideoPeers = counts.activeVideo;
    metrics.activeAudioPeers = counts.activeAudio;
    if (external) {
        const bool connected = outputStatus.state == output::State::Live;
        metrics.peerCount = metrics.hqPeerCount = metrics.activeVideoPeers = connected ? 1 : 0;
        metrics.activeAudioPeers = connected && external->wantsAudio() ? 1 : 0;
    }
    metrics.videoFramesCaptured = videoFramesCaptured_.load(std::memory_order_relaxed);
    metrics.videoFramesSent = videoFrames;
    metrics.videoFramesDropped = droppedFrames;
    metrics.videoFramesDroppedExpiredSlot = expiredSlotDroppedFrames;
    metrics.roundTripTimeMs = worstPeerRoundTripTimeMs();
    metrics.audioPacketsSent = audioPackets;
    metrics.audioBytesSent = audioBytes;
    metrics.videoEncodeFailures = videoEncodeFailures_.load(std::memory_order_relaxed);
    metrics.videoEncodeTimeouts = videoEncodeTimeouts_.load(std::memory_order_relaxed);
    metrics.videoEncodeHardFailures = videoEncodeHardFailures_.load(std::memory_order_relaxed);
    metrics.videoSendFailures = videoSendFailures_.load(std::memory_order_relaxed);
    metrics.alphaPacketsSent = alphaPacketsSent_.load(std::memory_order_relaxed);
    metrics.alphaEncodeFailures = alphaEncodeFailures_.load(std::memory_order_relaxed);
    metrics.alphaEncodeTimeouts = alphaEncodeTimeouts_.load(std::memory_order_relaxed);
    metrics.alphaFramesQueued = alphaFramesQueued_.load(std::memory_order_relaxed);
    metrics.alphaFramesDropped = alphaFramesDropped_.load(std::memory_order_relaxed);
    metrics.alphaSendFailures = alphaSendFailures_.load(std::memory_order_relaxed);
    metrics.audioSendFailures = audioSendFailures_.load(std::memory_order_relaxed);
    metrics.sendPacingEnabled = sendPacingEnabled_.load(std::memory_order_relaxed);
    // The effect and the pacer's numbers come from the peers, not from the stored
    // request: a request no transport can honour (VP9) must not read as pacing,
    // and a pacer's counters belong to the peer that owns it. Summing inside the
    // count snapshot instead would mean holding peerSessionsMutex_ across calls
    // into every client, so the peers are collected under the map lock and asked
    // one at a time outside it, which is how every peer client call here is made.
    {
        std::vector<std::shared_ptr<PeerSession>> pacingPeers;
        {
            std::lock_guard<std::mutex> lock(peerSessionsMutex_);
            pacingPeers.reserve(peerSessions_.size());
            for (const auto &[key, peer] : peerSessions_) {
                (void)key;
                if (peer) {
                    pacingPeers.push_back(peer);
                }
            }
        }
        for (const auto &peer : pacingPeers) {
            std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
            if (!peer->client) {
                continue;
            }
            if (peer->client->sendPacingActive()) {
                metrics.sendPacingActive = true;
            }
            // The rate read from the pacers, not the configured one. Peers pace at
            // whatever rate they were configured with, so the honest single figure
            // for a set of peers is the highest one in effect; a peer with no pacer
            // reports 0 and does not lower it.
            metrics.sendPacingKbps = std::max(metrics.sendPacingKbps,
                                              peer->client->sendPacingEffectiveKbps());
            // The bound actually in force, read from the pacers for the same reason
            // and combined the same way: peers can be configured differently, and a
            // peer with no pacer reports 0 without lowering the figure.
            metrics.pacerMaxQueueMs = std::max(metrics.pacerMaxQueueMs,
                                               peer->client->sendPacingEffectiveQueueMs());
            const webrtc::SendPacerStats stats = peer->client->sendPacingStats();
            metrics.pacerQueuedBytes += stats.queuedBytes;
            metrics.pacerOverflowPackets += stats.overflowPackets;
            metrics.pacerSendFailures += stats.sendFailures;
        }
    }
    return metrics;
}

StreamMetrics VersusApp::getStreamMetrics() const {
    return buildStreamMetricsSnapshot(true);
}

SourceHealth VersusApp::getSourceHealth() const {
    SourceHealth snapshot;
    {
        std::lock_guard<std::mutex> lock(sourceHealthMutex_);
        snapshot = sourceHealth_;
    }
    snapshot.windowMinimized =
        snapshot.mode == VideoSourceMode::Window && windowCapture_.isTargetMinimized();
    return snapshot;
}

std::shared_ptr<const video::CapturedFrame> VersusApp::getPublisherPreviewFrame() {
    return getCachedVideoFrame();
}

void VersusApp::resetSourceHealth(VideoSourceMode mode, const std::string &sourceId) {
    std::lock_guard<std::mutex> lock(sourceHealthMutex_);
    sourceHealth_ = SourceHealth{};
    sourceHealth_.mode = mode;
    sourceHealth_.sourceId = sourceId;
}

void VersusApp::updateSourceHealthFromFrame(const video::CapturedFrame &frame) {
    if (frame.width <= 0 || frame.height <= 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(sourceHealthMutex_);
    if (sourceHealth_.hasFrame &&
        (sourceHealth_.width != frame.width || sourceHealth_.height != frame.height)) {
        sourceHealth_.resizeCount++;
    }

    sourceHealth_.hasFrame = true;
    sourceHealth_.bgra = frame.format == video::CapturedFrame::Format::BGRA;
    sourceHealth_.width = frame.width;
    sourceHealth_.height = frame.height;
    sourceHealth_.largeSource =
        frame.width > 1920 ||
        frame.height > 1080 ||
        (static_cast<int64_t>(frame.width) * static_cast<int64_t>(frame.height)) > (1920LL * 1080LL);

    if (frame.texture && frame.data.empty()) {
        static std::atomic<bool> loggedTexturePathUnsampled{false};
        if (!loggedTexturePathUnsampled.exchange(true)) {
            spdlog::info("[VideoPath] Transparency metrics are not sampled on the texture path");
        }
        return;
    }

    if (frame.format != video::CapturedFrame::Format::BGRA ||
        frame.stride < frame.width * 4 ||
        frame.data.size() < static_cast<size_t>(frame.stride) * static_cast<size_t>(frame.height)) {
        sourceHealth_.sampledFrames++;
        sourceHealth_.transparentRatio = 0.0;
        sourceHealth_.translucentRatio = 0.0;
        sourceHealth_.opaqueRatio = 0.0;
        sourceHealth_.greenRatio = 0.0;
        sourceHealth_.colorContentRatio = 0.0;
        sourceHealth_.alphaDetected = false;
        sourceHealth_.greenBackgroundLikely = false;
        return;
    }

    const int stepX = std::max(1, frame.width / 80);
    const int stepY = std::max(1, frame.height / 45);
    int total = 0;
    int transparent = 0;
    int translucent = 0;
    int opaque = 0;
    int green = 0;
    int colorContent = 0;

    for (int y = 0; y < frame.height; y += stepY) {
        const uint8_t *row = frame.data.data() + static_cast<size_t>(y) * static_cast<size_t>(frame.stride);
        for (int x = 0; x < frame.width; x += stepX) {
            const uint8_t *px = row + static_cast<size_t>(x) * 4;
            const int b = px[0];
            const int g = px[1];
            const int r = px[2];
            const int a = px[3];
            total++;
            if (a <= 8) {
                transparent++;
            } else if (a < 248) {
                translucent++;
            } else {
                opaque++;
            }
            if (g > 150 && g > r + 40 && g > b + 40) {
                green++;
            }
            if (r > 16 || g > 16 || b > 16) {
                colorContent++;
            }
        }
    }

    sourceHealth_.sampledFrames++;
    sourceHealth_.transparentRatio = total > 0 ? static_cast<double>(transparent) / total : 0.0;
    sourceHealth_.translucentRatio = total > 0 ? static_cast<double>(translucent) / total : 0.0;
    sourceHealth_.opaqueRatio = total > 0 ? static_cast<double>(opaque) / total : 0.0;
    sourceHealth_.greenRatio = total > 0 ? static_cast<double>(green) / total : 0.0;
    sourceHealth_.colorContentRatio = total > 0 ? static_cast<double>(colorContent) / total : 0.0;
    sourceHealth_.alphaDetected =
        sourceHealth_.transparentRatio >= 0.01 ||
        sourceHealth_.translucentRatio >= 0.01;
    sourceHealth_.greenBackgroundLikely =
        !sourceHealth_.alphaDetected &&
        sourceHealth_.greenRatio >= 0.20;
}

void VersusApp::populateSystemResourceUsage(ConnectionHealth &health) const {
#ifdef _WIN32
    MEMORYSTATUSEX memoryStatus{};
    memoryStatus.dwLength = sizeof(memoryStatus);
    if (GlobalMemoryStatusEx(&memoryStatus)) {
        health.systemMemoryPercent = static_cast<double>(memoryStatus.dwMemoryLoad);
        health.systemMemoryTotalBytes = static_cast<uint64_t>(memoryStatus.ullTotalPhys);
        health.systemMemoryUsedBytes =
            static_cast<uint64_t>(memoryStatus.ullTotalPhys - memoryStatus.ullAvailPhys);
    }

    FILETIME idleTime{};
    FILETIME kernelTime{};
    FILETIME userTime{};
    if (!GetSystemTimes(&idleTime, &kernelTime, &userTime)) {
        return;
    }

    const uint64_t idle = fileTimeToUint64(idleTime);
    const uint64_t kernel = fileTimeToUint64(kernelTime);
    const uint64_t user = fileTimeToUint64(userTime);
    std::lock_guard<std::mutex> lock(systemResourceMutex_);
    if (systemCpuSampleInitialized_) {
        const uint64_t idleDelta = idle >= lastSystemIdleTime_ ? idle - lastSystemIdleTime_ : 0;
        const uint64_t kernelDelta = kernel >= lastSystemKernelTime_ ? kernel - lastSystemKernelTime_ : 0;
        const uint64_t userDelta = user >= lastSystemUserTime_ ? user - lastSystemUserTime_ : 0;
        const uint64_t totalDelta = kernelDelta + userDelta;
        if (totalDelta > 0 && idleDelta <= totalDelta) {
            const double busyPercent =
                (static_cast<double>(totalDelta - idleDelta) * 100.0) / static_cast<double>(totalDelta);
            lastSystemCpuPercent_ = std::clamp(busyPercent, 0.0, 100.0);
        }
    } else {
        systemCpuSampleInitialized_ = true;
    }

    lastSystemIdleTime_ = idle;
    lastSystemKernelTime_ = kernel;
    lastSystemUserTime_ = user;
    health.systemCpuPercent = lastSystemCpuPercent_;
#else
    (void)health;
#endif
}

webrtc::SelectedIcePath VersusApp::selectedIcePathSnapshot() const {
    std::vector<std::shared_ptr<PeerSession>> peers;
    {
        std::lock_guard<std::mutex> lock(peerSessionsMutex_);
        peers.reserve(peerSessions_.size());
        for (const auto &[key, peer] : peerSessions_) {
            (void)key;
            if (peer) {
                peers.push_back(peer);
            }
        }
    }

    auto rank = [](webrtc::SelectedIcePath path) {
        switch (path) {
            case webrtc::SelectedIcePath::TurnRelay:
                return 3;
            case webrtc::SelectedIcePath::Stun:
                return 2;
            case webrtc::SelectedIcePath::Host:
                return 1;
            case webrtc::SelectedIcePath::Unknown:
            default:
                return 0;
        }
    };

    webrtc::SelectedIcePath selected = webrtc::SelectedIcePath::Unknown;
    for (const auto &peer : peers) {
        std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
        if (!peer->client) {
            continue;
        }
        const webrtc::SelectedIcePath candidate = peer->client->selectedIcePath();
        if (rank(candidate) > rank(selected)) {
            selected = candidate;
        }
    }
    return selected;
}

std::optional<int> VersusApp::worstPeerRoundTripTimeMs() const {
    std::vector<std::shared_ptr<PeerSession>> peers;
    {
        std::lock_guard<std::mutex> lock(peerSessionsMutex_);
        peers.reserve(peerSessions_.size());
        for (const auto &[key, peer] : peerSessions_) {
            (void)key;
            if (peer) {
                peers.push_back(peer);
            }
        }
    }

    std::vector<std::optional<int>> samples;
    samples.reserve(peers.size());
    for (const auto &peer : peers) {
        std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
        if (!peer->client) {
            continue;
        }
        samples.push_back(peer->client->roundTripTimeMs());
    }
    return webrtc::worstMeasuredRoundTripTimeMs(samples);
}

ConnectionHealth VersusApp::getConnectionHealth() const {
    ConnectionHealth health;
    const StreamMetrics metrics = buildStreamMetricsSnapshot(false);
    health.videoBitrateKbps = metrics.videoBitrateKbps;
    health.audioBitrateKbps = metrics.audioBitrateKbps;
    health.frameRate = metrics.frameRate;
    health.droppedFrameRate = metrics.droppedFrameRate;
    health.width = metrics.width;
    health.height = metrics.height;
    health.codec = metrics.codec;
    health.encoder = metrics.encoder;
    const VideoStateSnapshot videoState = videoStateSnapshot();
    health.requestedEncoder = videoState.requestedEncoderMode;
    health.encoderCategory = videoState.encoderCategory;
    health.encoderFallbackReason = videoState.encoderFallbackReason;
    health.zeroCopyActive = videoState.zeroCopyActive;
    health.peerCount = metrics.peerCount;
    health.hqPeerCount = metrics.hqPeerCount;
    health.lqPeerCount = metrics.lqPeerCount;
    health.activeVideoPeers = metrics.activeVideoPeers;
    health.activeAudioPeers = metrics.activeAudioPeers;
    health.videoFramesCaptured = metrics.videoFramesCaptured;
    health.videoFramesSent = metrics.videoFramesSent;
    health.videoFramesDropped = metrics.videoFramesDropped;
    health.videoFramesDroppedExpiredSlot = metrics.videoFramesDroppedExpiredSlot;
    health.roundTripTimeMs = metrics.roundTripTimeMs;
    health.videoEncodeFailures = metrics.videoEncodeFailures;
    health.videoEncodeTimeouts = metrics.videoEncodeTimeouts;
    health.videoEncodeHardFailures = metrics.videoEncodeHardFailures;
    health.videoSendFailures = metrics.videoSendFailures;
    health.alphaPacketsSent = metrics.alphaPacketsSent;
    health.alphaEncodeFailures = metrics.alphaEncodeFailures;
    health.alphaEncodeTimeouts = metrics.alphaEncodeTimeouts;
    health.alphaFramesQueued = metrics.alphaFramesQueued;
    health.alphaFramesDropped = metrics.alphaFramesDropped;
    health.alphaSendFailures = metrics.alphaSendFailures;
    health.audioSendFailures = metrics.audioSendFailures;
    health.sendPacingEnabled = metrics.sendPacingEnabled;
    health.sendPacingActive = metrics.sendPacingActive;
    health.sendPacingKbps = metrics.sendPacingKbps;
    health.pacerMaxQueueMs = metrics.pacerMaxQueueMs;
    health.pacerQueuedBytes = metrics.pacerQueuedBytes;
    health.pacerOverflowPackets = metrics.pacerOverflowPackets;
    health.pacerSendFailures = metrics.pacerSendFailures;
    populateSystemResourceUsage(health);
    {
        std::lock_guard<std::mutex> lock(iceConfigMutex_);
        health.iceMode = webrtc::iceModeName(iceMode_);
        health.resolvedIceServers = static_cast<int>(resolvedIceServers_.size());
    }
    {
        std::lock_guard<std::mutex> lock(healthStateMutex_);
        health.lastPeerDisconnectReason = lastPeerDisconnectReason_;
    }

    if (health.peerCount <= 0) {
        health.candidatePath = "No peers";
    } else {
        health.candidatePath = webrtc::selectedIcePathName(selectedIcePathSnapshot());
    }
    return health;
}

void VersusApp::applySendPacingToPeerConfig(webrtc::PeerConfig &config,
                                            const video::EncoderConfig &encoderConfig) const {
    config.enableSendPacing = sendPacingEnabled_.load(std::memory_order_relaxed);
    config.sendPacingKbps = sendPacingKbpsForEncoderConfig(encoderConfig);
    config.sendPacingMaxQueueMs = sendPacingMaxQueueMs_.load(std::memory_order_relaxed);
}

bool VersusApp::advertisesAudioSection() const {
    const LifecycleStateSnapshot lifecycleState = lifecycleStateSnapshot();
    // The same question sendPeerAudioOptions() asks before it offers a source:
    // there is audio to publish only when a source is selected or the microphone
    // is on. A reserved audio section is sticky once negotiated, so this is the
    // one answer every media-section decision reads.
    return lifecycleState.audioSourceMode != AudioSourceMode::None ||
           lifecycleState.includeMicrophone;
}

void VersusApp::applyInitialMediaSectionsToPeerConfig(webrtc::PeerConfig &config) const {
    // Video always reserves its section, so VDO.Ninja room/slot mode can attach
    // the stream without a second negotiation. Audio reserves one only when
    // there is something to send; otherwise a viewer lists a track that never
    // carries a packet.
    config.initialVideo = true;
    config.initialAudio = advertisesAudioSection();
}

void VersusApp::pushSendPacingToPeers(const video::EncoderConfig &encoderConfig) {
    // The request is read here rather than passed in, so a caller cannot push a
    // stale copy of it; the rate is derived from the configuration the caller
    // committed, through the one derivation both call sites share.
    const bool enabled = sendPacingEnabled_.load(std::memory_order_relaxed);
    const int kbps = sendPacingKbpsForEncoderConfig(encoderConfig);
    const int queueMs = sendPacingMaxQueueMs_.load(std::memory_order_relaxed);

    // Collect under the map lock, then call each client outside it. The clients
    // are asked with clientOperationMutex held, the same discipline every other
    // peer client call in this file uses; holding the map lock across them would
    // serialize unrelated peer teardown.
    std::vector<std::shared_ptr<PeerSession>> peers;
    {
        std::lock_guard<std::mutex> lock(peerSessionsMutex_);
        peers.reserve(peerSessions_.size());
        for (const auto &[key, peer] : peerSessions_) {
            (void)key;
            if (peer) {
                peers.push_back(peer);
            }
        }
    }

    for (const auto &peer : peers) {
        std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
        if (!peer->client) {
            continue;
        }
        // A transport that cannot pace stores the request and installs nothing;
        // the client reports both states, and nothing here second-guesses it.
        peer->client->setSendPacingEnabled(enabled, kbps, queueMs);
    }
}

void VersusApp::reapplySendPacingRate() {
    if (!sendPacingEnabled_.load(std::memory_order_relaxed)) {
        // No pacer is rate-limited while pacing is off, and the next enable
        // derives the rate from the configuration that is current then, so a
        // configuration change needs no walk here.
        return;
    }
    pushSendPacingToPeers(videoStateSnapshot().config);
}

void VersusApp::setSendPacingEnabled(bool enabled) {
    // Store first: a peer created between here and the walk below reads this in
    // applySendPacingToPeerConfig, so the request can never be half applied.
    sendPacingEnabled_.store(enabled, std::memory_order_relaxed);
    // The same push the mid-session configuration changes use, so the toggle and
    // those changes cannot derive different rates for the same configuration.
    pushSendPacingToPeers(videoStateSnapshot().config);
}

bool VersusApp::sendPacingEnabled() const {
    return sendPacingEnabled_.load(std::memory_order_relaxed);
}

void VersusApp::setSendPacingMaxQueueMs(int queueMs) {
    // Store first, for the same reason setSendPacingEnabled does: a peer created
    // between here and the walk below reads this in applySendPacingToPeerConfig,
    // so the setting can never be half applied.
    sendPacingMaxQueueMs_.store(
        queueMs > 0 ? queueMs : static_cast<int>(webrtc::kSendPacingMaxQueueSeconds * 1000.0),
        std::memory_order_relaxed);
    pushSendPacingToPeers(videoStateSnapshot().config);
}

int VersusApp::sendPacingMaxQueueMs() const {
    return sendPacingMaxQueueMs_.load(std::memory_order_relaxed);
}

void VersusApp::setPackedAlphaShoulderClampEnabled(bool enabled) {
    packedAlphaShoulderClampEnabled_.store(enabled, std::memory_order_relaxed);
    gpuPacker_.setMaskOpaqueCeiling(
        enabled ? video::nv12_kernel_detail::kDefaultMaskOpaqueCeiling : 255);
}

bool VersusApp::packedAlphaShoulderClampEnabled() const {
    return packedAlphaShoulderClampEnabled_.load(std::memory_order_relaxed);
}

void VersusApp::setReceiverDiagnosticsProvider(ReceiverDiagnosticsProvider provider)
{
    // Called after local control may already be serving, so the swap takes the same lock the reader
    // takes: a post-startup install must not race a buildDiagnosticsJson on another thread.
    std::lock_guard<std::mutex> lock(receiverDiagnosticsProviderMutex_);
    receiverDiagnosticsProvider_ = std::move(provider);
}

std::string VersusApp::buildDiagnosticsJson() const {
    nlohmann::json root;
    root["schema"] = "spout-put-diagnostics-v1";
    root["version"] = publisherVersionTag();
    root["generated_steady_ms"] = steadyNowMs();

    refreshDiagnosticsTrackObservationsForTesting();
    const RoomQualityDiagnosticsSnapshot roomQualitySnapshot =
        roomQualityDiagnosticsSnapshot();
    const StreamMetrics metrics = buildStreamMetricsSnapshot(
        true,
        &roomQualitySnapshot.counts);
    const SourceHealth sourceHealth = getSourceHealth();
    ConnectionHealth health;
    populateSystemResourceUsage(health);
    const VideoStateSnapshot videoState = videoStateSnapshot();
    std::function<void()> afterVideoSnapshot;
    {
        std::lock_guard<std::mutex> hookLock(roomQualityArchitectureTestHookMutex_);
        afterVideoSnapshot = afterDiagnosticsVideoSnapshotForTesting_;
    }
    if (afterVideoSnapshot) {
        afterVideoSnapshot();
    }
    const RoomQualityDecision &roomQuality = roomQualitySnapshot.decision;
    const PeerCounts &counts = roomQualitySnapshot.counts;
    const auto peerOperationStats = peerOperationExecutor_.stats();
    const video::FfmpegProbeInfo ffmpegInfo = video::VideoEncoder::completedFfmpegProbe(videoState.config.ffmpegPath);
    std::string diagnosticsServer;
    std::string diagnosticsRoom;
    std::string diagnosticsStreamId;
    bool diagnosticsPasswordSet = false;
    bool diagnosticsPasswordDisabled = false;
    int diagnosticsRemoteControlTokenLength = 0;
    AudioSourceMode diagnosticsAudioSourceMode = AudioSourceMode::None;
    bool diagnosticsIncludeMicrophone = false;
    std::string diagnosticsMicrophoneSource;
    {
        std::lock_guard<std::mutex> lock(lifecycleStateMutex_);
        diagnosticsServer = startOptions_.server;
        diagnosticsStreamId = streamId_;
        diagnosticsPasswordSet = !password_.empty();
        diagnosticsPasswordDisabled = password_ == "false" || password_ == "0" || password_ == "off";
        diagnosticsRemoteControlTokenLength = static_cast<int>(remoteControlToken_.size());
        diagnosticsAudioSourceMode = audioSourceMode_;
        diagnosticsIncludeMicrophone = includeMicrophone_;
        diagnosticsMicrophoneSource = activeMicrophoneSourceName_;
    }
    diagnosticsRoom = roomQualitySnapshot.activeRoom;
    std::string diagnosticsIceMode;
    int diagnosticsIceServerCount = 0;
    {
        std::lock_guard<std::mutex> lock(iceConfigMutex_);
        diagnosticsIceMode = webrtc::iceModeName(iceMode_);
        diagnosticsIceServerCount = static_cast<int>(resolvedIceServers_.size());
    }
    int diagnosticsCaptureWidth = sourceHealth.width;
    int diagnosticsCaptureHeight = sourceHealth.height;
    {
        // Diagnostics is served from the Qt/control thread and must never
        // wait behind a driver or encoder call that owns the video mutex.
        // The source-health dimensions remain a useful, thread-safe fallback.
        std::unique_lock<std::mutex> lock(videoSendMutex_, std::try_to_lock);
        if (lock.owns_lock()) {
            diagnosticsCaptureWidth = lastCaptureWidth_;
            diagnosticsCaptureHeight = lastCaptureHeight_;
        }
    }

    // The published alpha convention for the current packed stream, as decided
    // from its first classifiable frame. null means no packed frame has been
    // classified yet, which is not the same as "straight": reporting false there
    // would claim a verdict the detector never reached.
    nlohmann::json alphaSourcePremultiplied = nullptr;
    switch (packedAlphaAssociation_.load(std::memory_order_relaxed)) {
        case AlphaSourceAssociation::Straight:
            alphaSourcePremultiplied = false;
            break;
        case AlphaSourceAssociation::Premultiplied:
            alphaSourcePremultiplied = true;
            break;
        case AlphaSourceAssociation::Undecided:
            break;
    }

    // Additive receiver blocks: hardware is always present. receive[] comes from the provider the
    // receive runtime installs; a provider that is absent, returns null or throws becomes an empty
    // array, because a consumer can act on "no receivers" but not on an unparseable document.
    root["hardware"] = versus::receiver::hardwareReport();
    nlohmann::json receive = nlohmann::json::array();
    {
        ReceiverDiagnosticsProvider provider;
        {
            std::lock_guard<std::mutex> lock(receiverDiagnosticsProviderMutex_);
            provider = receiverDiagnosticsProvider_;
        }
        if (provider) {
            try {
                nlohmann::json provided = provider();
                if (provided.is_array()) {
                    receive = std::move(provided);
                }
            } catch (const std::exception &) {
                // Keep the empty array: a diagnostics call must never take the process down.
            }
        }
    }
    root["receive"] = std::move(receive);
    root["app"] = {
        {"live", live_.load(std::memory_order_relaxed)},
        {"capturing", capturing_.load(std::memory_order_relaxed)},
        {"reconnecting", reconnecting_.load(std::memory_order_relaxed)},
        {"stop_requested", stopRequested_.load(std::memory_order_relaxed)}
    };
    root["room_quality"] = {
        {"generation", roomQualitySnapshot.generation},
        {"active_room", roomQualitySnapshot.activeRoom},
        {"committed_codec", videoCodecName(roomQualitySnapshot.codec)},
        {"requested", roomQuality.requested},
        {"effective", roomQuality.effective},
        {"reason", roomQualityReasonName(roomQuality.reason)}
    };
    root["source"] = {
        {"mode", videoSourceModeName(sourceHealth.mode)},
        {"source_id", sourceHealth.sourceId},
        {"has_frame", sourceHealth.hasFrame},
        {"bgra", sourceHealth.bgra},
        {"width", sourceHealth.width},
        {"height", sourceHealth.height},
        {"sampled_frames", sourceHealth.sampledFrames},
        {"resize_count", sourceHealth.resizeCount},
        {"transparent_ratio", sourceHealth.transparentRatio},
        {"translucent_ratio", sourceHealth.translucentRatio},
        {"opaque_ratio", sourceHealth.opaqueRatio},
        {"green_ratio", sourceHealth.greenRatio},
        {"color_content_ratio", sourceHealth.colorContentRatio},
        {"alpha_detected", sourceHealth.alphaDetected},
        {"green_background_likely", sourceHealth.greenBackgroundLikely},
        {"large_source", sourceHealth.largeSource},
        {"window_minimized", sourceHealth.windowMinimized}
    };
    root["signaling"] = {
        {"server", diagnosticsServer},
        {"room", diagnosticsRoom},
        {"stream_id", diagnosticsStreamId},
        {"password_set", diagnosticsPasswordSet},
        {"password_disabled", diagnosticsPasswordDisabled},
        {"remote_control_enabled", remoteControlEnabled_.load(std::memory_order_relaxed)},
        {"remote_control_token_length", diagnosticsRemoteControlTokenLength},
        {"ice_mode", diagnosticsIceMode},
        {"resolved_ice_servers", diagnosticsIceServerCount},
        {"selected_ice_path", webrtc::selectedIcePathName(selectedIcePathSnapshot())},
        {"max_viewers", maxViewers_.load(std::memory_order_relaxed)}
    };
    root["peer_operation_executor"] = {
        {"queued_critical", peerOperationStats.queuedCritical},
        {"queued_ordinary", peerOperationStats.queuedOrdinary},
        {"in_flight", peerOperationStats.inFlight},
        {"accepted_critical", peerOperationStats.acceptedCritical},
        {"accepted_ordinary", peerOperationStats.acceptedOrdinary},
        {"coalesced_critical", peerOperationStats.coalescedCritical},
        {"coalesced_ordinary", peerOperationStats.coalescedOrdinary},
        {"dropped_ordinary_capacity", peerOperationStats.droppedOrdinaryCapacity},
        {"evicted_ordinary_for_critical", peerOperationStats.evictedOrdinaryForCritical},
        {"evicted_critical_for_critical", peerOperationStats.evictedCriticalForCritical},
        {"rejected_critical_capacity", peerOperationStats.rejectedCriticalCapacity},
        {"rejected_invalid", peerOperationStats.rejectedInvalid},
        {"rejected_stopped", peerOperationStats.rejectedStopped},
        {"stale_generation", peerOperationStats.staleGeneration},
        {"dropped_on_stop", peerOperationStats.droppedOnStop}
    };
    root["video"] = {
        {"configured_width", videoState.config.width},
        {"alpha_packing", alphaPackingName(videoState.config.alphaPacking)},
        {"packed_alpha_shoulder_clamp", packedAlphaShoulderClampEnabled()},
        // The stored preference, above, is not what the stream applies: the remap
        // only exists on a side-by-side packed frame, so a report needs both.
        {"packed_alpha_shoulder_clamp_effective",
         packedAlphaShoulderClampEnabled() &&
             videoState.config.alphaPacking == video::AlphaPacking::SideBySideHorizontal},
        {"encode_width", video::packedWidth(videoState.config.width, videoState.config.alphaPacking)},
        // Whether the packed stream's sender colour is premultiplied, cached for
        // the stream. null until the first packed frame has been classified.
        {"alpha_source_premultiplied", alphaSourcePremultiplied},
        {"configured_height", videoState.config.height},
        {"configured_fps", videoState.config.frameRate},
        {"configured_bitrate_kbps", videoState.config.bitrate},
        // What the primary encoder is actually told to send. The UI applies the
        // packed-mode auto-scale before the config reaches here, so this is the
        // post-scale value and the reason a support log must carry it: a
        // silently scaled bitrate is how an upload cap gets overshot.
        {"bitrate_effective_kbps", videoState.config.bitrate},
        {"configured_codec", videoCodecName(roomQualitySnapshot.codec)},
        {"active_codec", videoState.codecName},
        {"requested_encoder", videoState.requestedEncoderMode},
        {"active_encoder", videoState.encoderName},
        {"active_encoder_category", videoState.encoderCategory},
        {"encoder_fallback_reason", videoState.encoderFallbackReason},
        {"zero_copy_active", videoState.zeroCopyActive},
        {"encoder", videoState.encoderName},
        {"encoder_input_format", videoState.encoderInputFormat},
        {"hardware_encoder", videoState.hardwareEncoder},
        {"alpha_enabled", videoState.config.enableAlpha},
        {"alpha_background_mode", alphaBackgroundModeName(videoState.config.alphaBackgroundMode)},
        {"alpha_background_color_rgb", {
            static_cast<int>(videoState.config.alphaBackgroundRed),
            static_cast<int>(videoState.config.alphaBackgroundGreen),
            static_cast<int>(videoState.config.alphaBackgroundBlue)
        }},
        {"ffmpeg_configured_path", videoState.config.ffmpegPath},
        {"ffmpeg_resolved", ffmpegInfo.resolved},
        {"ffmpeg_resolved_path", ffmpegInfo.path},
        {"ffmpeg_version", ffmpegInfo.version},
        {"ffmpeg_configuration", ffmpegInfo.configuration},
        {"ffmpeg_has_libvpx_vp9", ffmpegInfo.hasLibvpxVp9},
        {"ffmpeg_is_bundled", ffmpegInfo.bundled},
        {"ffmpeg_is_user_override", ffmpegInfo.userOverride},
        {"ffmpeg_gpl_enabled", ffmpegInfo.gplEnabled},
        {"ffmpeg_nonfree_enabled", ffmpegInfo.nonfreeEnabled},
        {"ffmpeg_probe_error", ffmpegInfo.error},
        {"hq_width", videoState.hqWidth},
        {"hq_height", videoState.hqHeight},
        {"lq_encoder_initialized", videoState.lqEncoderInitialized},
        {"lq_encoder", videoState.lqEncoderName},
        {"last_sent_width", lastSentWidth_.load(std::memory_order_relaxed)},
        {"last_sent_height", lastSentHeight_.load(std::memory_order_relaxed)},
        {"last_capture_width", diagnosticsCaptureWidth},
        {"last_capture_height", diagnosticsCaptureHeight},
        {"pending_global_keyframe", pendingGlobalKeyframe_.load(std::memory_order_relaxed)},
        {"video_track_active", videoTrackActive_.load(std::memory_order_relaxed)},
        {"encode_failures", videoEncodeFailures_.load(std::memory_order_relaxed)},
        {"encode_timeouts", videoEncodeTimeouts_.load(std::memory_order_relaxed)},
        {"encode_hard_failures", videoEncodeHardFailures_.load(std::memory_order_relaxed)},
        {"send_failures", videoSendFailures_.load(std::memory_order_relaxed)},
        {"alpha_packets_sent", alphaPacketsSent_.load(std::memory_order_relaxed)},
        {"alpha_encode_failures", alphaEncodeFailures_.load(std::memory_order_relaxed)},
        {"alpha_encode_timeouts", alphaEncodeTimeouts_.load(std::memory_order_relaxed)},
        {"alpha_frames_queued", alphaFramesQueued_.load(std::memory_order_relaxed)},
        {"alpha_frames_dropped", alphaFramesDropped_.load(std::memory_order_relaxed)},
        {"alpha_send_failures", alphaSendFailures_.load(std::memory_order_relaxed)},
        {"alpha_contract_rejected_pairs", alphaContractRecovery_.rejectedPairCount()},
        {"alpha_contract_recovery_attempts", alphaContractRecovery_.recoveryAttemptCount()},
        {"alpha_contract_recovery_successes", alphaContractRecovery_.recoverySuccessCount()},
        {"alpha_contract_recovery_active", alphaContractRecovery_.recoveryActive()},
        {"alpha_contract_last_rejection",
         protectedAlphaContractRejectionName(alphaContractRecovery_.lastRejection())},
        {"frames_captured", videoFramesCaptured_.load(std::memory_order_relaxed)},
        {"frames_sent", videoFramesSent_.load(std::memory_order_relaxed)},
        {"frames_dropped", metrics.videoFramesDropped},
        {"frames_dropped_expired_slot", metrics.videoFramesDroppedExpiredSlot},
        {"frames_skipped_before_readback", windowCapture_.framesSkippedBeforeReadback()},
        {"dropped_frame_rate", metrics.droppedFrameRate}
    };
    root["video"]["peer_send_failure_reasons"] = nlohmann::json::object();
    for (std::size_t i = 1; i < peerVideoSendFailures_.size(); ++i) {
        root["video"]["peer_send_failure_reasons"][webrtc::videoSendFailureName(
            static_cast<webrtc::VideoSendFailure>(i))] =
            peerVideoSendFailures_[i].load(std::memory_order_relaxed);
    }
    root["audio"] = {
        {"source_mode", audioSourceModeName(diagnosticsAudioSourceMode)},
        {"include_microphone", diagnosticsIncludeMicrophone},
        {"microphone_muted", microphoneMuted_.load(std::memory_order_relaxed)},
        {"primary_muted", primaryAudioMuted_.load(std::memory_order_relaxed)},
        {"active_microphone_source", diagnosticsMicrophoneSource},
        {"configured_opus_bitrate_kbps", audioEncoderBitrateKbps_.load(std::memory_order_relaxed)},
        {"preferred_opus_bitrate_kbps", configuredAudioBitrateKbps_.load(std::memory_order_relaxed)},
        {"codec", pcmAudio_.load() ? "pcm" : "opus"},
        {"sample_rate", pcmAudio_.load() && audioOutputChannels_.load() == 2 ? 32000 : 48000},
        {"red_requested", audioRed_.load()},
        {"output_channels", audioOutputChannels_.load(std::memory_order_relaxed)},
        {"primary_gain", primaryAudioGain_.load(std::memory_order_relaxed)},
        {"additional_gain", additionalAudioGain_.load(std::memory_order_relaxed)},
        {"limiter_enabled", audioLimiterEnabled_.load(std::memory_order_relaxed)},
        {"level_rms", getAudioLevelRms()},
        {"peak", getAudioPeak()},
        {"primary_level_rms", getPrimaryAudioLevelRms()},
        {"primary_peak", getPrimaryAudioPeak()},
        {"additional_level_rms", getAdditionalAudioLevelRms()},
        {"additional_peak", getAdditionalAudioPeak()},
        {"last_primary_audio_chunk_ms", lastPrimaryAudioChunkMs_.load(std::memory_order_relaxed)},
        {"last_additional_audio_chunk_ms", lastAdditionalAudioChunkMs_.load(std::memory_order_relaxed)},
        {"last_mixed_audio_chunk_ms", lastMixedAudioChunkMs_.load(std::memory_order_relaxed)},
        {"send_failures", audioSendFailures_.load(std::memory_order_relaxed)}
    };
    {
        std::lock_guard<std::mutex> lock(additionalAudioMutex_);
        root["audio"]["additional_audio_sample_rate"] = additionalAudioSampleRate_;
        root["audio"]["additional_audio_channels"] = additionalAudioChannels_;
        root["audio"]["additional_audio_buffer_samples"] = static_cast<int>(additionalAudioBuffer_.size());
    }
    root["metrics"] = {
        {"video_bitrate_kbps", metrics.videoBitrateKbps},
        {"audio_bitrate_kbps", metrics.audioBitrateKbps},
        {"frame_rate", metrics.frameRate},
        {"dropped_frame_rate", metrics.droppedFrameRate},
        {"width", metrics.width},
        {"height", metrics.height},
        {"codec", metrics.codec},
        {"encoder", metrics.encoder},
        {"round_trip_time_ms", metrics.roundTripTimeMs
            ? nlohmann::json(*metrics.roundTripTimeMs)
            : nlohmann::json(nullptr)},
        {"peer_count", metrics.peerCount},
        {"hq_peer_count", metrics.hqPeerCount},
        {"lq_peer_count", metrics.lqPeerCount},
        {"active_video_peers", metrics.activeVideoPeers},
        {"active_audio_peers", metrics.activeAudioPeers},
        {"video_bytes_sent", videoBytesSent_.load(std::memory_order_relaxed)},
        {"audio_bytes_sent", metrics.audioBytesSent},
        {"video_frames_captured", metrics.videoFramesCaptured},
        {"video_frames_sent", metrics.videoFramesSent},
        {"video_frames_dropped", metrics.videoFramesDropped},
        {"video_frames_dropped_expired_slot", metrics.videoFramesDroppedExpiredSlot},
        {"audio_packets_sent", metrics.audioPacketsSent},
        {"video_encode_failures", metrics.videoEncodeFailures},
        {"video_encode_timeouts", metrics.videoEncodeTimeouts},
        {"video_encode_hard_failures", metrics.videoEncodeHardFailures},
        {"video_send_failures", metrics.videoSendFailures},
        {"alpha_packets_sent", metrics.alphaPacketsSent},
        {"alpha_encode_failures", metrics.alphaEncodeFailures},
        {"alpha_encode_timeouts", metrics.alphaEncodeTimeouts},
        {"alpha_frames_queued", metrics.alphaFramesQueued},
        {"alpha_frames_dropped", metrics.alphaFramesDropped},
        {"alpha_send_failures", metrics.alphaSendFailures},
        {"alpha_contract_rejected_pairs", alphaContractRecovery_.rejectedPairCount()},
        {"alpha_contract_recovery_attempts", alphaContractRecovery_.recoveryAttemptCount()},
        {"alpha_contract_recovery_successes", alphaContractRecovery_.recoverySuccessCount()},
        {"alpha_contract_recovery_active", alphaContractRecovery_.recoveryActive()},
        {"audio_send_failures", metrics.audioSendFailures},
        // send_pacing_enabled is the operator's request; send_pacing_active is
        // whether anything is really paced. Both are reported because a VP9
        // session is legitimately true then false, and a reader that saw only the
        // first would believe a stream is paced when nothing is. send_pacing_kbps
        // and pacer_max_queue_ms are the rate and the latency bound read from the
        // pacers themselves rather than the stored settings, so this object alone
        // can show that a handoff stopped reaching them. The two
        // cumulative pacer counters reset when a peer renegotiates (its pacer is
        // rebuilt with the transport) and are a sum over the live peers, so they
        // also fall when a peer leaves; pacer_send_failures counts failed send
        // ATTEMPTS, which is not video_send_failures above.
        {"send_pacing_enabled", metrics.sendPacingEnabled},
        {"send_pacing_active", metrics.sendPacingActive},
        {"send_pacing_kbps", metrics.sendPacingKbps},
        {"pacer_max_queue_ms", metrics.pacerMaxQueueMs},
        {"pacer_queued_bytes", metrics.pacerQueuedBytes},
        {"pacer_overflow_packets", metrics.pacerOverflowPackets},
        {"pacer_send_failures", metrics.pacerSendFailures}
    };
    root["system"] = {
        {"cpu_percent", health.systemCpuPercent},
        {"memory_percent", health.systemMemoryPercent},
        {"memory_used_bytes", health.systemMemoryUsedBytes},
        {"memory_total_bytes", health.systemMemoryTotalBytes}
    };
    root["peer_counts"] = {
        {"total", counts.total},
        {"hq", counts.hq},
        {"lq", counts.lq},
        {"active_video", counts.activeVideo},
        {"active_audio", counts.activeAudio},
        {"room_guests", counts.roomGuests},
        {"room_scenes", counts.roomScenes},
        {"room_non_guest_viewers", counts.roomNonGuestViewers}
    };

    nlohmann::json pendingRemoteCandidateQueues = nlohmann::json::array();
    std::unordered_map<std::string, int> pendingRemoteCandidateCounts;
    {
        std::lock_guard<std::mutex> lock(peerSessionsMutex_);
        for (const auto &entry : pendingRemoteCandidates_) {
            pendingRemoteCandidateCounts[entry.first] =
                static_cast<int>(entry.second.size());
            pendingRemoteCandidateQueues.push_back({
                {"key", entry.first},
                {"count", static_cast<int>(entry.second.size())}
            });
        }
    }

    root["pending_remote_candidate_queues"] = std::move(pendingRemoteCandidateQueues);
    root["peers"] = nlohmann::json::array();
    for (const auto &peerSnapshot : roomQualitySnapshot.peers) {
        const auto &peer = peerSnapshot.peer;
        if (!peer) {
            continue;
        }

        nlohmann::json item;
        item["uuid"] = peerSnapshot.uuid;
        item["session"] = peerSnapshot.session;
        item["owner_session"] = peer->session;
        item["active_wire_session"] = peerSnapshot.session;
        item["stream_id"] = peerSnapshot.streamId;
        item["candidate_type"] = peerSnapshot.candidateType;
        item["created_steady_ms"] = peerSnapshot.createdAtMs;
        item["uuid_owner_high_watermark"] =
            peer->uuidOwnerHighWatermark.load(std::memory_order_relaxed);
        item["last_state_change_steady_ms"] = peer->lastStateChangeMs.load(std::memory_order_relaxed);
        int bufferedLocalCandidateCount = 0;
        bool offerDispatched = false;
        bool answerReceived = false;
        bool offerCreationInProgress = false;
        bool transportRetired = false;
        uint64_t activeOfferGeneration = 0;
        uint64_t activeTransportGeneration = 0;
        uint64_t clientTransportGeneration = 0;
        std::string selectedIcePath;
        {
            std::lock_guard<std::mutex> lock(peer->negotiationMutex);
            bufferedLocalCandidateCount = static_cast<int>(peer->pendingCandidates.size());
            offerDispatched = peer->offerDispatched;
            answerReceived = peer->answerReceived;
            offerCreationInProgress = peer->offerCreationInProgress;
            transportRetired = peer->transportRetired;
            activeOfferGeneration = peer->activeOfferGeneration;
            activeTransportGeneration = peer->activeTransportGeneration;
            clientTransportGeneration = peer->clientTransportGeneration;
        }
        webrtc::VideoTransportStats videoTransportStats;
        {
            webrtc::SelectedIcePath livePath = webrtc::SelectedIcePath::Unknown;
            std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
            if (peer->client) {
                livePath = peer->client->selectedIcePath();
                videoTransportStats = peer->client->videoTransportStats();
            }
            std::lock_guard<std::mutex> lock(peer->diagnosticsMutex);
            if (livePath != webrtc::SelectedIcePath::Unknown) {
                peer->selectedIcePath = webrtc::selectedIcePathName(livePath);
            }
            selectedIcePath = peer->selectedIcePath;
        }
        item["signaling"] = {
            {"offer_dispatched", offerDispatched},
            {"offer_creation_in_progress", offerCreationInProgress},
            {"answer_received", answerReceived},
            {"active_offer_generation", activeOfferGeneration},
            {"active_transport_generation", activeTransportGeneration},
            {"client_transport_generation", clientTransportGeneration},
            {"active_wire_session", peerSnapshot.session},
            {"offer_count", peer->offerCount.load(std::memory_order_relaxed)},
            {"recovery_offer_count", peer->recoveryOfferCount.load(std::memory_order_relaxed)},
            {"answer_count", peer->answerCount.load(std::memory_order_relaxed)},
            {"local_candidates_sent", peer->localCandidatesSent.load(std::memory_order_relaxed)},
            {"local_candidate_send_failures",
             peer->localCandidateSendFailures.load(std::memory_order_relaxed)},
            {"remote_candidates_applied", peer->remoteCandidatesApplied.load(std::memory_order_relaxed)},
            {"pending_remote_candidates", pendingRemoteCandidateCounts[
                makePeerKey(peerSnapshot.uuid, peerSnapshot.session)]},
            {"duplicate_offer_recheck_pending",
             peer->duplicateOfferRecheckPending.load(std::memory_order_relaxed)},
            {"duplicate_offer_rechecks_scheduled",
             peer->duplicateOfferRechecksScheduled.load(std::memory_order_relaxed)},
            {"duplicate_offer_rechecks_coalesced",
             peer->duplicateOfferRechecksCoalesced.load(std::memory_order_relaxed)},
            {"duplicate_offer_rechecks_fired",
             peer->duplicateOfferRechecksFired.load(std::memory_order_relaxed)},
            {"duplicate_offer_rechecks_rebuilt",
             peer->duplicateOfferRechecksRebuilt.load(std::memory_order_relaxed)},
            {"duplicate_offer_rechecks_ignored_connected",
             peer->duplicateOfferRechecksIgnoredConnected.load(std::memory_order_relaxed)},
            {"duplicate_offer_rechecks_stale",
             peer->duplicateOfferRechecksStale.load(std::memory_order_relaxed)},
            {"duplicate_offer_rechecks_canceled",
             peer->duplicateOfferRechecksCanceled.load(std::memory_order_relaxed)},
            {"buffered_local_candidates", bufferedLocalCandidateCount}
        };
        item["room"] = {
            {"room_mode", peer->roomMode},
            {"init_received", peer->initReceived.load(std::memory_order_relaxed)},
            {"role_valid", peer->roleValid.load(std::memory_order_relaxed)},
            {"role", peerRoleName(peer->role.load(std::memory_order_relaxed))},
            {"assigned_tier", streamTierName(peerSnapshot.assignedTier)},
            {"init_deadline_steady_ms", peer->initDeadlineMs.load(std::memory_order_relaxed)}
        };
        item["media"] = {
            {"video_enabled", peer->videoEnabled.load(std::memory_order_relaxed)},
            {"audio_enabled", peer->audioEnabled.load(std::memory_order_relaxed)},
            {"last_observed_video_track_active", peerSnapshot.activeVideo},
            {"last_observed_audio_track_active", peerSnapshot.activeAudio},
            {"waiting_for_keyframe", peer->waitingForKeyframe.load(std::memory_order_relaxed)},
            {"requested_video_bitrate_kbps", peer->requestedVideoBitrateKbps.load(std::memory_order_relaxed)},
            {"requested_audio_bitrate_kbps", peer->requestedAudioBitrateKbps.load(std::memory_order_relaxed)},
            {"renegotiation_queued", peer->renegotiationQueued.load(std::memory_order_relaxed)},
            {"codec_fallback_attempted", peer->codecFallbackSteps.load(std::memory_order_relaxed) > 0},
            {"alpha_allowed", peer->alphaAllowed.load(std::memory_order_relaxed)},
            {"last_primary_transport_pts", peer->lastPrimaryPtsSent.load(std::memory_order_relaxed)},
            {"last_video_wire_pts_reserved",
             peer->lastVideoWirePtsReserved.load(std::memory_order_relaxed)},
            {"alpha_source_cutoff_timestamp", peer->alphaSourceCutoffTimestamp.load(std::memory_order_relaxed)},
            {"alpha_admission_cutoff_sequence", peer->alphaAdmissionCutoffSequence.load(std::memory_order_relaxed)}
        };
        item["transport"] = {
            {"data_channel_open", peer->dataChannelOpen.load(std::memory_order_relaxed)},
            {"disconnected_since_steady_ms", peer->disconnectedSinceMs.load(std::memory_order_relaxed)},
            {"transport_retired", transportRetired},
            {"stats_continuous", peer->statsContinuous.load(std::memory_order_relaxed)},
            {"selected_ice_path", selectedIcePath},
            {"video_retransmissions", videoTransportStats.retransmitted}
        };
        if (videoTransportStats.rttMs >= 0.0) {
            item["transport"]["video_rtt_ms"] = videoTransportStats.rttMs;
        }
        if (videoTransportStats.lossPercent >= 0.0) {
            item["transport"]["video_loss_percent"] = videoTransportStats.lossPercent;
        }
        item["controls"] = {
            {"rejected_control_count", peer->rejectedControlCount.load(std::memory_order_relaxed)}
        };
        {
            std::lock_guard<std::mutex> lock(peer->diagnosticsMutex);
            item["last_connection_state"] = peer->lastConnectionState;
            item["last_offer_reason"] = peer->lastOfferReason;
            item["last_answer_source"] = peer->lastAnswerSource;
            item["last_removal_reason"] = peer->lastRemovalReason;
            item["peer_label"] = peer->peerLabel;
            item["system"] = {
                {"app", peer->systemApp},
                {"version", peer->systemVersion},
                {"platform", peer->systemPlatform},
                {"browser", peer->systemBrowser}
            };
            item["alpha_receive_mode"] = peer->alphaReceiveMode;
            item["timeline"] = peer->timeline;
        }
        root["peers"].push_back(std::move(item));
    }

    if (auto external = externalOutput_.load()) {
        const auto status = external->status();
        const auto config = lifecycleStateSnapshot().startOptions.output;
        const bool audioEnabled = diagnosticsAudioSourceMode != AudioSourceMode::None || diagnosticsIncludeMicrophone;
        root["audio"]["codec"] = audioEnabled ? (external->usesPcmInput() ? "aac" : "opus") : "none";
        root["output"] = {{"protocol", output::protocolName(config.protocol)},
            {"destination", output::destinationLabel(config)}, {"state", static_cast<int>(status.state)},
            {"message", status.message}, {"reconnects", status.reconnects}, {"queued_bytes", status.queuedBytes},
            {"video_packets", status.videoPackets}, {"audio_packets", status.audioPackets},
            {"video_input_bytes", status.videoBytes}, {"audio_input_bytes", status.audioBytes},
            {"muxer_pid", status.processId},
            {"ice_path", status.icePath}, {"receiver_reports", status.receiverReports},
            {"receiver_report_age_ms", status.receiverReportAgeMs},
            {"receiver_report_timeout_ms", status.receiverReportTimeoutMs},
            {"video_nack", status.videoNack}, {"video_pli", status.videoPli},
            {"video_playout_ms", status.videoPlayoutMs}, {"video_rtx", status.videoRtx},
            {"retransmitted_packets", status.retransmitted}, {"repair_cache_misses", status.repairMisses},
            {"audio_codec", audioEnabled ? (external->usesPcmInput() ? "AAC" : "Opus") : "none"},
            {"configured_aac_bitrate_kbps", config.aacBitrateKbps}};
    }
    return root.dump(2);
}

bool VersusApp::writeDiagnosticsJson(const std::string &path) const {
    if (path.empty()) {
        return false;
    }
    try {
        const QString fileName = QString::fromUtf8(path.data(), static_cast<qsizetype>(path.size()));
        const std::filesystem::path outputPath(fileName.toStdU16String());
        const auto parent = outputPath.parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
            if (ec) {
                spdlog::warn("[Diagnostics] Failed to create diagnostics directory '{}': {}",
                             QString::fromStdU16String(parent.u16string()).toStdString(),
                             ec.message());
                return false;
            }
        }

        const std::string bytes = buildDiagnosticsJson() + '\n';
#ifdef _WIN32
        // Windows can reject replacement while an observer reads the previous
        // snapshot. Give short-lived handles time to close, even during quit.
        constexpr int maxAttempts = 16;
#else
        constexpr int maxAttempts = 1;
#endif
        for (int attempt = 1; attempt <= maxAttempts; ++attempt) {
            QSaveFile out(fileName);
            if (!out.open(QIODevice::WriteOnly) ||
                out.write(bytes.data(), static_cast<qint64>(bytes.size())) !=
                    static_cast<qint64>(bytes.size())) {
                spdlog::warn("[Diagnostics] Could not write '{}': {}",
                             path,
                             out.errorString().toStdString());
                return false;
            }
            if (out.commit()) {
                spdlog::info("[Diagnostics] Wrote diagnostics to {}", path);
                return true;
            }
            if (out.error() != QFileDevice::RenameError || attempt == maxAttempts) {
                spdlog::warn("[Diagnostics] Could not replace '{}': {}",
                             path,
                             out.errorString().toStdString());
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    } catch (const std::exception &e) {
        spdlog::warn("[Diagnostics] Failed to write diagnostics '{}': {}", path, e.what());
    } catch (...) {
        spdlog::warn("[Diagnostics] Failed to write diagnostics '{}'", path);
    }
    return false;
}

int VersusApp::refreshPeerTransportsForLocalControl() {
    struct RefreshTarget {
        std::shared_ptr<PeerSession> peer;
        uint64_t clientTransportGeneration = 0;
    };
    std::vector<RefreshTarget> peersToRefresh;
    {
        std::lock_guard<std::mutex> lock(peerSessionsMutex_);
        peersToRefresh.reserve(peerSessions_.size());
        for (const auto &entry : peerSessions_) {
            if (entry.second && entry.second->client &&
                entry.second->dataChannelOpen.load(std::memory_order_relaxed)) {
                std::lock_guard<std::mutex> negotiationLock(
                    entry.second->negotiationMutex);
                if (!entry.second->removed &&
                    entry.second->clientTransportGeneration != 0) {
                    peersToRefresh.push_back({
                        entry.second,
                        entry.second->clientTransportGeneration});
                }
            }
        }
    }

    int acceptedPeerCount = 0;
    spdlog::info("[App] Authenticated local control requested asynchronous peer transport rebuild for {} peer(s)",
                 peersToRefresh.size());
    for (const auto &target : peersToRefresh) {
        const auto &peer = target.peer;
        if (!peer || !peer->client) {
            continue;
        }
        if (enqueuePeerCallbackOperation(
                peer,
                target.clientTransportGeneration,
                "local-control-refresh",
                GenerationTaggedPeerOperationExecutor::Priority::Critical,
                GenerationTaggedPeerOperationExecutor::Criticality::Convergent,
                "local-control-refresh",
                [this](const std::shared_ptr<PeerSession> &queuedPeer, uint64_t) {
                    queuedPeer->waitingForKeyframe.store(
                        true,
                        std::memory_order_relaxed);
                    reservePeerAlphaAdmissionCutoff(queuedPeer);
                    pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                    lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
                    if (!sendPeerOffer(
                            queuedPeer,
                            "local-control-refresh",
                            true)) {
                        spdlog::warn(
                            "[App] Authenticated local control could not refresh peer {}:{}",
                            queuedPeer->uuid,
                            queuedPeer->session);
                    }
                })) {
            ++acceptedPeerCount;
        } else {
            spdlog::warn("[App] Authenticated local control could not schedule peer refresh {}:{}",
                         peer->uuid,
                         peer->session);
        }
    }
    return acceptedPeerCount;
}

void VersusApp::startAudioCapture(uint32_t selectedWindowProcessId) {
    const LifecycleStateSnapshot lifecycleState = lifecycleStateSnapshot();
    const AudioSourceMode audioSourceMode = lifecycleState.audioSourceMode;
    const bool includeMicrophone = lifecycleState.includeMicrophone;
    const std::string microphoneDeviceId = lifecycleState.microphoneDeviceId;
    {
        std::lock_guard<std::mutex> lock(additionalAudioMutex_);
        additionalAudioBuffer_.clear();
        additionalAudioSampleRate_ = 0;
        additionalAudioChannels_ = 0;
    }
    const auto setActiveMicrophoneSource = [this](std::string source) {
        std::lock_guard<std::mutex> lock(lifecycleStateMutex_);
        activeMicrophoneSourceName_ = std::move(source);
    };
    const auto activeMicrophoneSource = [this]() {
        std::lock_guard<std::mutex> lock(lifecycleStateMutex_);
        return activeMicrophoneSourceName_;
    };
    setActiveMicrophoneSource("none");

    const auto primaryCallback = [this](versus::audio::StreamChunk &&chunk) {
        handlePrimaryAudioChunk(std::move(chunk));
    };
    const auto additionalCallback = [this](versus::audio::StreamChunk &&chunk) {
        handleAdditionalAudioChunk(std::move(chunk));
    };

    const auto warnIfConverted = [this](const std::string &source, const audio::CaptureResult &capture) {
        if (!capture.success) {
            return;
        }
        const int mixChannels = audioOutputChannels_.load() == 6 ? 6 : 2;
        if (capture.sampleRate != 48000 || capture.channels != mixChannels) {
            const std::string message =
                "Audio source " + source + " is " + std::to_string(capture.sampleRate) + " Hz/" +
                std::to_string(capture.channels) + " channel(s); converting to 48 kHz/" +
                std::to_string(mixChannels) + " channels for mixing and encoding.";
            spdlog::warn("[Audio] {}", message);
            if (capture.sampleRate > 96000 || capture.channels > 2) {
                emitRuntimeEvent(message, false);
            }
        }
    };

    const auto resolveMicrophoneLabel = [this, &microphoneDeviceId]() {
        if (microphoneDeviceId.empty()) {
            return std::string("default-microphone");
        }
        const auto devices = microphoneAudioCapture_.GetInputDevices();
        for (const auto &device : devices) {
            if (device.id == microphoneDeviceId) {
                return device.name.empty() ? std::string("selected-microphone") : device.name;
            }
        }
        return std::string("selected-microphone");
    };

    const auto startMicrophone = [&](const audio::WindowAudioCaptureCore::StreamCallback &callback,
                                     const char *role) {
        // Gate the microphone before either primary or additional routing, so
        // live mute also covers fallback-to-primary without muting game audio.
        const auto gatedCallback = [this, callback](audio::StreamChunk &&chunk) {
            if (microphoneMuted_.load(std::memory_order_relaxed))
                std::fill(chunk.samples.begin(), chunk.samples.end(), 0.0f);
            callback(std::move(chunk));
        };
        const std::string requestedLabel = resolveMicrophoneLabel();
        audio::CaptureResult micResult;
        if (!microphoneDeviceId.empty()) {
            micResult = microphoneAudioCapture_.StartInputDeviceStreamCapture(microphoneDeviceId, gatedCallback);
            if (!micResult.success) {
                spdlog::warn("[Audio] {} microphone capture device='{}' failed: {}; selected input remains off",
                             role,
                             requestedLabel,
                             micResult.error.empty() ? "unknown error" : micResult.error);
                // A saved device disappearing is not consent to capture another
                // microphone. Keep video and other audio running, but never
                // substitute the Windows default for an explicit selection.
                emitRuntimeEvent("Selected microphone/input is unavailable. Microphone audio is off; reconnect it or select another input.", false);
            } else {
                setActiveMicrophoneSource(requestedLabel);
            }
        } else {
            micResult = microphoneAudioCapture_.StartDefaultEndpointStreamCapture(
                audio::DefaultAudioEndpoint::MultimediaInput, gatedCallback);
            setActiveMicrophoneSource("default-microphone");
        }

        if (micResult.success) {
            const std::string activeSource = activeMicrophoneSource();
            spdlog::info("[Audio] {} microphone capture source={} sampleRate={} channels={} processLoopback={}",
                         role,
                         activeSource,
                         micResult.sampleRate,
                         micResult.channels,
                         micResult.usingProcessLoopback);
            warnIfConverted(activeSource, micResult);
            return true;
        }

        spdlog::warn("[Audio] {} microphone capture failed: {}",
                     role,
                     micResult.error.empty() ? "unknown error" : micResult.error);
        setActiveMicrophoneSource("none");
        return false;
    };
    const auto startMicrophoneAsPrimary = [&]() {
        return startMicrophone(primaryCallback, "Primary");
    };

    audio::CaptureResult result;
    switch (audioSourceMode) {
        case AudioSourceMode::DefaultOutput:
            result = audioCapture_.StartDefaultEndpointStreamCapture(
                audio::DefaultAudioEndpoint::MultimediaOutput, primaryCallback);
            break;
        case AudioSourceMode::CommunicationsOutput:
            result = audioCapture_.StartDefaultEndpointStreamCapture(
                audio::DefaultAudioEndpoint::CommunicationsOutput, primaryCallback);
            break;
        case AudioSourceMode::DefaultMicrophone:
            startMicrophoneAsPrimary();
            return;
        case AudioSourceMode::None:
            if (!includeMicrophone) {
                spdlog::info("[Audio] Audio capture disabled by user setting");
                return;
            }
            startMicrophoneAsPrimary();
            return;
        case AudioSourceMode::SelectedWindow:
        default:
            if (selectedWindowProcessId == 0) {
                spdlog::warn("[Audio] Selected-window audio requested but no process id was available");
                if (includeMicrophone) {
                    spdlog::warn("[Audio] Falling back to default microphone/input as primary audio source");
                    startMicrophoneAsPrimary();
                }
                return;
            }
            result = audioCapture_.StartStreamCapture(selectedWindowProcessId, primaryCallback,
                audioOutputChannels_.load() == 6 ? 6 : 2);
            if (result.success && audioOutputChannels_.load() == 6 && result.channels == 2) {
                emitRuntimeEvent("Windows rejected six-channel window audio; capturing stereo instead. Surround channels from this source are unavailable.", false);
            }
            break;
    }

    if (result.success) {
        spdlog::info("[Audio] Capture source={} sampleRate={} channels={} processLoopback={}",
                     audioSourceModeName(audioSourceMode),
                     result.sampleRate,
                     result.channels,
                     result.usingProcessLoopback);
        warnIfConverted(audioSourceModeName(audioSourceMode), result);
    } else {
        spdlog::warn("[Audio] Capture source={} failed: {}",
                     audioSourceModeName(audioSourceMode),
                     result.error.empty() ? "unknown error" : result.error);
        if (includeMicrophone && audioSourceMode != AudioSourceMode::DefaultMicrophone) {
            spdlog::warn("[Audio] Falling back to default microphone/input as primary audio source");
            startMicrophoneAsPrimary();
        }
        return;
    }

    if (includeMicrophone && audioSourceMode != AudioSourceMode::DefaultMicrophone) {
        startMicrophone(additionalCallback, "Additional");
    }
}

void VersusApp::handleAdditionalAudioChunk(versus::audio::StreamChunk &&chunk) {
    if (!live_) {
        return;
    }

    const uint32_t channels = audioOutputChannels_.load() == 6 ? 6 : 2;
    std::vector<float> normalizedSamples = audio::normalizeAudioForOpus(chunk, &additionalAudioResampler_, channels);
    if (normalizedSamples.empty()) {
        return;
    }
    applyAudioGain(normalizedSamples, additionalAudioGain_.load(std::memory_order_relaxed));
    updateAudioLevelMeters(normalizedSamples, additionalAudioLevelRms_, additionalAudioPeak_);
    lastAdditionalAudioChunkMs_.store(steadyNowMs(), std::memory_order_relaxed);

    std::vector<float> standaloneSamples;
    const int64_t lastPrimaryMs = lastPrimaryAudioChunkMs_.load(std::memory_order_relaxed);
    const int64_t nowMs = steadyNowMs();
    const bool primaryAudioActive = lastPrimaryMs > 0 && (nowMs - lastPrimaryMs) <= kPrimaryAudioActiveWindowMs;

    {
        std::lock_guard<std::mutex> lock(additionalAudioMutex_);
        additionalAudioSampleRate_ = 48000;
        additionalAudioChannels_ = channels;
        for (float sample : normalizedSamples) {
            additionalAudioBuffer_.push_back(sample);
        }
        const size_t kMaxAdditionalAudioSamples = 48000 * channels / 4;
        while (additionalAudioBuffer_.size() > kMaxAdditionalAudioSamples) {
            additionalAudioBuffer_.pop_front();
        }

        if (!primaryAudioActive) {
            size_t take = std::min(normalizedSamples.size(), additionalAudioBuffer_.size());
            take -= take % channels;
            standaloneSamples.reserve(take);
            for (size_t i = 0; i < take; ++i) {
                standaloneSamples.push_back(additionalAudioBuffer_.front());
                additionalAudioBuffer_.pop_front();
            }
        }
    }

    if (!standaloneSamples.empty()) {
        encodeNormalizedAudio(standaloneSamples, chunk.captureTime100ns);
    }
}

void VersusApp::mixAdditionalAudioInto(std::vector<float> &samples, uint32_t sampleRate, uint32_t channels) {
    if (samples.empty() || sampleRate != 48000 || (channels != 2 && channels != 6)) {
        return;
    }

    std::lock_guard<std::mutex> lock(additionalAudioMutex_);
    if (additionalAudioBuffer_.empty() || additionalAudioSampleRate_ != 48000 || additionalAudioChannels_ != channels) {
        return;
    }

    const size_t mixCount = std::min(samples.size(), additionalAudioBuffer_.size());
    for (size_t i = 0; i < mixCount; ++i) {
        samples[i] = samples[i] + additionalAudioBuffer_.front();
        additionalAudioBuffer_.pop_front();
    }
}

void VersusApp::handlePrimaryAudioChunk(versus::audio::StreamChunk &&chunk) {
    if (!live_) {
        return;
    }
    const uint32_t channels = audioOutputChannels_.load() == 6 ? 6 : 2;
    std::vector<float> normalizedSamples = audio::normalizeAudioForOpus(chunk, &primaryAudioResampler_, channels);
    if (normalizedSamples.empty()) {
        return;
    }
    applyAudioGain(normalizedSamples, primaryAudioGain_.load(std::memory_order_relaxed));
    if (primaryAudioMuted_.load(std::memory_order_relaxed)) {
        // Mute the primary source before the mic is mixed in and before the
        // mixed/primary meters, so the control reads as the source's own mute.
        std::fill(normalizedSamples.begin(), normalizedSamples.end(), 0.0f);
    }
    updateAudioLevelMeters(normalizedSamples, primaryAudioLevelRms_, primaryAudioPeak_);
    lastPrimaryAudioChunkMs_.store(steadyNowMs(), std::memory_order_relaxed);
    mixAdditionalAudioInto(normalizedSamples, 48000, channels);

    encodeNormalizedAudio(normalizedSamples, chunk.captureTime100ns);
}

void VersusApp::applyAudioGain(std::vector<float> &samples, float gain) const {
    if (samples.empty()) {
        return;
    }
    gain = std::clamp(gain, 0.0f, 2.0f);
    if (std::abs(gain - 1.0f) < 0.001f) {
        return;
    }
    for (float &sample : samples) {
        sample *= gain;
    }
}

void VersusApp::applyAudioLimiter(std::vector<float> &samples) const {
    if (samples.empty() || !audioLimiterEnabled_.load(std::memory_order_relaxed)) {
        return;
    }

    float peak = 0.0f;
    for (float sample : samples) {
        peak = std::max(peak, std::abs(sample));
    }
    if (peak <= 0.98f) {
        return;
    }

    // Soft-limit first so mixed game+mic transients do not hard clip, then
    // normalize any remaining overs above full scale.
    constexpr float kDrive = 1.35f;
    const float normalizer = std::tanh(kDrive);
    float limitedPeak = 0.0f;
    for (float &sample : samples) {
        sample = std::tanh(sample * kDrive) / normalizer;
        limitedPeak = std::max(limitedPeak, std::abs(sample));
    }
    if (limitedPeak > 1.0f) {
        const float scale = 1.0f / limitedPeak;
        for (float &sample : samples) {
            sample *= scale;
        }
    }
}

void VersusApp::updateAudioLevelMeters(const std::vector<float> &samples,
                                       std::atomic<float> &rmsTarget,
                                       std::atomic<float> &peakTarget) {
    if (samples.empty()) {
        return;
    }

    float peak = 0.0f;
    double sumSquares = 0.0;
    for (float sample : samples) {
        const float absSample = std::abs(sample);
        peak = std::max(peak, absSample);
        sumSquares += static_cast<double>(sample) * static_cast<double>(sample);
    }
    const float rms = static_cast<float>(std::sqrt(sumSquares / static_cast<double>(samples.size())));
    const float prevRms = rmsTarget.load(std::memory_order_relaxed);
    const float smoothedRms = (prevRms * 0.75f) + (rms * 0.25f);
    rmsTarget.store(std::clamp(smoothedRms, 0.0f, 1.0f), std::memory_order_relaxed);

    const float prevPeak = peakTarget.load(std::memory_order_relaxed);
    const float decayedPeak = std::max(peak, prevPeak * 0.90f);
    peakTarget.store(std::clamp(decayedPeak, 0.0f, 1.0f), std::memory_order_relaxed);
}

void VersusApp::encodeNormalizedAudio(std::vector<float> &normalizedSamples, int64_t captureTime100ns) {
    if (!live_ || normalizedSamples.empty()) {
        return;
    }

    // Primary (loopback) and additional (microphone) capture threads can both
    // reach the shared Opus encoder; libopus encoder state is not thread-safe.
    std::lock_guard<std::mutex> encodeLock(audioEncodeMutex_);

    applyAudioLimiter(normalizedSamples);
    updateAudioLevelMeters(normalizedSamples, audioLevelRms_, audioPeak_);
    lastMixedAudioChunkMs_.store(steadyNowMs(), std::memory_order_relaxed);

    constexpr uint32_t kOpusSampleRate = 48000;
    const uint32_t kOpusChannels = audioOutputChannels_.load() == 6 ? 6 : 2;
    const size_t frames = normalizedSamples.size() / kOpusChannels;
    const int64_t approxChunkDuration100ns =
        static_cast<int64_t>(frames) * 10000000LL / static_cast<int64_t>(kOpusSampleRate);
    // Anchor the sample clock to the capture clock, not stream startup or the
    // time a queued packet happens to be sent. Keep device/callback jitter out
    // of individual packets, but re-anchor after a real capture interruption.
    if (captureTime100ns <= 0) {
        captureTime100ns = outputFrameTimestamp100ns(std::chrono::steady_clock::now()) - approxChunkDuration100ns;
    }
    int64_t pts = audioPts100ns_.load();
    if (!pts || std::abs(captureTime100ns - pts) > 500000) {
        pts = captureTime100ns;
        audioPtsFraction_.reset();
    }
    audioPts100ns_.store(pts + audioPtsFraction_.duration100ns(static_cast<uint32_t>(frames)));
    if (auto external = externalOutput_.load(); external && external->usesPcmInput()) {
        if (external->wantsAudio() && !external->sendPcm(normalizedSamples, pts))
            audioSendFailures_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!hasAnyActiveAudioTrack()) {
        return;
    }

    opusEncoder_.encode(normalizedSamples,
                        static_cast<int>(kOpusSampleRate),
                        static_cast<int>(kOpusChannels),
                        pts);
    if (kOpusChannels == 6) {
        // Windows channel slots: L/R/C/LFE/back L/back R. Keep stereo sources
        // at unity when the other four slots are silent, and include every input.
        std::vector<float> fallback(frames * 2);
        for (size_t frame = 0; frame < frames; ++frame) {
            const auto *in = normalizedSamples.data() + frame * 6;
            const float center = .70710678f * in[2] + .5f * in[3];
            fallback[frame * 2] = in[0] + center + .70710678f * in[4];
            fallback[frame * 2 + 1] = in[1] + center + .70710678f * in[5];
        }
        applyAudioLimiter(fallback);
        stereoFallbackEncoder_.encode(fallback, 48000, 2, pts);
    }
    if (pcmAudio_.load(std::memory_order_relaxed)) {
        pcmEncoder_.encode(normalizedSamples, pts, [this](const audio::EncodedAudioPacket &packet) {
            webrtc::EncodedAudioPacket out;
            out.data = packet.data;
            out.pts = packet.pts;
            out.sampleRate = packet.sampleRate;
            out.channels = static_cast<uint16_t>(packet.channels);
            out.pcm = true;
            sendAudioPacketToPeers(out);
        });
    }
}

void VersusApp::setupCallbacks() {
    auto sendOpus = [this](const versus::audio::EncodedAudioPacket &packet) {
        webrtc::EncodedAudioPacket out;
        out.data = packet.data;
        out.pts = packet.pts;
        out.sampleRate = packet.sampleRate;
        out.channels = static_cast<uint16_t>(packet.channels);
        sendAudioPacketToPeers(out);
    };
    opusEncoder_.setPacketCallback(sendOpus);
    stereoFallbackEncoder_.setPacketCallback(sendOpus);
}

bool VersusApp::enqueuePeerCallbackOperation(
    const std::shared_ptr<PeerSession> &peer,
    uint64_t clientTransportGeneration,
    const char *kind,
    GenerationTaggedPeerOperationExecutor::Priority priority,
    GenerationTaggedPeerOperationExecutor::Criticality criticality,
    std::string coalesceKey,
    PeerCallbackOperation operation) {
    if (!peer || !peer->client || clientTransportGeneration == 0 || !operation) {
        return false;
    }
    {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        if (peer->removed ||
            peer->clientTransportGeneration != clientTransportGeneration) {
            return false;
        }
    }

    const std::string operationKind = kind ? kind : "peer-callback";
    std::function<void(const std::string &, uint64_t)> beforeEnqueue;
    {
        std::lock_guard<std::mutex> hookLock(peerCallbackTestHookMutex_);
        beforeEnqueue = beforePeerCallbackEnqueueForTesting_;
    }
    if (beforeEnqueue) {
        beforeEnqueue(operationKind, clientTransportGeneration);
    }

    std::weak_ptr<PeerSession> weakPeer = peer;
    const auto enqueueResult = peerOperationExecutor_.enqueue(
        clientTransportGeneration,
        makePeerKey(peer->uuid, peer->session),
        priority,
        std::move(coalesceKey),
        [weakPeer](uint64_t generation) {
            const auto currentPeer = weakPeer.lock();
            if (!currentPeer) {
                return false;
            }
            std::lock_guard<std::mutex> negotiationLock(currentPeer->negotiationMutex);
            return !currentPeer->removed &&
                currentPeer->clientTransportGeneration == generation;
        },
        [this,
         weakPeer,
         operationKind,
         operation = std::move(operation)](uint64_t generation) {
            const auto currentPeer = weakPeer.lock();
            if (!currentPeer) {
                return;
            }

            // Callback handlers may acquire videoSendMutex, stop capture and
            // join the encode thread, or enter a narrowly scoped peer-client
            // operation themselves. Holding clientOperationMutex around the
            // whole handler would invert the encode path's video->peer order
            // and can deadlock shutdown. Revalidate immediately before dispatch
            // and let each transport operation own its existing narrow lock.
            // A separate callback lease coordinates the validated generation
            // with replacement and async teardown; encode/send paths never
            // acquire it.
            std::lock_guard<std::recursive_mutex> callbackOperationLock(
                currentPeer->callbackOperationMutex);
            if (!currentPeer->client) {
                return;
            }
            {
                std::lock_guard<std::mutex> negotiationLock(
                    currentPeer->negotiationMutex);
                if (currentPeer->removed ||
                    currentPeer->clientTransportGeneration != generation) {
                    return;
                }
            }

            std::function<bool(const std::string &, const std::string &, uint64_t)>
                testOperation;
            {
                std::lock_guard<std::mutex> hookLock(peerCallbackTestHookMutex_);
                testOperation = peerCallbackOperationForTesting_;
            }
            if (testOperation &&
                testOperation(
                    makePeerKey(currentPeer->uuid, currentPeer->session),
                    operationKind,
                    generation)) {
                return;
            }
            operation(currentPeer, generation);
        },
        criticality);
    const bool queued =
        GenerationTaggedPeerOperationExecutor::accepted(enqueueResult);
    const bool overloadEvent =
        enqueueResult == GenerationTaggedPeerOperationExecutor::EnqueueResult::
                             QueuedAfterEvictingOrdinary ||
        enqueueResult == GenerationTaggedPeerOperationExecutor::EnqueueResult::
                             QueuedAfterEvictingCritical ||
        enqueueResult == GenerationTaggedPeerOperationExecutor::EnqueueResult::
                             RejectedOrdinaryCapacity ||
        enqueueResult == GenerationTaggedPeerOperationExecutor::EnqueueResult::
                             RejectedCriticalCapacity;
    if (overloadEvent) {
        const int64_t nowMs = steadyNowMs();
        int64_t lastLogMs =
            lastPeerOperationOverloadLogMs_.load(std::memory_order_relaxed);
        if ((lastLogMs == 0 || nowMs - lastLogMs >= 5000) &&
            lastPeerOperationOverloadLogMs_.compare_exchange_strong(
                lastLogMs,
                nowMs,
                std::memory_order_relaxed,
                std::memory_order_relaxed)) {
            const auto stats = peerOperationExecutor_.stats();
            spdlog::warn(
                "[PeerOperations] Callback queue overload result={} kind={} generation={} peer={}:{} pendingCritical={} pendingOrdinary={} ordinaryDropped={} ordinaryEvicted={} criticalEvicted={} criticalRejected={} criticalCoalesced={}",
                peerOperationEnqueueResultName(enqueueResult),
                operationKind,
                clientTransportGeneration,
                peer->uuid,
                peer->session,
                stats.queuedCritical,
                stats.queuedOrdinary,
                stats.droppedOrdinaryCapacity,
                stats.evictedOrdinaryForCritical,
                stats.evictedCriticalForCritical,
                stats.rejectedCriticalCapacity,
                stats.coalescedCritical);
        }
    }
    return queued;
}

void VersusApp::installPeerOperationCallbacks(
    const std::shared_ptr<PeerSession> &peer) {
    if (!peer || !peer->client) {
        return;
    }
    std::weak_ptr<PeerSession> weakPeer = peer;
    peer->client->setStateCallback(
        [this, weakPeer](webrtc::ConnectionState state,
                         uint64_t clientTransportGeneration) {
            const auto peerPtr = weakPeer.lock();
            if (!peerPtr) {
                return;
            }
            if (state == webrtc::ConnectionState::Disconnected ||
                state == webrtc::ConnectionState::Failed ||
                state == webrtc::ConnectionState::Closed) {
                int64_t expected = 0;
                peerPtr->disconnectedSinceMs.compare_exchange_strong(
                    expected,
                    steadyNowMs(),
                    std::memory_order_relaxed,
                    std::memory_order_relaxed);
            }
            enqueuePeerCallbackOperation(
                peerPtr,
                clientTransportGeneration,
                "connection-state",
                GenerationTaggedPeerOperationExecutor::Priority::Critical,
                connectionStateCriticality(state),
                "connection-state",
                [this, state](const std::shared_ptr<PeerSession> &queuedPeer,
                              uint64_t generation) {
                    handlePeerConnectionState(queuedPeer, state, generation);
                });
        });
    peer->client->setDataMessageCallback(
        [this, weakPeer](const std::string &message,
                         uint64_t clientTransportGeneration) {
            const auto peerPtr = weakPeer.lock();
            if (!peerPtr) {
                return;
            }
            const PeerCallbackSchedule schedule =
                schedulePeerDataMessage(message);
            enqueuePeerCallbackOperation(
                peerPtr,
                clientTransportGeneration,
                "data-message",
                schedule.priority,
                schedule.criticality,
                schedule.coalesceKey,
                [this, message](const std::shared_ptr<PeerSession> &queuedPeer,
                                uint64_t) {
                    queuedPeer->dataChannelOpen.store(true, std::memory_order_relaxed);
                    if (!queuedPeer->initReceived.load(std::memory_order_relaxed) &&
                        queuedPeer->initDeadlineMs.load(std::memory_order_relaxed) <= 0) {
                        const int64_t graceMs = queuedPeer->roomMode
                            ? kRoomInitGracePeriodMs
                            : kDirectInitGracePeriodMs;
                        queuedPeer->initDeadlineMs.store(
                            steadyNowMs() + graceMs,
                            std::memory_order_relaxed);
                    }
                    try {
                        handlePeerDataMessage(queuedPeer, message);
                    } catch (const std::exception &e) {
                        spdlog::warn(
                            "[App] Failed to handle peer data message from {}:{}: {}",
                            queuedPeer->uuid,
                            queuedPeer->session,
                            e.what());
                    } catch (...) {
                        spdlog::warn(
                            "[App] Failed to handle peer data message from {}:{}",
                            queuedPeer->uuid,
                            queuedPeer->session);
                    }
                });
        });
    peer->client->setDataChannelStateCallback(
        [this, weakPeer](bool open, uint64_t clientTransportGeneration) {
            const auto peerPtr = weakPeer.lock();
            if (!peerPtr) {
                return;
            }
            enqueuePeerCallbackOperation(
                peerPtr,
                clientTransportGeneration,
                "datachannel-state",
                GenerationTaggedPeerOperationExecutor::Priority::Critical,
                open
                    ? GenerationTaggedPeerOperationExecutor::Criticality::State
                    : GenerationTaggedPeerOperationExecutor::Criticality::Convergent,
                "datachannel-state",
                [this, open](const std::shared_ptr<PeerSession> &queuedPeer,
                             uint64_t generation) {
                    handlePeerDataChannelState(queuedPeer, open, generation);
                });
        });
}

void VersusApp::handlePeerConnectionState(
    const std::shared_ptr<PeerSession> &peer,
    webrtc::ConnectionState state,
    uint64_t) {
    if (!peer) {
        return;
    }
    const char *stateName = connectionStateName(state);
    peer->lastStateChangeMs.store(steadyNowMs(), std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(peer->diagnosticsMutex);
        peer->lastConnectionState = stateName;
    }
    recordPeerEvent(peer, std::string("connection-state ") + stateName);
    if (state == webrtc::ConnectionState::Connected) {
        webrtc::SelectedIcePath selectedPath = webrtc::SelectedIcePath::Unknown;
        {
            std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
            if (peer->client) {
                selectedPath = peer->client->selectedIcePath();
            }
        }
        {
            std::lock_guard<std::mutex> lock(peer->negotiationMutex);
            peer->transportRetired = false;
            peer->directFailureNoticeEmitted = false;
        }
        peer->disconnectedSinceMs.store(0, std::memory_order_relaxed);
        pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
        lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
        peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
        reservePeerAlphaAdmissionCutoff(peer);
        {
            std::lock_guard<std::mutex> lock(peer->diagnosticsMutex);
            peer->selectedIcePath = webrtc::selectedIcePathName(selectedPath);
        }
        spdlog::info("[WebRTC] Peer connected {}:{} selectedIcePath={}",
                     peer->uuid,
                     peer->session,
                     webrtc::selectedIcePathName(selectedPath));
        return;
    }
    if (state == webrtc::ConnectionState::Disconnected) {
        int64_t expected = 0;
        peer->disconnectedSinceMs.compare_exchange_strong(
            expected,
            steadyNowMs(),
            std::memory_order_relaxed,
            std::memory_order_relaxed);
        spdlog::warn(
            "[WebRTC] Peer connection disconnected {}:{}; keeping session for ICE recovery",
            peer->uuid,
            peer->session);
        return;
    }
    // Closed is libdatachannel's terminal state, not a transient ICE outage.
    // Room guests and direct viewers can close before a final BYE reaches the
    // data callback. Release them immediately instead of holding a dead
    // transport and pacing thread open for 90 s, unless a transport replacement
    // is already pending.
    const bool closeRemovesImmediately =
        (peer->roomMode &&
         peer->roleValid.load(std::memory_order_relaxed) &&
         peer->role.load(std::memory_order_relaxed) == PeerRole::Guest) ||
        !peer->roomMode;
    if (state == webrtc::ConnectionState::Closed && closeRemovesImmediately) {
        bool transitionPending = false;
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            transitionPending = peer->queuedOfferTransition ||
                peer->offerCreationInProgress || peer->answerApplicationInProgress ||
                peer->mediaPlanApplicationInProgress;
        }
        if (!transitionPending) {
            removePeerSession(peer, peer->roomMode ? "closed-room-guest" : "closed-direct-peer");
            return;
        }
    }
    if (state != webrtc::ConnectionState::Failed &&
        state != webrtc::ConnectionState::Closed) {
        return;
    }

    int64_t expected = 0;
    peer->disconnectedSinceMs.compare_exchange_strong(
        expected,
        steadyNowMs(),
        std::memory_order_relaxed,
        std::memory_order_relaxed);
    bool emitDirectFailure = false;
    {
        std::lock_guard<std::mutex> lock(peer->negotiationMutex);
        peer->transportRetired = true;
        if (!peer->directFailureNoticeEmitted) {
            emitDirectFailure = peer->activeIceMode == webrtc::IceMode::StunOnly ||
                peer->activeIceMode == webrtc::IceMode::HostOnly;
            peer->directFailureNoticeEmitted = emitDirectFailure;
        }
    }
    if (emitDirectFailure && !stopRequested_.load(std::memory_order_relaxed)) {
        emitRuntimeEvent(
            "Direct-only ICE failed; TURN was not enabled. Select Auto or Relay only and reconnect.",
            false);
    }
    spdlog::warn("[WebRTC] {} transport {}:{}; retaining logical session for {}ms",
                 state == webrtc::ConnectionState::Failed ? "Failed" : "Closed",
                 peer->uuid,
                 peer->session,
                 kDisconnectedPeerPruneMs);
    runQueuedPeerTransition(peer, "transport-retired");
}

void VersusApp::handlePeerDataChannelState(
    const std::shared_ptr<PeerSession> &peer,
    bool open,
    uint64_t generation) {
    if (!peer) {
        return;
    }
    peer->dataChannelOpen.store(open, std::memory_order_relaxed);
    recordPeerEvent(peer, open ? "datachannel-open" : "datachannel-closed");
    // The generation still names the transport this report belongs to (the caller tags it that way), but
    // the packed-sbs announcement no longer keys on it: the receiver's capability hello is the trigger and
    // a channel open is no longer one. Kept in the signature because the peer-callback executor carries it.
    (void)generation;
    const std::string announceKey = packedAlphaAnnounceKey(peer->uuid, peer->session);
    if (open) {
        peer->disconnectedSinceMs.store(0, std::memory_order_relaxed);
        if (!peer->initReceived.load(std::memory_order_relaxed)) {
            const int64_t graceMs = peer->roomMode
                ? kRoomInitGracePeriodMs
                : kDirectInitGracePeriodMs;
            peer->initDeadlineMs.store(
                steadyNowMs() + graceMs,
                std::memory_order_relaxed);
        }
        sendPeerDataInfo(peer, true);
        applyPeerMediaPlan(peer, "datachannel-open");

        // No packed-sbs announcement here. It is gated on the receiver's capability hello, which arrives
        // on this channel (handlePeerDataMessage): a VDO.Ninja browser peer and a 0.2.82 receiver never
        // send one, so neither is ever told to prepare an alpha renderer - that preparation is the
        // browser-source lag this gate removes (t29/t30). The announcement itself, its token and the
        // per-peer "announced / declined" lines live with the hello handler.
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_packedAlphaAnnounceMutex);
        g_packedAlphaAnnounceTracker.forget(announceKey);
    }
    peer->initDeadlineMs.store(0, std::memory_order_relaxed);
    int64_t expected = 0;
    peer->disconnectedSinceMs.compare_exchange_strong(
        expected,
        steadyNowMs(),
        std::memory_order_relaxed,
        std::memory_order_relaxed);
}

void VersusApp::setupSignalingCallbacks() {
    signaling_.onDisconnected([this]() {
        spdlog::warn("[Signaling] Disconnected");
        if (!live_ || stopRequested_.load()) {
            return;
        }
        startSignalingRecovery();
    });

    signaling_.onError([this](const std::string &error) {
        spdlog::warn("[Signaling] Error: {}", error);
        if (!live_ || stopRequested_.load()) {
            return;
        }
        if (signaling_.isConnected()) {
            spdlog::warn("[Signaling] Ignoring reconnect on non-fatal error while socket remains connected");
            return;
        }
        startSignalingRecovery();
    });

    signaling_.onAlert([this](const std::string &message) {
        const std::string lower = toLowerCopy(message);
        const bool streamIdInUse = isStreamIdInUseAlert(lower);

        if (streamIdInUse) {
            const std::string notify =
                "Stream ID is already in use. Pick a different Stream ID and try again.";
            spdlog::error("[App] {}", notify);
            emitRuntimeEvent(notify, true);

            stopRequested_.store(true);
            reconnecting_.store(false);
            live_ = false;
            pendingGlobalKeyframe_.store(false, std::memory_order_relaxed);
            videoTrackActive_.store(false, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(signalingOpsMutex_);
                signaling_.disconnect();
            }
            clearPeerSessions();
            return;
        }

        if (!message.empty()) {
            emitRuntimeEvent(message, false);
        }
    });

    signaling_.onPeerCleanup([this](const std::string &uuid, const std::string &session) {
        spdlog::info("[Signaling] onPeerCleanup uuid={} session={}", uuid, session);
        std::shared_ptr<PeerSession> peer;
        {
            std::lock_guard<std::mutex> lock(peerSessionsMutex_);
            // VDO.Ninja cleanup/bye is UUID-scoped. A request-side session is
            // only a hint and may name a PeerConnection already replaced.
            peer = findPeerSessionForSignalLocked(uuid, {});
        }
        if (!peer) {
            spdlog::warn("[Signaling] No matching peer for cleanup uuid={} session={}", uuid, session);
            return;
        }
        removePeerSession(peer, "signaling-cleanup");
    });

    signaling_.onIceRestartRequest([this](const std::string &uuid, const std::string &session, const std::string &streamId) {
        spdlog::info("[Signaling] onIceRestartRequest uuid={} session={} streamId={}", uuid, session, streamId);
        std::shared_ptr<PeerSession> peer;
        {
            std::lock_guard<std::mutex> lock(peerSessionsMutex_);
            // VDO.Ninja routes restart controls to the active UUID owner. The
            // supplied session may be stale and must not select the transport.
            peer = findPeerSessionForSignalLocked(uuid, {});
        }
        if (!peer) {
            spdlog::warn("[Signaling] No matching peer for ICE restart uuid={} session={}", uuid, session);
            return;
        }

        peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
        reservePeerAlphaAdmissionCutoff(peer);
        pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
        lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
        if (!sendPeerOffer(peer, "signaling-ice-restart", true)) {
            spdlog::warn("[App] Failed to refresh peer connection from signaling ICE restart {}:{}",
                         peer->uuid,
                         peer->session);
        }
    });

    signaling_.onOfferRequest([this](const std::string &uuid, const std::string &session, const std::string &streamId) {
        spdlog::info("[Signaling] onOfferRequest uuid={} session={} streamId={}", uuid, session, streamId);
        pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
        lastKeyframeSendMs_.store(0, std::memory_order_relaxed);

        std::shared_ptr<PeerSession> existingPeer;
        {
            std::lock_guard<std::mutex> lock(peerSessionsMutex_);
            // offerSDP is UUID-scoped in VDO.Ninja; request-side session values
            // are not publisher identity and cannot create another owner.
            existingPeer = findPeerSessionForSignalLocked(uuid, {});
        }
        if (existingPeer) {
            handleDuplicatePeerOfferRequest(existingPeer, "duplicate-offer-request");
            return;
        }

        // Echo the viewer-supplied session when the play request carries one
        // (VDO.Ninja receivers reply with the session the offer names, and
        // older receivers expect their own value back). Mint only when absent.
        const std::string resolvedSession =
            session.empty() ? generatePeerSessionId() : session;
        const LifecycleStateSnapshot lifecycleState = lifecycleStateSnapshot();
        const std::string resolvedStreamId = lifecycleState.streamId.empty() ? streamId : lifecycleState.streamId;
        const std::string key = uuid;
        auto peer = std::make_shared<PeerSession>();
        peer->uuid = uuid;
        peer->session = resolvedSession;
        peer->activeWireSession = resolvedSession;
        peer->streamId = resolvedStreamId;
        peer->candidateType = "local";
        peer->createdAtMs = steadyNowMs();
        reservePeerAlphaAdmissionCutoff(peer);
        peer->lastStateChangeMs.store(peer->createdAtMs, std::memory_order_relaxed);
        peer->answerReceived = false;
        peer->roomMode = !lifecycleState.room.empty();
        peer->initReceived.store(false, std::memory_order_relaxed);
        peer->roleValid.store(false, std::memory_order_relaxed);
        peer->role.store(PeerRole::Unknown, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> decisionLock(roomQualityDecisionMutex_);
            peer->assignedTier.store(StreamTier::None, std::memory_order_relaxed);
        }
        peer->videoEnabled.store(true, std::memory_order_relaxed);
        peer->audioEnabled.store(true, std::memory_order_relaxed);
        peer->initDeadlineMs.store(0, std::memory_order_relaxed);
        // Publish a stable client pointer with the logical reservation. The
        // object is initialized only after admission, under its operation lock.
        peer->client = std::make_unique<webrtc::WebRtcClient>();

        // Admission and reservation are one map operation. Initialization is
        // intentionally outside the map lock; duplicate requests observe the
        // reserved logical peer and no-op until its first offer is ready.
        std::shared_ptr<PeerSession> racedPeer;
        std::shared_ptr<PeerSession> retiredPeerToEvict;
        bool admitted = false;
        const int maxViewers = maxViewers_.load(std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(peerSessionsMutex_);
            racedPeer = findPeerSessionForSignalLocked(uuid, {});
            if (!racedPeer && hasViewerCapacityLocked(maxViewers)) {
                // Bound total retained zombie sessions so a flapping/hostile client cannot grow
                // peerSessions_ without limit during the 90 s recovery grace window.
                const size_t maxRetainedPeers = maxViewers > 0
                    ? static_cast<size_t>(maxViewers) * 2u
                    : 64u;
                if (peerSessions_.size() >= maxRetainedPeers) {
                    int64_t oldestDisconnectedMs = std::numeric_limits<int64_t>::max();
                    for (const auto &entry : peerSessions_) {
                        const auto &candidate = entry.second;
                        if (!candidate || !isPeerTerminallyRetired(*candidate)) {
                            continue;
                        }
                        const int64_t sinceMs = candidate->disconnectedSinceMs.load(
                            std::memory_order_relaxed);
                        if (sinceMs < oldestDisconnectedMs) {
                            oldestDisconnectedMs = sinceMs;
                            retiredPeerToEvict = candidate;
                        }
                    }
                }
                admitted = peerSessions_.emplace(key, peer).second;
                if (admitted) {
                    int sameUuidOwnerCount = 0;
                    for (const auto &entry : peerSessions_) {
                        if (entry.second && entry.second->uuid == uuid) {
                            ++sameUuidOwnerCount;
                        }
                    }
                    for (const auto &entry : peerSessions_) {
                        if (entry.second && entry.second->uuid == uuid) {
                            const int previous = entry.second->uuidOwnerHighWatermark.load(
                                std::memory_order_relaxed);
                            entry.second->uuidOwnerHighWatermark.store(
                                std::max(previous, sameUuidOwnerCount),
                                std::memory_order_relaxed);
                        }
                    }
                }
                if (!admitted) {
                    const auto it = peerSessions_.find(key);
                    racedPeer = it == peerSessions_.end() ? nullptr : it->second;
                }
            }
        }
        if (retiredPeerToEvict) {
            removePeerSession(retiredPeerToEvict, "retired-peer-cap-eviction");
        }
        if (racedPeer) {
            handleDuplicatePeerOfferRequest(
                racedPeer,
                "concurrent-duplicate-offer-request");
            return;
        }
        if (!admitted) {
            spdlog::warn("[Signaling] Viewer limit reached (max={}); rejecting {}:{}",
                         maxViewers,
                         uuid,
                         resolvedSession);
            return;
        }
        spdlog::info("[Signaling] Assigned publisher-owned wire session for uuid={}: {} requestHint={}",
                     uuid,
                     resolvedSession,
                     session.empty() ? "none" : "ignored");

        // Keep initialization and callback installation serialized with
        // teardown. A cleanup can arrive as soon as the logical peer is
        // reserved.
        std::unique_lock<std::recursive_mutex> initializationLock(peer->clientOperationMutex);
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            if (peer->removed) {
                return;
            }
        }
        webrtc::PeerConfig peerConfig;
        {
            std::lock_guard<std::mutex> lock(iceConfigMutex_);
            peerConfig.iceServers = resolvedIceServers_;
            peerConfig.iceMode = iceMode_;
            peerConfig.turnRegistry = resolvedTurnRegistry_;
        }
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            peer->activeIceMode = peerConfig.iceMode;
        }
        const VideoStateSnapshot videoState = videoStateSnapshot();
        peerConfig.videoCodec = toPeerVideoCodec(videoState.config.codec);
        peerConfig.enableAlphaTrack = usesVp9AlphaTrack(videoState.config);
        // Always negotiate VDO.Ninja's sendChannel so both sides can exchange
        // the standard info handshake, even for direct VP9/alpha viewers.
        peerConfig.enableDataChannel = true;
        // Include media m-lines in the first offer so VDO.Ninja room/slot mode
        // does not need a second negotiation before it can attach the stream.
        // Audio follows the local source: a reserved audio section is sticky
        // once negotiated, so a silent publisher must not reserve one.
        applyInitialMediaSectionsToPeerConfig(peerConfig);
        peerConfig.audioChannels = audioOutputChannels_.load(std::memory_order_relaxed);
        peerConfig.pcmAudio = pcmAudio_.load(std::memory_order_relaxed);
        peerConfig.audioRed = audioRed_.load(std::memory_order_relaxed);
        // Reserve the optional alpha transceiver in the first offer. Adding it
        // behind an already-negotiated data m-line and then rebuilding a fresh
        // libdatachannel transport would reorder the m-lines on ICE recovery.
        // Keep it inactive until opt-in: a silent sendonly track can replace
        // the color track in an ordinary browser viewer's media element.
        peerConfig.reserveAlphaTrack = peerConfig.enableAlphaTrack;
        peerConfig.initialAlpha = false;
        // On-the-wire geometry, not base: these become the H.264 profile-level-id
        // in the offer and the resolution the peer is told it will receive. In
        // packed mode the encoder emits 2W while videoState.hqWidth stays BASE,
        // so advertising hqWidth here would understate the frame - and would
        // pick an H.264 level that cannot carry the macroblock count of a
        // doubled frame.
        peerConfig.videoWidth = std::max(1, packedFrameWidth(videoState.config, videoState.hqWidth));
        peerConfig.packedAlpha =
            videoState.config.alphaPacking == video::AlphaPacking::SideBySideHorizontal;
        peerConfig.videoHeight = std::max(1, packedFrameHeight(videoState.config, videoState.hqHeight));
        peerConfig.videoFps = std::max(1, videoState.config.frameRate);
        // A peer that arrives while pacing is on must inherit it: its client is
        // constructed here and would otherwise have nothing to walk. The codec is
        // not consulted -- the client owns that gate and declines to install a
        // pacer on a chain with no packetizer -- so this layer cannot disagree
        // with the one place that decides.
        applySendPacingToPeerConfig(peerConfig, videoState.config);
        if (!peer->client->initialize(peerConfig, pacerScheduler_)) {
            spdlog::error("[WebRTC] Failed to initialize peer session {}:{}", uuid, resolvedSession);
            removePeerSession(peer, "peer-initialize-failed");
            return;
        }
        // Do not call into WebRtcClient while holding negotiationMutex. Some
        // client operations synchronously invoke callbacks which re-enter the
        // peer's negotiation state.
        const uint64_t initialClientTransportGeneration = peer->client->transportGeneration();
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            peer->clientTransportGeneration = initialClientTransportGeneration;
        }
        recordPeerEvent(peer, "session-created stream=" + resolvedStreamId);

        std::weak_ptr<PeerSession> weakPeer = peer;
        installPeerOperationCallbacks(peer);

        peer->client->setIceCandidateCallback([this, weakPeer](const std::string &candidate,
                                                                const std::string &mid,
                                                                int mlineIndex,
                                                                uint64_t clientTransportGeneration) {
            auto peerPtr = weakPeer.lock();
            if (!peerPtr || candidate.empty()) {
                return;
            }
            bool shouldSend = false;
            std::string uuidLocal;
            std::string sessionLocal;
            std::string typeLocal;
            {
                std::lock_guard<std::mutex> lock(peerPtr->negotiationMutex);
                if (peerPtr->removed ||
                    peerPtr->clientTransportGeneration != clientTransportGeneration) {
                    if (!peerPtr->removed) {
                        recordPeerEvent(peerPtr, "local-candidate-dropped retired-transport-generation");
                    }
                    return;
                }
                // Candidates belong to the ICE transport, not an offer
                // generation: a same-transport renegotiation keeps them valid.
                if (!peerPtr->offerDispatched) {
                    peerPtr->pendingCandidates.push_back({
                        candidate,
                        mid,
                        mlineIndex,
                        clientTransportGeneration});
                    recordPeerEvent(peerPtr, "local-candidate-buffered");
                } else {
                    shouldSend = true;
                    uuidLocal = peerPtr->uuid;
                    sessionLocal = peerPtr->activeWireSession;
                    typeLocal = peerPtr->candidateType;
                }
            }

            const std::string lowerCandidate = toLowerCopy(candidate);
            const bool relayCandidate =
                lowerCandidate.find(" typ relay") != std::string::npos;
            if (!shouldSend) {
                return;
            }

            signaling::SignalCandidate cand;
            cand.uuid = uuidLocal;
            cand.candidate = candidate;
            cand.mid = mid;
            cand.mlineIndex = mlineIndex;
            cand.session = sessionLocal;
            cand.type = typeLocal;
            {
                std::lock_guard<std::mutex> lock(signalingOpsMutex_);
                bool stillCurrent = false;
                {
                    std::lock_guard<std::mutex> negotiationLock(peerPtr->negotiationMutex);
                    stillCurrent = !peerPtr->removed &&
                        peerPtr->clientTransportGeneration == clientTransportGeneration &&
                        peerPtr->activeWireSession == sessionLocal &&
                        peerPtr->offerDispatched;
                }
                if (!stillCurrent) {
                    recordPeerEvent(peerPtr, "local-candidate-dropped superseded-transport");
                    return;
                }
                dispatchPeerCandidateToSignaling(peerPtr, cand, relayCandidate);
            }
        });

        peer->client->setKeyframeRequestCallback([this, weakPeer](uint64_t clientTransportGeneration) {
            auto peerPtr = weakPeer.lock();
            if (!peerPtr) {
                return;
            }
            {
                std::lock_guard<std::mutex> negotiationLock(peerPtr->negotiationMutex);
                if (peerPtr->removed ||
                    peerPtr->clientTransportGeneration != clientTransportGeneration) {
                    return;
                }
            }
            spdlog::info("[App] Browser requested keyframe via PLI/FIR");
            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
            lastKeyframeSendMs_.store(0, std::memory_order_relaxed);

            const int64_t nowMs = steadyNowMs();
            const int64_t windowStartMs = pliWindowStartMs_.load(std::memory_order_relaxed);
            if (windowStartMs == 0 || (nowMs - windowStartMs) > 10000) {
                pliWindowStartMs_.store(nowMs, std::memory_order_relaxed);
                pliWindowCount_.store(1, std::memory_order_relaxed);
                return;
            }

            const int pliCount = pliWindowCount_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (pliCount >= 8) {
                const int64_t lastWarnMs = lastPacketLossWarningMs_.load(std::memory_order_relaxed);
                if ((lastWarnMs == 0) || ((nowMs - lastWarnMs) > 15000)) {
                    lastPacketLossWarningMs_.store(nowMs, std::memory_order_relaxed);
                    emitRuntimeEvent(
                        "High packet-loss recovery detected. Consider lowering bitrate/resolution or reducing concurrent viewers.",
                        false);
                }
                pliWindowStartMs_.store(nowMs, std::memory_order_relaxed);
                pliWindowCount_.store(0, std::memory_order_relaxed);
            }
        });

        if (!peer->roomMode) {
            applyPeerInitState(peer, true, PeerRole::Viewer, true, true);
            peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
            reservePeerAlphaAdmissionCutoff(peer);
            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
            lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
        }

        {
            std::lock_guard<std::mutex> lock(peer->negotiationMutex);
            peer->sessionInitializing = false;
        }
        initializationLock.unlock();

        if (!sendPeerOffer(peer, "bootstrap")) {
            return;
        }
    });

    signaling_.onOffer([this](const signaling::SignalOffer &offer) {
        spdlog::warn("[Signaling] Unexpected incoming offer uuid={} session={} (publisher mode)",
                     offer.uuid,
                     offer.session);
    });

    signaling_.onAnswer([this](const signaling::SignalAnswer &answer) {
        spdlog::info("[Signaling] onAnswer uuid={} session={}", answer.uuid, answer.session);

        std::shared_ptr<PeerSession> peer;
        std::string routedWireSession = answer.session;
        {
            std::lock_guard<std::mutex> lock(peerSessionsMutex_);
            peer = findPeerSessionForSignalLocked(answer.uuid, answer.session);
            if (!peer) {
                const auto activePeer = findPeerSessionForSignalLocked(answer.uuid, {});
                if (activePeer && !answer.session.empty()) {
                    spdlog::warn(
                        "[Signaling] Rejecting stale-session answer before SDP routing uuid={} session={}",
                        answer.uuid,
                        answer.session);
                    recordPeerEvent(activePeer, "answer-ignored stale-wire-session");
                } else {
                    spdlog::warn("[Signaling] No matching peer for answer uuid={} session={}",
                                 answer.uuid,
                                 answer.session);
                }
                return;
            }
            if (answer.session.empty()) {
                std::lock_guard<std::mutex> negotiationLock(
                    peer->negotiationMutex);
                routedWireSession = peer->activeWireSession;
                if (peer->removed || routedWireSession.empty() ||
                    routedWireSession != peer->session) {
                    const std::string answerSdpSha256 =
                        detail::sha256Hex(answer.sdp);
                    spdlog::warn(
                        "[Signaling] Rejecting publisher WebSocket answer reason=missing-session uuid={} source=signaling-wss receivedSession=missing activeSession={} answerSdpSha256={}",
                        answer.uuid,
                        routedWireSession,
                        answerSdpSha256);
                    recordPeerEvent(
                        peer,
                        "answer-ignored missing-wire-session sha256=" +
                            answerSdpSha256);
                    return;
                }
            }
        }

        // A sessionless initial response is retained for VDO.Ninja
        // compatibility, but bind it to the exact wire session observed above
        // so a concurrent transport rotation cannot retarget it.
        applyPeerAnswer(peer, answer.sdp, "signaling-wss", routedWireSession);
    });

    signaling_.onCandidate([this](const signaling::SignalCandidate &cand) {
        if (cand.candidate.empty()) {
            return;
        }

        std::shared_ptr<PeerSession> peer;
        signaling::SignalCandidate routedCandidate = cand;
        {
            std::lock_guard<std::mutex> lock(peerSessionsMutex_);
            peer = findPeerSessionForSignalLocked(cand.uuid, cand.session);
            if (peer && cand.session.empty()) {
                std::lock_guard<std::mutex> negotiationLock(
                    peer->negotiationMutex);
                routedCandidate.session = peer->activeWireSession;
                if (peer->removed || routedCandidate.session.empty() ||
                    routedCandidate.session != peer->session) {
                    const std::string candidateSha256 =
                        detail::sha256Hex(cand.candidate);
                    spdlog::warn(
                        "[Signaling] Rejecting publisher WebSocket remote ICE candidate reason=missing-session uuid={} source=signaling-wss receivedSession=missing activeSession={} candidateSha256={}",
                        cand.uuid,
                        routedCandidate.session,
                        candidateSha256);
                    recordPeerEvent(
                        peer,
                        "remote-candidate-dropped missing-wire-session sha256=" +
                            candidateSha256);
                    return;
                }
            }
            if (!peer || !peer->client) {
                const auto activePeer = findPeerSessionForSignalLocked(cand.uuid, {});
                if (activePeer && !cand.session.empty()) {
                    std::string activeWireSession;
                    {
                        std::lock_guard<std::mutex> negotiationLock(
                            activePeer->negotiationMutex);
                        activeWireSession = activePeer->activeWireSession;
                    }
                    const std::string candidateSha256 =
                        detail::sha256Hex(cand.candidate);
                    spdlog::warn(
                        "[Signaling] Rejecting stale-session remote ICE candidate before content routing uuid={} session={} activeSession={} source=signaling-wss sha256={}",
                        cand.uuid,
                        cand.session,
                        activeWireSession,
                        candidateSha256);
                    recordPeerEvent(
                        activePeer,
                        "remote-candidate-dropped stale-wire-session sha256=" +
                            candidateSha256);
                    return;
                }
                queuePendingRemoteCandidateLocked(routedCandidate, steadyNowMs());
                return;
            }
        }

        // As with answers, attaching the observed initial wire session closes
        // the validation-to-routing race if the transport rotates now.
        handlePeerRemoteCandidate(peer, routedCandidate, "signaling");
    });
}

bool VersusApp::isControlMessageAuthorized(const std::shared_ptr<PeerSession> &peer, const std::string &token) const {
    // The peer role is deliberately not consulted: a room peer asserts its own
    // role over its data channel, so a Director flag here is attacker-supplied.
    (void)peer;
    return app::isRemoteControlAuthorized(remoteControlEnabled_.load(std::memory_order_relaxed),
                                          token,
                                          lifecycleStateSnapshot().remoteControlToken);
}

bool VersusApp::applyRuntimeVideoControl(int bitrateKbps,
                                         int &width,
                                         int &height,
                                         int fps,
                                         bool vdoScaleResolutionRequest,
                                         bool vdoScaleResolutionCover) {
    if (bitrateKbps <= 0 && width <= 0 && height <= 0 && fps <= 0) {
        return true;
    }

    std::lock_guard<std::mutex> controlLock(runtimeVideoControlMutex_);
    // Declare before lock so the retired pipeline is destroyed after unlocking.
    std::unique_ptr<video::VideoEncoder> replacement;
    std::unique_lock<std::mutex> lock(videoSendMutex_);
    auto nextConfig = videoConfig_;
    const int requestedWidth = width;
    const int requestedHeight = height;

    const bool bitrateRequested = bitrateKbps > 0;
    if (bitrateRequested) {
        const int clamped = std::clamp(bitrateKbps, 250, 100000);
        nextConfig.bitrate = clamped;
        nextConfig.minBitrate = std::max(250, clamped / 2);
        nextConfig.maxBitrate = clamped;
    }

    const bool hasResolutionRequest = width > 0 || height > 0;
    if (hasResolutionRequest) {
        int captureWidth = lastCaptureWidth_;
        int captureHeight = lastCaptureHeight_;
        {
            const auto cachedFrame = getCachedVideoFrame();
            if (cachedFrame && cachedFrame->width > 0 && cachedFrame->height > 0) {
                captureWidth = cachedFrame->width;
                captureHeight = cachedFrame->height;
            }
        }
        if (captureWidth > 0 && captureHeight > 0 &&
            (captureWidth != lastCaptureWidth_ || captureHeight != lastCaptureHeight_)) {
            lastCaptureWidth_ = captureWidth;
            lastCaptureHeight_ = captureHeight;
            lastCaptureResizeMs_ = steadyNowMs();
        }

        const int aspectWidth = std::max(2, ((captureWidth > 0 ? captureWidth : videoConfig_.width) & ~1));
        const int aspectHeight = std::max(2, ((captureHeight > 0 ? captureHeight : videoConfig_.height) & ~1));
        const bool vdoRequestAtOrAboveCurrent =
            vdoScaleResolutionRequest &&
            (requestedWidth <= 0 || requestedWidth >= videoConfig_.width) &&
            (requestedHeight <= 0 || requestedHeight >= videoConfig_.height);
        const CompletedResolution resolvedResolution =
            vdoRequestAtOrAboveCurrent
                ? CompletedResolution{videoConfig_.width, videoConfig_.height}
                : (vdoScaleResolutionRequest
                       ? completeVdoScaleResolutionRequest(width,
                                                           height,
                                                           vdoScaleResolutionCover,
                                                           aspectWidth,
                                                           aspectHeight)
                       : completeResolutionRequest(width, height, aspectWidth, aspectHeight));
        if (resolvedResolution.width <= 0 || resolvedResolution.height <= 0) {
            return false;
        }
        nextConfig.width = resolvedResolution.width;
        nextConfig.height = resolvedResolution.height;
        // Never upscale. `aspectWidth`/`aspectHeight` above are the CAPTURE
        // geometry, and encoding above it invents no detail while costing bitrate
        // and encode time this pipeline is short of. It is also what makes the
        // packed frame and the encoder's configured geometry agree: a request
        // larger than the capture would otherwise produce a frame the NV12
        // passthrough guard refuses on every frame, which is zero bitrate rather
        // than a soft failure.
        //
        // The ceiling check that follows this block reads nextConfig, so it is
        // then necessarily taken against the SCALED base - a 2560-wide capture at
        // a 1920 output packs to 3840 and fits H.264 NVENC, where the capture
        // base would pack to 5120 and be refused for a configuration that works.
        if (nextConfig.width > aspectWidth || nextConfig.height > aspectHeight) {
            spdlog::warn(
                "[App] Requested output {}x{} exceeds the capture {}x{}; encoding at the capture "
                "size instead. Upscaling would invent no detail and the encoder cannot resample "
                "a packed frame.",
                nextConfig.width,
                nextConfig.height,
                aspectWidth,
                aspectHeight);
            nextConfig.width = aspectWidth;
            nextConfig.height = aspectHeight;
        }
        // The packed frame is scaled to this base before the pack, so the frame
        // and the encoder agree even when the capture is larger than the output.
        if (nextConfig.width != aspectWidth || nextConfig.height != aspectHeight) {
            spdlog::info(
                "[App] Output base {}x{} differs from the capture {}x{}; the fused pass scales and "
                "letterboxes before the pack",
                nextConfig.width,
                nextConfig.height,
                aspectWidth,
                aspectHeight);
        }
        // F105: re-evaluate the encoder ceiling against the base that is actually
        // in force, because the startup check ran before any capture geometry
        // existed. With outputBase = min(requested, capture) the real output can
        // only be SMALLER than the request, so that check was never optimistic -
        // it could only be too strict. Left uncorrected it would warn against a
        // configuration that works, and a warning that can be false is one users
        // learn to ignore.
        {
            const int packedOutputWidth = packedFrameWidth(nextConfig, nextConfig.width);
            const bool outputFits = packedGeometryFitsEncoder(
                packedOutputWidth, packedFrameHeight(nextConfig, nextConfig.height), nextConfig.codec);
            const bool reducedFromRequest =
                nextConfig.width < resolvedResolution.width || nextConfig.height < resolvedResolution.height;
            if (!outputFits) {
                // A capture-time claim, not a startup one: this is the geometry in
                // force, not a size that was asked for.
                spdlog::warn("[App] At the output in force: {}", packedGeometryErrorText(nextConfig));
                emitRuntimeEvent(packedGeometryErrorText(nextConfig), false);
            } else if (reducedFromRequest) {
                spdlog::info(
                    "[App] The {}x{} request is reduced to {}x{} by the capture {}x{}; the packed "
                    "{}x{} fits, so any earlier warning about the requested size does not apply",
                    resolvedResolution.width,
                    resolvedResolution.height,
                    nextConfig.width,
                    nextConfig.height,
                    aspectWidth,
                    aspectHeight,
                    packedOutputWidth,
                    packedFrameHeight(nextConfig, nextConfig.height));
            }
        }
        if (vdoRequestAtOrAboveCurrent) {
            spdlog::info("[App] Ignoring VDO runtime resolution request {}x{} cover={} because current output is already {}x{}",
                         requestedWidth,
                         requestedHeight,
                         vdoScaleResolutionCover,
                         nextConfig.width,
                         nextConfig.height);
        } else if (vdoScaleResolutionRequest) {
            spdlog::info("[App] Resolved VDO runtime resolution request {}x{} cover={} using source {}x{} -> {}x{}",
                         requestedWidth,
                         requestedHeight,
                         vdoScaleResolutionCover,
                         aspectWidth,
                         aspectHeight,
                         nextConfig.width,
                         nextConfig.height);
        } else if (requestedWidth <= 0 || requestedHeight <= 0) {
            spdlog::info("[App] Completed partial runtime resolution request {}x{} using aspect {}x{} -> {}x{}",
                         requestedWidth,
                         requestedHeight,
                         aspectWidth,
                         aspectHeight,
                         nextConfig.width,
                         nextConfig.height);
        }
    }
    if (fps > 0) {
        nextConfig.frameRate = std::clamp(fps, 10, 120);
        if (activeVideoSourceMode_.load(std::memory_order_acquire) == VideoSourceMode::Camera) {
            const int camCap = activeCameraFpsCapLocked();
            if (camCap > 0 && nextConfig.frameRate > camCap) {
                spdlog::info(
                    "[App] Capping runtime FPS request from {} to {} to match camera capture rate ({:.2f} fps)",
                    nextConfig.frameRate,
                    camCap,
                    cameraCapture_.activeFps());
                nextConfig.frameRate = camCap;
            }
        }
        nextConfig.gopSize = nextConfig.frameRate;
    }

    const bool bitrateChanged = nextConfig.bitrate != videoConfig_.bitrate;
    const bool resolutionChanged = nextConfig.width != videoConfig_.width || nextConfig.height != videoConfig_.height;
    const bool fpsChanged = nextConfig.frameRate != videoConfig_.frameRate;
    const bool requiresReinit = resolutionChanged || fpsChanged;

    if (!capturing_) {
        videoConfig_ = nextConfig;
        activeHqWidth_ = std::max(2, nextConfig.width & ~1);
        activeHqHeight_ = std::max(2, nextConfig.height & ~1);
        hqAspectLocked_ = false;
        publishVideoStateSnapshotLocked();
        if (hasResolutionRequest) {
            width = videoConfig_.width;
            height = videoConfig_.height;
        }
        // Released before the walk: reapplySendPacingRate takes the peer map lock
        // and then each peer's clientOperationMutex, and holding videoSendMutex_
        // across that would invert with the encode path's video -> peer order.
        lock.unlock();
        reapplySendPacingRate();
        return true;
    }

    if (!bitrateChanged && !resolutionChanged && !fpsChanged) {
        if (hasResolutionRequest) {
            width = videoConfig_.width;
            height = videoConfig_.height;
        }
        return true;
    }

    // A runtime resolution change can push the packed width past what the
    // selected encoder accepts. Refuse the change before touching the running
    // encoder, so the stream that is already working keeps working instead of
    // being shut down for a reconfigure that cannot succeed.
    if (requiresReinit &&
        !packedGeometryFitsEncoder(packedFrameWidth(nextConfig, nextConfig.width),
                                   packedFrameHeight(nextConfig, nextConfig.height),
                                   nextConfig.codec)) {
        const std::string geometryError = packedGeometryErrorText(nextConfig);
        if (nextConfig.explicitEncoderSelection) {
            spdlog::error("[App] {}", geometryError);
            emitRuntimeEvent(geometryError, true);
            return false;
        }
        spdlog::warn("[App] {}", geometryError);
    }

    const auto previousConfig = videoConfig_;
    const auto activeEncoder = videoEncoder_.activeEncoderName();
    const bool prepareReplacement =
        !usesVp9AlphaTrack(previousConfig) &&
        previousConfig.codec == video::VideoCodec::H264 &&
        (activeEncoder == "FFmpeg h264_qsv" || activeEncoder == "FFmpeg h264_nvenc");
    if (prepareReplacement) {
        const auto revision = videoEncoder_.configurationRevision();
        auto nextPrimaryConfig = primaryEncoderConfigForActiveSource(nextConfig);
        if (!nextPrimaryConfig.explicitEncoderSelection) {
            if (activeEncoder == "FFmpeg h264_qsv") {
                nextPrimaryConfig.preferredHardware = video::HardwareEncoder::QuickSync;
            } else if (activeEncoder == "FFmpeg h264_nvenc") {
                nextPrimaryConfig.preferredHardware = video::HardwareEncoder::NVENC;
            }
        }
        replacement = std::make_unique<video::VideoEncoder>();
        // The replacement takes the packed surface too: the hand-off is a property
        // of the packer this process owns, and the pipeline being replaced on an
        // encoder switch must not silently fall back to host bytes.
        replacement->adoptD3D11Device(gpuPacker_.available() ? gpuPacker_.device() : nullptr);
        spdlog::info("[App] Preparing runtime encoder replacement while streaming: {}x{} @{}fps {}kbps",
                     nextConfig.width, nextConfig.height, nextConfig.frameRate, nextConfig.bitrate);
        lock.unlock();
        const auto preparationFrame = getCachedVideoFrame();
        const bool prime = preparationFrame && !preparationFrame->data.empty() &&
            nextPrimaryConfig.bFrames == 0 && nextPrimaryConfig.ffmpegOptions.empty();
        detail::FrameTrace::instance().record("prepare-start", nullptr, 0);
        const bool ready = replacement->initialize(nextPrimaryConfig, prime ? preparationFrame.get() : nullptr);
        detail::FrameTrace::instance().record("prepare-ready", nullptr, ready ? 1 : 0);
        lock.lock();
        if (!ready || !capturing_ || videoConfig_ != previousConfig ||
            videoEncoder_.configurationRevision() != revision) {
            spdlog::warn("[App] Runtime encoder replacement {}. Keeping current pipeline",
                         ready ? "became stale during preparation" : "failed preparation");
            return false;
        }
        // Only a successfully checked pipeline with isolated preparation may take over. Its old
        // counterpart is retired after releasing videoSendMutex_, so process
        // drain/termination cannot pause the new output worker.
        videoEncoder_.swapPipeline(*replacement);
        detail::FrameTrace::instance().record("handover", nullptr, 0);
        activeHqWidth_ = std::max(2, nextConfig.width & ~1);
        activeHqHeight_ = std::max(2, nextConfig.height & ~1);
        lastHqReconfigureMs_ = steadyNowMs();
        hqAspectLocked_ = false;
        pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
        spdlog::info("[App] Runtime encoder replacement committed");
    } else if (requiresReinit) {
        spdlog::info("[App] Applying runtime video reconfigure: {}x{} @{}fps {}kbps",
                     nextConfig.width,
                     nextConfig.height,
                     nextConfig.frameRate,
                     nextConfig.bitrate);
        videoEncoder_.shutdown();
        const auto previousPrimaryConfig = primaryEncoderConfigForActiveSource(previousConfig);
        const auto nextPrimaryConfig = primaryEncoderConfigForActiveSource(nextConfig);
        if (!videoEncoder_.initialize(nextPrimaryConfig)) {
            spdlog::error("[App] Failed runtime reconfigure; restoring previous encoder config");
            if (!videoEncoder_.initialize(previousPrimaryConfig)) {
                spdlog::error("[App] Failed to restore previous encoder config after runtime reconfigure failure");
            } else {
                activeHqWidth_ = std::max(2, previousConfig.width & ~1);
                activeHqHeight_ = std::max(2, previousConfig.height & ~1);
                hqAspectLocked_ = false;
                publishVideoStateSnapshotLocked();
            }
            return false;
        }
        activeHqWidth_ = std::max(2, nextConfig.width & ~1);
        activeHqHeight_ = std::max(2, nextConfig.height & ~1);
        lastHqReconfigureMs_ = steadyNowMs();
        hqAspectLocked_ = false;
    } else if (bitrateChanged) {
        spdlog::info("[App] Applying runtime bitrate update: {} kbps", nextConfig.bitrate);
        videoEncoder_.setBitrate(nextConfig.bitrate);
    }

    if (usesVp9AlphaTrack(nextConfig) && requiresReinit) {
        clearAlphaEncodeQueues();
        {
            std::lock_guard<std::mutex> alphaLock(alphaEncoderMutex_);
            videoEncoderAlpha_.shutdown();
            if (!videoEncoderAlpha_.initialize(alphaVideoEncoderConfig(nextConfig))) {
                spdlog::warn("[App] VP9 alpha encoder reconfigure failed; continuing without alpha channel");
                nextConfig.enableAlpha = false;
                videoEncoderAlpha_.shutdown();
            }
        }
        clearAlphaEncodeQueues();
    } else if (usesVp9AlphaTrack(nextConfig) && bitrateChanged) {
        const video::EncoderConfig alphaConfig = alphaVideoEncoderConfig(nextConfig);
        spdlog::info("[App] Queuing VP9 alpha bitrate update: {} kbps", alphaConfig.bitrate);
        queueAlphaEncoderReconfigure(alphaConfig);
    } else if (!usesVp9AlphaTrack(nextConfig)) {
        clearAlphaEncodeQueues();
        {
            std::lock_guard<std::mutex> alphaLock(alphaEncoderMutex_);
            videoEncoderAlpha_.shutdown();
        }
        clearAlphaEncodeQueues();
    }

    const bool roomQualityRoutingChanged =
        usesVp9AlphaTrack(videoConfig_) != usesVp9AlphaTrack(nextConfig);
    videoConfig_ = nextConfig;
    if (fpsChanged && spoutCapture_.isCapturing()) {
        spoutCapture_.setFrameRate(nextConfig.frameRate);
    }
    if (fpsChanged && windowCapture_.isCapturing()) {
        windowCapture_.setFrameRate(nextConfig.frameRate);
    }
    if (roomQualityRoutingChanged) {
        updateRoomQualityDecisionForCodecLocked();
    }
    publishVideoStateSnapshotLocked();
    if (hasResolutionRequest || bitrateRequested) {
        pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
        lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
    }
    if (hasResolutionRequest) {
        width = videoConfig_.width;
        height = videoConfig_.height;
    }
    // A runtime bitrate change is exactly the mid-session change the pacer's rate
    // has to follow: nextConfig.bitrate/maxBitrate above are what the pacer's
    // budget is derived from. Unlocked first, because the walk takes the peer map
    // lock and then each peer's clientOperationMutex; see the other call sites.
    lock.unlock();
    reapplySendPacingRate();
    return true;
}

bool VersusApp::applyRuntimeAudioControl(int bitrateKbps) {
    std::lock_guard<std::mutex> encodeLock(audioEncodeMutex_);
    const int targetKbps = bitrateKbps <= 0
        ? configuredAudioBitrateKbps_.load(std::memory_order_relaxed)
        : std::clamp(bitrateKbps, 6, 510);

    if (!capturing_) {
        audioEncoderBitrateKbps_.store(targetKbps, std::memory_order_relaxed);
        return true;
    }

    if (!opusEncoder_.setBitrate(targetKbps)) {
        return false;
    }
    if (audioOutputChannels_.load() == 6 &&
        !stereoFallbackEncoder_.setBitrate(stereoFallbackBitrateKbps(targetKbps))) {
        return false;
    }

    audioEncoderBitrateKbps_.store(targetKbps, std::memory_order_relaxed);
    spdlog::info("[App] Applying runtime audio bitrate update: {} kbps", targetKbps);
    return true;
}

RoomQualityDecision VersusApp::syncRoomQualityDecision() {
    std::function<void()> beforeDecisionCommit;
    {
        std::lock_guard<std::mutex> hookLock(roomQualitySyncTestHookMutex_);
        beforeDecisionCommit = beforeRoomQualityDecisionCommitForTesting_;
    }
    bool enteredCodecUnavailable = false;
    video::VideoCodec committedCodec = video::VideoCodec::H264;
    uint64_t committedGeneration = 0;
    RoomQualityDecision next;
    {
        // Room-quality transitions serialize behind the video path. The nested
        // order is video -> lifecycle snapshot -> decision -> peer sessions.
        std::lock_guard<std::mutex> videoLock(videoSendMutex_);
        const LifecycleStateSnapshot lifecycleState = lifecycleStateSnapshot();
        const bool requested = lifecycleState.startOptions.roomModeLqEnabled;
        committedCodec = videoConfig_.codec;

        if (beforeDecisionCommit) {
            beforeDecisionCommit();
        }

        next = commitRoomQualityDecisionLocked(
            lifecycleState.room,
            requested,
            &enteredCodecUnavailable,
            &committedGeneration);
        if (!next.effective) {
            shutdownLqEncoderLocked();
        }
    }

    emitRoomQualityCodecUnavailable({
        enteredCodecUnavailable,
        committedCodec,
        committedGeneration});
    return next;
}

RoomQualityDecision VersusApp::commitRoomQualityDecisionLocked(
    const std::string &activeRoom,
    bool requested,
    bool *enteredCodecUnavailable,
    uint64_t *committedGeneration) {
    // The caller owns videoSendMutex_. Keep the authoritative codec, decision,
    // alpha routing, and cached peer tiers coherent until that lock is released.
    const bool roomMode = !activeRoom.empty();
    const video::VideoCodec codec = videoConfig_.codec;
    const RoomQualityDecision next = resolveRoomQualityDecision(
        roomMode,
        requested,
        codec == video::VideoCodec::H264);

    bool entered = false;
    {
        std::lock_guard<std::mutex> decisionLock(roomQualityDecisionMutex_);
        entered =
            next.reason == RoomQualityReason::CodecNotH264 &&
            (roomQualityState_.decision.reason != RoomQualityReason::CodecNotH264 ||
             roomQualityState_.codec != codec);
        ++roomQualityState_.generation;
        roomQualityState_.activeRoom = activeRoom;
        roomQualityState_.roomMode = roomMode;
        roomQualityState_.codec = codec;
        roomQualityState_.alphaWorkflowEnabled = usesVp9AlphaTrack(videoConfig_);
        roomQualityState_.decision = next;
        refreshRoomQualityPeerTiersLocked(next);
        if (committedGeneration) {
            *committedGeneration = roomQualityState_.generation;
        }
    }

    if (enteredCodecUnavailable) {
        *enteredCodecUnavailable = entered;
    }
    return next;
}

RoomQualityDecision VersusApp::updateRoomQualityDecisionForCodecLocked(
    bool *enteredCodecUnavailable,
    uint64_t *committedGeneration) {
    // Caller owns videoSendMutex_; lifecycle is a short inner snapshot.
    const LifecycleStateSnapshot lifecycleState = lifecycleStateSnapshot();
    const RoomQualityDecision next = commitRoomQualityDecisionLocked(
        lifecycleState.room,
        lifecycleState.startOptions.roomModeLqEnabled,
        enteredCodecUnavailable,
        committedGeneration);
    if (!next.effective) {
        shutdownLqEncoderLocked();
    }
    return next;
}

RoomQualityDecision VersusApp::roomQualityDecisionSnapshot() const {
    std::lock_guard<std::mutex> lock(roomQualityDecisionMutex_);
    return roomQualityState_.decision;
}

bool VersusApp::lqRoutingAllowedLocked(
    const RoomQualityDecision &decision) const {
    // Caller owns videoSendMutex_ then roomQualityDecisionMutex_. This is the
    // single admission predicate for both routing and the LQ encoder backend.
    return decision.effective &&
        videoConfig_.codec == video::VideoCodec::H264 &&
        roomQualityState_.codec == video::VideoCodec::H264 &&
        videoConfig_.codec == roomQualityState_.codec;
}

StreamTier VersusApp::roomQualityPeerTierLocked(
    const std::shared_ptr<PeerSession> &peer,
    const RoomQualityDecision &decision,
    bool lqRoutingAllowed) const {
    if (!peer) {
        return StreamTier::None;
    }
    const StreamTier policyTier = assignStreamTier(
        peer->roomMode,
        decision.effective && lqRoutingAllowed,
        peer->roleValid.load(std::memory_order_relaxed),
        peer->role.load(std::memory_order_relaxed));
    const bool alphaReceiverNeedsHq =
        roomQualityState_.alphaWorkflowEnabled &&
        peer->alphaAllowed.load(std::memory_order_relaxed);
    return selectEffectiveStreamTier(policyTier, alphaReceiverNeedsHq);
}

void VersusApp::refreshRoomQualityPeerTiersLocked(
    const RoomQualityDecision &decision) {
    // Caller owns videoSendMutex_ and roomQualityDecisionMutex_.
    const bool lqRoutingAllowed = lqRoutingAllowedLocked(decision);
    std::lock_guard<std::mutex> peersLock(peerSessionsMutex_);
    for (const auto &entry : peerSessions_) {
        const auto &peer = entry.second;
        if (!peer) {
            continue;
        }
        peer->assignedTier.store(
            roomQualityPeerTierLocked(peer, decision, lqRoutingAllowed),
            std::memory_order_relaxed);
    }
}

void VersusApp::emitRoomQualityCodecUnavailable(
    const RoomQualityWarningTicket &ticket) {
    if (!ticket.pending) {
        return;
    }
    {
        std::lock_guard<std::mutex> decisionLock(roomQualityDecisionMutex_);
        if (roomQualityState_.generation != ticket.generation ||
            roomQualityState_.activeRoom.empty() ||
            roomQualityState_.codec != ticket.codec ||
            roomQualityState_.decision.reason != RoomQualityReason::CodecNotH264) {
            return;
        }
    }
    emitRuntimeEvent(
        std::string("Room Quality is unavailable with ") +
            videoCodecName(ticket.codec) +
            "; continuing HQ-only without changing the selected codec or alpha workflow.",
        false);
}

VersusApp::RoomQualityWarningTicket VersusApp::transitionRoomQualityLifecycle(
    const StartOptions *activationOptions,
    const std::string &sessionSalt) {
    std::function<void()> duringLifecycleMutation;
    std::function<void()> afterLifecycleMutation;
    {
        std::lock_guard<std::mutex> hookLock(roomQualityArchitectureTestHookMutex_);
        duringLifecycleMutation = duringRoomQualityLifecycleMutationForTesting_;
        afterLifecycleMutation = afterRoomQualityLifecycleMutationForTesting_;
    }

    RoomQualityWarningTicket warning;
    RoomQualityDecision next;
    {
        std::unique_lock<std::mutex> videoLock(videoSendMutex_);
        {
            std::unique_lock<std::mutex> lifecycleLock(lifecycleStateMutex_);
            if (activationOptions) {
                startOptions_ = *activationOptions;
                room_ = activationOptions->room;
                password_ = activationOptions->password;
                salt_ = sessionSalt;
                remoteControlToken_ = activationOptions->remoteControlToken;
            } else {
                room_.clear();
                startOptions_.room.clear();
            }
            if (duringLifecycleMutation) {
                duringLifecycleMutation();
            }

            next = commitRoomQualityDecisionLocked(
                room_,
                startOptions_.roomModeLqEnabled,
                &warning.pending,
                &warning.generation);
            warning.codec = videoConfig_.codec;
        }
        if (!next.effective) {
            shutdownLqEncoderLocked();
        }
    }

    if (afterLifecycleMutation) {
        afterLifecycleMutation();
    }
    return warning;
}

void VersusApp::applyPeerInitState(const std::shared_ptr<PeerSession> &peer,
                                   bool roleValid,
                                   PeerRole role,
                                   bool videoEnabled,
                                   bool audioEnabled) {
    if (!peer) {
        return;
    }
    std::lock_guard<std::recursive_mutex> initLock(peer->initStateMutex);

    peer->roleValid.store(roleValid, std::memory_order_relaxed);
    peer->role.store(role, std::memory_order_relaxed);
    peer->videoEnabled.store(videoEnabled, std::memory_order_relaxed);
    peer->audioEnabled.store(audioEnabled, std::memory_order_relaxed);

    if (peer->roomMode) {
        const bool initReady = roleValid;
        StreamTier tier = StreamTier::None;
        {
            std::unique_lock<std::mutex> videoLock(videoSendMutex_, std::try_to_lock);
            std::lock_guard<std::mutex> decisionLock(roomQualityDecisionMutex_);
            const bool lqAllowed = videoLock.owns_lock()
                ? lqRoutingAllowedLocked(roomQualityState_.decision)
                : (roomQualityState_.decision.effective &&
                   roomQualityState_.codec == video::VideoCodec::H264 &&
                   videoStateSnapshot().config.codec == video::VideoCodec::H264);
            tier = roomQualityPeerTierLocked(
                peer,
                roomQualityState_.decision,
                lqAllowed);
            peer->assignedTier.store(tier, std::memory_order_relaxed);
        }
        peer->initReceived.store(initReady, std::memory_order_relaxed);
        if (initReady) {
            peer->initDeadlineMs.store(0, std::memory_order_relaxed);
        }
        spdlog::info("[App] Peer init {}:{} roomMode=1 role={} roleValid={} tier={} video={} audio={}",
                     peer->uuid,
                     peer->session,
                     peerRoleName(role),
                     roleValid,
                     streamTierName(tier),
                     videoEnabled,
                     audioEnabled);
        recordPeerEvent(peer, std::string("peer-init room role=") + peerRoleName(role) +
                                  " tier=" + streamTierName(tier));
        return;
    }

    peer->initReceived.store(true, std::memory_order_relaxed);
    peer->assignedTier.store(StreamTier::HQ, std::memory_order_relaxed);
    peer->initDeadlineMs.store(0, std::memory_order_relaxed);
    spdlog::info("[App] Peer init {}:{} roomMode=0 role={} roleValid={} tier=hq video={} audio={}",
                 peer->uuid,
                 peer->session,
                 peerRoleName(role),
                 roleValid,
                 videoEnabled,
                 audioEnabled);
    recordPeerEvent(peer, std::string("peer-init direct role=") + peerRoleName(role) + " tier=hq");
}

bool VersusApp::applyPeerInitFallbackIfPending(const std::shared_ptr<PeerSession> &peer,
                                               bool videoEnabled,
                                               bool audioEnabled) {
    if (!peer) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> initLock(peer->initStateMutex);
    if (peer->initReceived.load(std::memory_order_relaxed)) {
        return false;
    }
    applyPeerInitState(peer, true, PeerRole::Viewer, videoEnabled, audioEnabled);
    return true;
}

void VersusApp::pruneTimedOutPeerInits(int64_t nowMs) {
    std::vector<std::shared_ptr<PeerSession>> expired;
    std::vector<std::shared_ptr<PeerSession>> disconnected;
    std::vector<std::shared_ptr<PeerSession>> unanswered;
    {
        std::lock_guard<std::mutex> lock(peerSessionsMutex_);
        for (const auto &entry : peerSessions_) {
            const auto &peer = entry.second;
            if (!peer) {
                continue;
            }
            const int64_t disconnectedSinceMs = peer->disconnectedSinceMs.load(std::memory_order_relaxed);
            if (disconnectedSinceMs > 0 && (nowMs - disconnectedSinceMs) >= kDisconnectedPeerPruneMs) {
                disconnected.push_back(peer);
                continue;
            }
            if (disconnectedSinceMs == 0 && (nowMs - peer->createdAtMs) >= kDisconnectedPeerPruneMs) {
                std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
                if (!peer->removed && !peer->sessionInitializing && !peer->offerCreationInProgress &&
                    peer->activeOfferGeneration > 0 && peer->answeredOfferGeneration == 0) {
                    unanswered.push_back(peer);
                    continue;
                }
            }
            if (peer->initReceived.load(std::memory_order_relaxed)) {
                continue;
            }
            const int64_t deadlineMs = peer->initDeadlineMs.load(std::memory_order_relaxed);
            if (deadlineMs <= 0 || nowMs < deadlineMs) {
                continue;
            }
            expired.push_back(peer);
        }
    }

    for (const auto &peer : disconnected) {
        const int64_t disconnectedSinceMs = peer->disconnectedSinceMs.load(std::memory_order_relaxed);
        if (disconnectedSinceMs <= 0 || (nowMs - disconnectedSinceMs) < kDisconnectedPeerPruneMs) {
            continue;
        }
        spdlog::info("[WebRTC] Pruning stale disconnected peer {}:{} after {}ms",
                     peer->uuid,
                     peer->session,
                     nowMs - disconnectedSinceMs);
        removePeerSession(peer, "stale-disconnected-prune");
    }

    for (const auto &peer : unanswered) {
        bool stillUnanswered = false;
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            stillUnanswered = !peer->removed && !peer->sessionInitializing &&
                !peer->offerCreationInProgress && peer->activeOfferGeneration > 0 &&
                peer->answeredOfferGeneration == 0;
        }
        if (!stillUnanswered) {
            continue;
        }
        spdlog::info("[WebRTC] Pruning unanswered peer {}:{} after {}ms",
                     peer->uuid,
                     peer->session,
                     nowMs - peer->createdAtMs);
        removePeerSession(peer, "unanswered-offer-timeout");
    }

    for (const auto &peer : expired) {
        if (peer->initReceived.load(std::memory_order_relaxed)) {
            continue;
        }
        peer->initDeadlineMs.store(0, std::memory_order_relaxed);
        const bool dataChannelOpen =
            peer->dataChannelOpen.load(std::memory_order_relaxed) ||
            (peer->client && peer->client->isDataChannelOpen());
        if (!dataChannelOpen) {
            continue;
        }
        peer->dataChannelOpen.store(true, std::memory_order_relaxed);

        if (!peer->roomMode && peer->sawPeerInfoMessage.load(std::memory_order_relaxed)) {
            // A real info heartbeat is already in flight for this direct peer.
            // Let that path own initialization/capability negotiation instead
            // of racing it with the timeout fallback.
            continue;
        }

        if (!applyPeerInitFallbackIfPending(peer, true, true)) {
            continue;
        }
        if (peer->roomMode) {
            const StreamTier fallbackTier = peer->assignedTier.load(std::memory_order_relaxed);
            spdlog::info("[App] Implicit room init fallback {}:{} -> viewer/{}",
                         peer->uuid,
                         peer->session,
                         streamTierName(fallbackTier));
        } else {
            // Direct viewers that never send control metadata fall back to viewer/HQ after the grace window.
            spdlog::info("[App] Implicit direct init fallback {}:{} -> viewer/hq",
                         peer->uuid,
                         peer->session);
        }
        applyPeerMediaPlan(peer, peer->roomMode ? "room-init-fallback" : "direct-init-fallback");
        sendPeerDataInfo(peer, true);
    }
}

bool VersusApp::ensureLqEncoderInitializedLocked() {
    bool lqRoutingAllowed = false;
    {
        std::lock_guard<std::mutex> decisionLock(roomQualityDecisionMutex_);
        lqRoutingAllowed = lqRoutingAllowedLocked(roomQualityState_.decision);
    }
    if (!lqRoutingAllowed) {
        shutdownLqEncoderLocked();
        return false;
    }
    if (lqEncoderInitialized_.load(std::memory_order_relaxed)) {
        return true;
    }
    std::function<bool()> beforeLqInitialize;
    {
        std::lock_guard<std::mutex> hookLock(roomQualityArchitectureTestHookMutex_);
        beforeLqInitialize = beforeLqEncoderInitializeForTesting_;
    }
    if (beforeLqInitialize && !beforeLqInitialize()) {
        return false;
    }

    const video::EncoderConfig lqConfig =
        lqVideoEncoderConfig(videoConfig_, kLqWidth, kLqHeight, kLqFps, kLqBitrateKbps);

    if (!videoEncoderLq_.initialize(lqConfig)) {
        spdlog::error("[App] Failed to initialize LQ encoder");
        return false;
    }

    lqEncoderInitialized_.store(true, std::memory_order_relaxed);
    lastLqFrameSlot_ = std::numeric_limits<int64_t>::min();
    publishVideoStateSnapshotLocked();
    spdlog::info("[App] LQ encoder active: {} ({}x{}@{} {}kbps)",
                 videoEncoderLq_.activeEncoderName(),
                 kLqWidth,
                 kLqHeight,
                 kLqFps,
                 kLqBitrateKbps);
    return true;
}

void VersusApp::shutdownLqEncoderLocked() {
    lastLqFrameSlot_ = std::numeric_limits<int64_t>::min();
    if (!lqEncoderInitialized_.load(std::memory_order_relaxed)) {
        return;
    }
    videoEncoderLq_.shutdown();
    lqEncoderInitialized_.store(false, std::memory_order_relaxed);
    publishVideoStateSnapshotLocked();
}

void VersusApp::sendPeerDataInfo(const std::shared_ptr<PeerSession> &peer, bool includeMiniStats) {
    if (!peer || !peer->client || !peer->client->isDataChannelOpen()) {
        return;
    }

    std::lock_guard<std::mutex> infoSendLock(peer->dataInfoSendMutex);
    if (!peer->client || !peer->client->isDataChannelOpen()) {
        return;
    }

    const LifecycleStateSnapshot lifecycleState = lifecycleStateSnapshot();
    const PeerRole peerRole = peer->role.load(std::memory_order_relaxed);
    const bool roleValid = peer->roleValid.load(std::memory_order_relaxed);
    const bool initReceived = peer->initReceived.load(std::memory_order_relaxed);
    const bool videoEnabled = peer->videoEnabled.load(std::memory_order_relaxed);
    const bool audioEnabled = peer->audioEnabled.load(std::memory_order_relaxed);
    const VideoStateSnapshot videoState = videoStateSnapshot();
    const int requestedVideoBitrate = peer->requestedVideoBitrateKbps.load(std::memory_order_relaxed);
    RoomQualityDecision roomQuality;
    StreamTier assignedTier = StreamTier::None;
    bool alphaReceiverUsesHq = false;
    {
        std::lock_guard<std::mutex> decisionLock(roomQualityDecisionMutex_);
        roomQuality = roomQualityState_.decision;
        const bool lqRoutingAllowed =
            roomQuality.effective &&
            videoState.config.codec == video::VideoCodec::H264 &&
            roomQualityState_.codec == video::VideoCodec::H264;
        const StreamTier policyTier = assignStreamTier(
            peer->roomMode,
            roomQuality.effective,
            roleValid,
            peerRole);
        assignedTier = roomQualityPeerTierLocked(
            peer,
            roomQuality,
            lqRoutingAllowed);
        alphaReceiverUsesHq =
            videoEnabled &&
            policyTier == StreamTier::LQ &&
            assignedTier == StreamTier::HQ;
        peer->assignedTier.store(assignedTier, std::memory_order_relaxed);
    }

    const bool peerWantsLq = assignedTier == StreamTier::LQ;
    const int effectiveBitrate =
        alphaReceiverUsesHq
            ? videoState.config.bitrate
            : (requestedVideoBitrate > 0
                   ? requestedVideoBitrate
                   : (peerWantsLq ? kLqBitrateKbps : videoState.config.bitrate));
    const int effectiveWidth = peerWantsLq ? kLqWidth : videoState.hqWidth;
    const int effectiveHeight = peerWantsLq ? kLqHeight : videoState.hqHeight;
    // What the receiver decodes, which in packed mode is not what the state
    // above holds: every state field stays BASE and packing doubles the width
    // on the wire only. The LQ tier is a separate H.264 stream that never
    // packs, so it reports its own (already effective) dimensions.
    const int reportedWidth = peerWantsLq
        ? effectiveWidth
        : packedFrameWidth(videoState.config, effectiveWidth);
    const int reportedHeight = peerWantsLq
        ? effectiveHeight
        : packedFrameHeight(videoState.config, effectiveHeight);
    const int effectiveFps = peerWantsLq ? kLqFps : videoState.config.frameRate;
    const StreamMetrics streamMetrics = buildStreamMetricsSnapshot(false);
    const double aggregateVideoKbps = streamMetrics.videoBitrateKbps;
    const double aggregateAudioKbps = streamMetrics.audioBitrateKbps;
    const double sentFps = streamMetrics.frameRate;

    nlohmann::json msg;
    nlohmann::json info;

    info["label"] = lifecycleState.startOptions.label;
    info["version"] = publisherVersionTag();
    info["maxviewers_url"] = maxViewers_.load(std::memory_order_relaxed);
    info["quality_url"] = effectiveBitrate;
    info["width_url"] = reportedWidth;
    info["height_url"] = reportedHeight;
    info["fps_url"] = effectiveFps;
    info["video_init_width"] = reportedWidth;
    info["video_init_height"] = reportedHeight;
    info["video_init_frameRate"] = effectiveFps;
    info["codec_url"] = peerWantsLq ? "H.264" : videoCodecName(videoState.config.codec);
    if (peerWantsLq) {
        info["video_encoder"] = videoState.lqEncoderInitialized
            ? videoState.lqEncoderName
            : "LQ-CPU-H264";
        info["video_codec"] = "H.264";
        info["hardware_encoder"] = false;
    } else {
        info["video_encoder"] = videoState.encoderName;
        info["video_codec"] = videoState.codecName;
        info["video_encoder_input_format"] = videoState.encoderInputFormat;
        info["hardware_encoder"] = videoState.hardwareEncoder;
    }
    info["room_init"] = !lifecycleState.room.empty();
    info["room_init_received"] = initReceived;
    info["broadcast_mode"] = true;
    info["remote"] = remoteControlEnabled_.load(std::memory_order_relaxed);
    info["allowdrawing"] = false;
    info["obs_control"] = false;
    info["screenShareState"] = false;
    info["video_muted_init"] = !videoEnabled;
    info["muted"] = !audioEnabled;
    info["proaudio_init"] = false;
    info["assigned_role"] = peerRoleName(peerRole);
    info["assigned_tier"] = streamTierName(assignedTier);
    info["room_quality_requested"] = roomQuality.requested;
    info["room_quality_effective"] = roomQuality.effective;
    info["room_quality_reason"] = roomQualityReasonName(roomQuality.reason);
    info["requested_video_bitrate_kbps"] = requestedVideoBitrate;
    info["requested_audio_bitrate_kbps"] = peer->requestedAudioBitrateKbps.load(std::memory_order_relaxed);
    info["audio_source"] = audioSourceModeName(lifecycleState.audioSourceMode);
    const bool additionalMicrophoneActive =
        lifecycleState.includeMicrophone &&
        lifecycleState.audioSourceMode != AudioSourceMode::DefaultMicrophone &&
        lifecycleState.activeMicrophoneSourceName != "none";
    info["include_microphone"] = additionalMicrophoneActive;
    info["additional_audio_source"] = additionalMicrophoneActive
        ? lifecycleState.activeMicrophoneSourceName
        : "none";
    info["resolution"] = resolutionLabel(reportedWidth, reportedHeight);
    info["video_bitrate_kbps"] = aggregateVideoKbps;
    info["audio_bitrate_kbps"] = aggregateAudioKbps;
    info["nacks_per_second"] = 0;
    info["sent_fps"] = sentFps;
    info["video_bytes_sent"] = videoBytesSent_.load(std::memory_order_relaxed);
    info["audio_bytes_sent"] = audioBytesSent_.load(std::memory_order_relaxed);
    info["video_frames_dropped"] = streamMetrics.videoFramesDropped;
    info["video_frames_dropped_expired_slot"] = streamMetrics.videoFramesDroppedExpiredSlot;
    info["round_trip_time_ms"] = streamMetrics.roundTripTimeMs
        ? nlohmann::json(*streamMetrics.roundTripTimeMs)
        : nlohmann::json(nullptr);
    info["dropped_frame_rate"] = streamMetrics.droppedFrameRate;
    if (!peer->peerLabel.empty()) {
        info["peer_label"] = peer->peerLabel;
    }
    if (!peer->systemApp.empty()) {
        info["system_app"] = peer->systemApp;
    }
    if (!peer->systemVersion.empty()) {
        info["system_version"] = peer->systemVersion;
    }
    if (!peer->systemPlatform.empty()) {
        info["system_platform"] = peer->systemPlatform;
    }
    if (!peer->systemBrowser.empty()) {
        info["system_browser"] = peer->systemBrowser;
    }
    if (usesVp9AlphaTrack(videoState.config)) {
        info["alpha_send"] = "vp9-dualtrack-v1";
        info["alpha_active"] = peer->alphaAllowed.load(std::memory_order_relaxed);
    }
    if (includeMiniStats) {
        const PeerCounts counts = collectPeerCounts();
        const int roomOnlyTier =
            roomQuality.effective &&
                counts.roomGuests > 0 &&
                counts.roomScenes == 0 &&
                counts.roomNonGuestViewers == 0 &&
                counts.hq == 0
                ? 2
                : 0;
        info["room_only_tier"] = roomOnlyTier;
        nlohmann::json miniInfo;
        miniInfo["out"] = {
            {"c", counts.total},
            {"peers", counts.total},
            {"hq_peers", counts.hq},
            {"lq_peers", counts.lq},
            {"active_video", counts.activeVideo},
            {"active_audio", counts.activeAudio},
            {"kbps", aggregateVideoKbps + aggregateAudioKbps},
            {"video_kbps", aggregateVideoKbps},
            {"audio_kbps", aggregateAudioKbps},
            {"fps", sentFps},
            {"width", reportedWidth},
            {"height", reportedHeight},
            {"codec", peerWantsLq ? "H.264" : videoCodecName(videoState.config.codec)}};
        miniInfo["rot"] = roomOnlyTier;
        msg["miniInfo"] = miniInfo;
    }

    msg["info"] = info;
    peer->client->sendDataMessage(msg.dump());
}

void VersusApp::sendPeerRemoteStats(const std::shared_ptr<PeerSession> &peer) {
    if (!peer || !peer->client || !peer->client->isDataChannelOpen()) {
        return;
    }

    const LifecycleStateSnapshot lifecycleState = lifecycleStateSnapshot();
    int width = lastSentWidth_.load(std::memory_order_relaxed);
    int height = lastSentHeight_.load(std::memory_order_relaxed);
    const VideoStateSnapshot videoState = videoStateSnapshot();
    if (width <= 0 || height <= 0) {
        // Same quantity as lastSentWidth_/Height_ above: what went on the wire.
        width = packedFrameWidth(videoState.config, videoState.hqWidth);
        height = packedFrameHeight(videoState.config, videoState.hqHeight);
    }

    const StreamMetrics streamMetrics = buildStreamMetricsSnapshot(false);
    const double aggregateVideoKbps = streamMetrics.videoBitrateKbps;
    const double aggregateAudioKbps = streamMetrics.audioBitrateKbps;
    const PeerCounts counts = collectPeerCounts();
    const RoomQualityDecision roomQuality = roomQualityDecisionSnapshot();
    const int roomOnlyTier =
        roomQuality.effective &&
                counts.roomGuests > 0 &&
                counts.roomScenes == 0 &&
                counts.roomNonGuestViewers == 0 &&
                counts.hq == 0
            ? 2
            : 0;

    nlohmann::json stats;
    stats["label"] = lifecycleState.startOptions.label.empty()
        ? "Spout Put"
        : lifecycleState.startOptions.label;
    stats["video_bitrate_kbps"] = aggregateVideoKbps;
    stats["audio_bitrate_kbps"] = aggregateAudioKbps;
    stats["available_outgoing_bitrate_kbps"] = videoState.config.bitrate;
    stats["nacks_per_second"] = 0;
    stats["resolution"] = resolutionLabel(width, height);
    stats["video_encoder"] = videoState.encoderName;
    stats["video_codec"] = videoState.codecName;
    stats["video_encoder_input_format"] = videoState.encoderInputFormat;
    stats["fps"] = streamMetrics.frameRate;
    stats["video_frames_dropped"] = streamMetrics.videoFramesDropped;
    stats["video_frames_dropped_expired_slot"] = streamMetrics.videoFramesDroppedExpiredSlot;
    stats["round_trip_time_ms"] = streamMetrics.roundTripTimeMs
        ? nlohmann::json(*streamMetrics.roundTripTimeMs)
        : nlohmann::json(nullptr);
    stats["dropped_frame_rate"] = streamMetrics.droppedFrameRate;
    stats["room_only_tier"] = roomOnlyTier;
    stats["room_quality_requested"] = roomQuality.requested;
    stats["room_quality_effective"] = roomQuality.effective;
    stats["room_quality_reason"] = roomQualityReasonName(roomQuality.reason);
    stats["peers"] = counts.total;
    stats["active_video"] = counts.activeVideo;
    stats["active_audio"] = counts.activeAudio;

    const std::string key = lifecycleState.streamId.empty()
        ? std::string("game-capture")
        : lifecycleState.streamId;
    nlohmann::json msg;
    msg["remoteStats"][key] = stats;
    peer->client->sendDataMessage(msg.dump());
}

void VersusApp::sendPeerAudioOptions(const std::shared_ptr<PeerSession> &peer) {
    if (!peer || !peer->client || !peer->client->isDataChannelOpen()) {
        return;
    }

    const LifecycleStateSnapshot lifecycleState = lifecycleStateSnapshot();
    nlohmann::json options = nlohmann::json::array();
    if (lifecycleState.audioSourceMode != AudioSourceMode::None || lifecycleState.includeMicrophone) {
        std::string microphoneLabel = lifecycleState.activeMicrophoneSourceName;
        std::string microphoneDeviceId = lifecycleState.microphoneDeviceId;
        if (microphoneLabel == "default-microphone" ||
            microphoneLabel == "selected-microphone" ||
            microphoneLabel.empty()) {
            const auto devices = microphoneAudioCapture_.GetInputDevices();
            for (const auto &device : devices) {
                if ((!microphoneDeviceId.empty() && device.id == microphoneDeviceId) ||
                    (microphoneDeviceId.empty() && device.isDefault)) {
                    microphoneLabel = device.name.empty() ? std::string("Microphone/input device") : device.name;
                    microphoneDeviceId = device.id;
                    break;
                }
            }
            if (microphoneLabel == "default-microphone" || microphoneLabel.empty()) {
                microphoneLabel = "Default microphone/input";
            } else if (microphoneLabel == "selected-microphone") {
                microphoneLabel = "Selected microphone/input";
            }
        }

        std::string label;
        switch (lifecycleState.audioSourceMode) {
            case AudioSourceMode::SelectedWindow:
                label = "Selected window/app audio";
                break;
            case AudioSourceMode::DefaultOutput:
                label = "Default system output";
                break;
            case AudioSourceMode::CommunicationsOutput:
                label = "Communications output";
                break;
            case AudioSourceMode::DefaultMicrophone:
                label = microphoneLabel;
                break;
            case AudioSourceMode::None:
            default:
                label = lifecycleState.includeMicrophone ? microphoneLabel : "";
                break;
        }
        if (lifecycleState.includeMicrophone &&
            lifecycleState.audioSourceMode != AudioSourceMode::DefaultMicrophone &&
            lifecycleState.audioSourceMode != AudioSourceMode::None) {
            label += " + " + microphoneLabel;
        }

        nlohmann::json track;
        track["trackLabel"] = label.empty() ? "Spout Put audio" : label;
        track["deviceId"] = microphoneDeviceId.empty() ? "game-capture-audio" : microphoneDeviceId;
        track["audioConstraints"] = nlohmann::json::object();
        track["currentAudioConstraints"] = {
            {"sampleRate", 48000},
            {"channelCount", audioOutputChannels_.load(std::memory_order_relaxed)}
        };
        track["equalizer"] = false;
        track["lowcut"] = false;
        track["subGain"] = false;
        track["gating"] = false;
        track["compressor"] = false;
        track["micDelay"] = false;
        track["micPanning"] = false;
        options.push_back(std::move(track));
    }

    nlohmann::json msg;
    msg["UUID"] = peer->uuid;
    msg["audioOptions"] = options;
    peer->client->sendDataMessage(msg.dump());
}

void VersusApp::sendPeerVideoOptions(const std::shared_ptr<PeerSession> &peer) {
    if (!peer || !peer->client || !peer->client->isDataChannelOpen()) {
        return;
    }

    const VideoStateSnapshot videoState = videoStateSnapshot();
    const int width = std::max(2, videoState.hqWidth);
    const int height = std::max(2, videoState.hqHeight);
    const int fps = std::max(1, videoState.config.frameRate);

    nlohmann::json options;
    options["trackLabel"] = "Spout Put window";
    options["currentCameraConstraints"] = {
        {"width", width},
        {"height", height},
        {"frameRate", fps}
    };
    options["cameraConstraints"] = {
        {"width", integerRange(160, std::max(3840, width), 2)},
        {"height", integerRange(90, std::max(2160, height), 2)},
        {"frameRate", integerRange(1, std::max(120, fps), 1)}
    };

    nlohmann::json msg;
    msg["UUID"] = peer->uuid;
    msg["videoOptions"] = options;
    peer->client->sendDataMessage(msg.dump());
}

void VersusApp::sendPeerMediaDevices(const std::shared_ptr<PeerSession> &peer) {
    if (!peer || !peer->client || !peer->client->isDataChannelOpen()) {
        return;
    }

    const LifecycleStateSnapshot lifecycleState = lifecycleStateSnapshot();
    const std::string selectedWindowId = lifecycleState.selectedWindowId;
    nlohmann::json devices = nlohmann::json::array();
    devices.push_back({
        {"deviceId", selectedWindowId.empty() ? "game-capture-window" : selectedWindowId},
        {"kind", "videoinput"},
        {"label", "Spout Put window"},
        {"groupId", "game-capture"}
    });

    const bool microphoneAvailable =
        lifecycleState.audioSourceMode == AudioSourceMode::DefaultMicrophone ||
        lifecycleState.includeMicrophone;
    if (microphoneAvailable) {
        const auto inputDevices = microphoneAudioCapture_.GetInputDevices();
        for (const auto &device : inputDevices) {
            devices.push_back({
                {"deviceId", device.id.empty() ? "default" : device.id},
                {"kind", "audioinput"},
                {"label", device.name.empty() ? "Microphone/input device" : device.name},
                {"groupId", device.isDefault ? "default-audioinput" : "audioinput"}
            });
        }
    }

    nlohmann::json msg;
    msg["UUID"] = peer->uuid;
    msg["mediaDevices"] = devices;
    peer->client->sendDataMessage(msg.dump());
}

void VersusApp::sendPeerConnectionMap(
    const std::shared_ptr<PeerSession> &requestingPeer,
    const nlohmann::json &request,
    bool authorized) {
    if (!requestingPeer || !requestingPeer->client ||
        !requestingPeer->client->isDataChannelOpen()) {
        return;
    }

    const LifecycleStateSnapshot lifecycleState = lifecycleStateSnapshot();
    const std::string sourceStreamId = lifecycleState.streamId.empty()
        ? std::string("game-capture")
        : lifecycleState.streamId;
    const std::string sourceLabel = lifecycleState.startOptions.label.empty()
        ? sourceStreamId
        : lifecycleState.startOptions.label;
    const bool microphoneAvailable =
        lifecycleState.audioSourceMode == AudioSourceMode::DefaultMicrophone ||
        lifecycleState.includeMicrophone;

    nlohmann::json connectionMap;
    connectionMap["status"] = authorized ? "ok" : "rejected";
    connectionMap["uuid"] = sourceStreamId;
    connectionMap["streamID"] = sourceStreamId;
    connectionMap["label"] = sourceLabel;
    connectionMap["browser"] = std::string("Spout Put ") + APP_VERSION;
    connectionMap["runtime"] = {
        {"name", "Spout Put Native Qt"},
        {"version", APP_VERSION},
#if defined(_WIN32)
        {"platform", "Windows"}
#else
        {"platform", "Unknown"}
#endif
    };
    connectionMap["source"] = {
        {"streamID", sourceStreamId},
        {"type", videoSourceModeName(lifecycleState.videoSourceMode)},
        {"label", sourceLabel},
        {"sourceId", lifecycleState.selectedWindowId},
        {"capturing", capturing_.load(std::memory_order_relaxed)}
    };
    // The UUID carried in the request identifies the requested guest from the
    // director's side. The peer UUID here is the director identity as observed
    // by Spout Put, which is what VDO.Ninja uses to join this edge back to
    // the director node.
    connectionMap["requesterUUID"] = requestingPeer->uuid;
    if (request.contains("meshRequestId")) {
        connectionMap["meshRequestId"] = request["meshRequestId"];
    }

    connectionMap["capabilities"] = {
        {"videoTrack", true},
        {"audioTrack", lifecycleState.audioSourceMode != AudioSourceMode::None ||
                           lifecycleState.includeMicrophone},
        {"microphone", microphoneAvailable},
        {"whip", false},
        {"whipRestart", false},
        {"recoveryActions", nlohmann::json::array({"refreshConnection", "refreshAll"})}
    };
    connectionMap["whip"] = {
        {"active", false},
        {"restartSupported", false}
    };
    connectionMap["connections"] = nlohmann::json::array();

    if (!authorized) {
        connectionMap["reason"] = "unauthorized";
        connectionMap["message"] = "Connection diagnostics are only available to the room director.";
        requestingPeer->rejectedControlCount.fetch_add(1, std::memory_order_relaxed);
        recordPeerEvent(requestingPeer, "rejected-control getConnectionMap");
    } else {
        std::vector<std::shared_ptr<PeerSession>> peers;
        {
            std::lock_guard<std::mutex> lock(peerSessionsMutex_);
            peers.reserve(peerSessions_.size());
            for (const auto &entry : peerSessions_) {
                if (entry.second) {
                    peers.push_back(entry.second);
                }
            }
        }

        for (const auto &peer : peers) {
            if (!peer) {
                continue;
            }

            webrtc::ConnectionState state = webrtc::ConnectionState::Disconnected;
            webrtc::SelectedIcePath selectedPath = webrtc::SelectedIcePath::Unknown;
            bool activeVideoTrack = false;
            bool activeAudioTrack = false;
            {
                std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
                if (peer->client) {
                    state = peer->client->connectionState();
                    selectedPath = peer->client->selectedIcePath();
                    activeVideoTrack = peer->client->hasActiveVideoTrack();
                    activeAudioTrack = peer->client->hasActiveAudioTrack();
                }
            }

            const char *candidateType = "unknown";
            switch (selectedPath) {
                case webrtc::SelectedIcePath::Host:
                    candidateType = "host";
                    break;
                case webrtc::SelectedIcePath::Stun:
                    candidateType = "srflx";
                    break;
                case webrtc::SelectedIcePath::TurnRelay:
                    candidateType = "relay";
                    break;
                case webrtc::SelectedIcePath::Unknown:
                default:
                    break;
            }

            nlohmann::json connection = {
                {"peerUUID", peer->uuid},
                {"peerStreamID", peer->uuid},
                {"direction", "outgoing"},
                {"state", connectionStateName(state)},
                {"iceState", connectionStateName(state)},
                {"candidateType", candidateType},
                {"icePath", webrtc::selectedIcePathName(selectedPath)},
                {"transport", "webrtc"},
                {"bandwidth", -1},
                {"audioEnabled", peer->audioEnabled.load(std::memory_order_relaxed) &&
                                     activeAudioTrack},
                {"videoEnabled", peer->videoEnabled.load(std::memory_order_relaxed) &&
                                     activeVideoTrack},
                {"bytesSent", peer->videoBytesSent.load(std::memory_order_relaxed) +
                                  peer->audioBytesSent.load(std::memory_order_relaxed)},
                {"bytesReceived", 0},
                {"videoBytesSent", peer->videoBytesSent.load(std::memory_order_relaxed)},
                {"videoFramesSent", peer->videoFramesSent.load(std::memory_order_relaxed)},
                {"audioBytesSent", peer->audioBytesSent.load(std::memory_order_relaxed)},
                {"audioPacketsSent", peer->audioPacketsSent.load(std::memory_order_relaxed)},
                {"receiveTrafficSupported", false},
                {"nackCount", 0},
                {"pliCount", 0}
            };
            connectionMap["connections"].push_back(std::move(connection));
        }
    }

    nlohmann::json response;
    response["connectionMap"] = std::move(connectionMap);
    if (request.contains("meshRequestId")) {
        response["meshRequestId"] = request["meshRequestId"];
    }
    if (!authorized) {
        response["rejected"] = "getConnectionMap";
        response["reason"] = "unauthorized";
        response["message"] = "Connection diagnostics are only available to the room director.";
    }

    const bool sent = requestingPeer->client->sendDataMessage(response.dump());
    if (sent) {
        spdlog::info("[App] Sent source-specific connection map to {}:{} source={} status={}",
                     requestingPeer->uuid,
                     requestingPeer->session,
                     sourceStreamId,
                     authorized ? "ok" : "rejected");
    } else {
        spdlog::warn("[App] Failed to send connection map to {}:{} source={} status={}",
                     requestingPeer->uuid,
                     requestingPeer->session,
                     sourceStreamId,
                     authorized ? "ok" : "rejected");
    }
}

void VersusApp::sendPeerMediaDeviceChange(const std::shared_ptr<PeerSession> &peer,
                                          const char *kind,
                                          bool ok,
                                          const std::string &deviceId,
                                          const std::string &error) {
    if (!peer || !peer->client || !peer->client->isDataChannelOpen()) {
        return;
    }

    nlohmann::json msg;
    msg["UUID"] = peer->uuid;
    msg["mediaDeviceChange"] = {
        {"kind", kind ? kind : "unknown"},
        {"ok", ok},
        {"deviceId", deviceId.empty() ? nlohmann::json(false) : nlohmann::json(deviceId)},
        {"error", error.empty() ? nlohmann::json(false) : nlohmann::json(error)}
    };
    if (!ok) {
        if (kind && std::string(kind) == "camera") {
            msg["rejected"] = "changeCamera";
        } else if (kind && std::string(kind) == "microphone") {
            msg["rejected"] = "changeMicrophone";
        } else if (kind && std::string(kind) == "speaker") {
            msg["rejected"] = "changeSpeaker";
        }
        msg["reason"] = "unsupported";
        msg["message"] = error.empty() ? "Device change is not supported by Spout Put." : error;
    }
    peer->client->sendDataMessage(msg.dump());
}

void VersusApp::handlePeerDataMessage(const std::shared_ptr<PeerSession> &peer, const std::string &message) {
    if (!peer) {
        return;
    }
    if (tryHandlePeerSignalMessage(peer, message)) {
        return;
    }

    auto msg = nlohmann::json::parse(message, nullptr, false);
    if (msg.is_discarded()) {
        return;
    }
    if (!msg.is_object()) {
        return;
    }

    // packed-sbs capability handshake (t29/t30). The receiver asks for packed-sbs with a hello in the
    // Spout Put namespace, and only then is the announcement sent, once per connection. A VDO.Ninja
    // browser peer and a 0.2.82 receiver never send the hello, so neither is ever told to prepare an
    // alpha renderer - that preparation is the browser-source lag this gate removes. The announcement
    // itself carries Spout Put's own token, never VDO.Ninja's "packed-sbs-v1", so even a mis-delivered
    // message cannot turn on a VDO.Ninja client's alpha path.
    if (msg.contains("alpha_hello")) {
        const std::string helloToken = msg["alpha_hello"].is_string()
            ? msg["alpha_hello"].get<std::string>()
            : std::string();
        const std::string announceKey = packedAlphaAnnounceKey(peer->uuid, peer->session);
        if (helloToken != versus::receiver::kSpoutPutPackedAlphaHelloToken) {
            spdlog::info("[App] alpha_hello declined for {}:{} token={}",
                         peer->uuid, peer->session,
                         helloToken.empty() ? "(empty)" : helloToken);
            return;
        }
        // Every peer->client call happens with clientOperationMutex held, like everywhere else in this
        // file: the client can be replaced by a negotiation on another thread, and a send racing that
        // swap is a use-after-free.
        const VideoStateSnapshot announceState = videoStateSnapshot();
        std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
        if (!peer->client ||
            announceState.config.alphaPacking != video::AlphaPacking::SideBySideHorizontal) {
            spdlog::info("[App] alpha_hello declined for {}:{}: {}",
                         peer->uuid, peer->session,
                         peer->client ? "packed-sbs is not the active layout" : "no peer connection");
            return;
        }
        const auto mid = versus::receiver::findVideoMid(peer->client->localDescriptionWithCandidates());
        if (!mid.has_value() || mid->empty()) {
            spdlog::info("[App] alpha_hello declined for {}:{}: no video MID in the local description",
                         peer->uuid, peer->session);
            return;
        }
        // Once per connection: the hello is the per-channel trigger, so the generation the tracker keys
        // on is the connection itself. The datachannel-close branch in handlePeerDataChannelState (and
        // peer removal) forgets the key, so a reconnected peer announces again on its next hello.
        constexpr std::uint64_t kHelloConnectionGeneration = 0;
        versus::receiver::PackedAlphaMeta meta;
        meta.layout = "sbs-h";
        meta.mask = "lum";
        meta.alpha = "straight";
        meta.zero = "black";
        meta.carrier = "2w";
        meta.displayW = announceState.hqWidth;
        meta.displayH = announceState.hqHeight;
        meta.packedW = packedFrameWidth(announceState.config, announceState.hqWidth);
        meta.packedH = packedFrameHeight(announceState.config, announceState.hqHeight);
        meta.fps = announceState.config.frameRate;
        // The wire token is the lowercase codec name the spec documents; the display name stays in the
        // log line, where a human reads it.
        meta.codec = videoCodecWireName(announceState.config.codec);
        meta.srcApp = "Spout Put";
        meta.srcVersion = APP_VERSION;
        std::string token;
        int announcedGeneration = 0;
        {
            std::lock_guard<std::mutex> lock(g_packedAlphaAnnounceMutex);
            // The lock that guards the tracker is the authority: a duplicate hello (a retry, or two
            // threads) leaves token empty instead of announcing twice and bumping gen for nothing.
            if (g_packedAlphaAnnounceTracker.shouldAnnounce(announceKey, kHelloConnectionGeneration)) {
                g_packedAlphaAnnouncer.setMeta(meta);
                token = g_packedAlphaAnnouncer.announce(*mid);
                announcedGeneration = g_packedAlphaAnnouncer.generation();
                g_packedAlphaAnnounceTracker.markAnnounced(announceKey, kHelloConnectionGeneration);
            }
        }
        if (token.empty()) {
            spdlog::info("[App] alpha_hello declined for {}:{}: packed-sbs already announced this connection",
                         peer->uuid, peer->session);
        } else if (!peer->client->sendDataMessage(token)) {
            spdlog::warn("[App] packed-sbs announcement failed for {}:{} mid={}",
                         peer->uuid, peer->session, *mid);
            std::lock_guard<std::mutex> lock(g_packedAlphaAnnounceMutex);
            g_packedAlphaAnnounceTracker.forget(announceKey);
        } else {
            spdlog::info("[App] alpha_hello accepted from {}:{}: announced packed-sbs token={} mid={} gen={} codec={}",
                         peer->uuid, peer->session, versus::receiver::kSpoutPutPackedAlphaToken, *mid,
                         announcedGeneration, announceState.codecName);
            recordPeerEvent(peer, "packed-alpha-announced");
        }
        return;
    }

    // The receiver's acknowledgement of that announcement, logged per peer next to the announce line so
    // a run can prove which branch fired. "received" means the token and mid parsed; "declined" names
    // the token that did not (an unknown spelling, or a message with no usable mid).
    if (msg.contains("alpha_receive")) {
        const std::string rawToken = msg["alpha_receive"].is_string()
            ? msg["alpha_receive"].get<std::string>()
            : std::string();
        const auto ack = versus::receiver::parsePackedAlpha(message);
        if (ack.has_value() && ack->kind == versus::receiver::PackedAlphaKind::Withdraw) {
            spdlog::info("[App] alpha_receive withdrawn by {}:{} mid={}",
                         peer->uuid, peer->session, ack->mid);
            recordPeerEvent(peer, "packed-alpha-withdrawn");
            return;
        }
        if (!ack.has_value() || ack->kind != versus::receiver::PackedAlphaKind::Ack) {
            spdlog::info("[App] alpha_receive declined for {}:{} token={}",
                         peer->uuid, peer->session,
                         rawToken.empty() ? "(empty)" : rawToken);
            return;
        }
        spdlog::info("[App] alpha_receive received from {}:{} mid={} token={} gen={}",
                     peer->uuid, peer->session, ack->mid, ack->token, ack->gen);
        recordPeerEvent(peer, "packed-alpha-acked");
        return;
    }

    const bool peerByeRequested = msg.contains("bye");
    const bool peerCleanupRequested =
        msg.contains("request") &&
        msg["request"].is_string() &&
        toLowerCopy(msg["request"].get<std::string>()) == "cleanup";
    if (peerByeRequested || peerCleanupRequested) {
        const char *cleanupKind = peerByeRequested ? "bye" : "cleanup";
        const char *cleanupReason = peerByeRequested ? "peer-bye" : "peer-cleanup";
        spdlog::info("[WebRTC] Peer sent {} {}:{}; removing session", cleanupKind, peer->uuid, peer->session);
        removePeerSession(peer, cleanupReason);
        return;
    }

    if (msg.contains("cbid")) {
        nlohmann::json callbackResponse;
        callbackResponse["cbid"] = msg["cbid"];
        peer->client->sendDataMessage(callbackResponse.dump());
    }

    auto parseIntValue = [&msg](const char *key, int defaultValue = 0) {
        if (!msg.contains(key)) {
            return defaultValue;
        }
        return jsonIntLike(msg[key], defaultValue);
    };
    auto parseRateLimitValue = [](const nlohmann::json &value, int defaultValue = -1) {
        if (value.is_boolean()) {
            return value.get<bool>() ? defaultValue : -1;
        }
        return jsonIntLike(value, defaultValue);
    };
    auto parseStringValue = [](const nlohmann::json &value) -> std::string {
        if (value.is_string()) {
            return value.get<std::string>();
        }
        if (value.is_number_integer()) {
            if (value.is_number_unsigned()) {
                return std::to_string(value.get<uint64_t>());
            }
            return std::to_string(value.get<int64_t>());
        }
        return {};
    };

    std::string action;
    const nlohmann::json *actionValue = nullptr;
    if (msg.contains("action") && msg["action"].is_string()) {
        action = toLowerCopy(msg["action"].get<std::string>());
        if (msg.contains("value")) {
            actionValue = &msg["value"];
        }
    }
    auto controlTokenFromMessage = [&msg]() -> std::string {
        if (msg.contains("remote") && msg["remote"].is_string()) {
            return msg["remote"].get<std::string>();
        }
        return {};
    };
    const bool actionIsVideo = action == "video" || action == "camera";
    const bool actionIsAudio = action == "audio" || action == "mic";

    if (msg.contains("iceRestartRequest")) {
        spdlog::info("[WebRTC] Peer requested data-channel ICE restart {}:{}", peer->uuid, peer->session);
        peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
        reservePeerAlphaAdmissionCutoff(peer);
        pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
        lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
        if (!sendPeerOffer(peer, "datachannel-ice-restart", true)) {
            spdlog::warn("[App] Failed to refresh peer connection from data-channel ICE restart {}:{}",
                         peer->uuid,
                         peer->session);
        }
        return;
    }

    const nlohmann::json *infoPtr = nullptr;
    if (msg.contains("info") && msg["info"].is_object()) {
        infoPtr = &msg["info"];
    }
    if (infoPtr) {
        peer->sawPeerInfoMessage.store(true, std::memory_order_relaxed);
        const auto &info = *infoPtr;
        {
            std::lock_guard<std::mutex> diagnosticsLock(peer->diagnosticsMutex);
            if (info.contains("label") && info["label"].is_string()) {
                peer->peerLabel = info["label"].get<std::string>();
            }
            if (info.contains("system") && info["system"].is_object()) {
                const auto &system = info["system"];
                if (system.contains("app") && system["app"].is_string()) {
                    peer->systemApp = system["app"].get<std::string>();
                }
                if (system.contains("version") && system["version"].is_string()) {
                    peer->systemVersion = system["version"].get<std::string>();
                }
                if (system.contains("platform") && system["platform"].is_string()) {
                    peer->systemPlatform = system["platform"].get<std::string>();
                }
                if (system.contains("browser") && system["browser"].is_string()) {
                    peer->systemBrowser = system["browser"].get<std::string>();
                }
            }
            if (info.contains("system_app") && info["system_app"].is_string()) {
                peer->systemApp = info["system_app"].get<std::string>();
            }
            if (info.contains("system_version") && info["system_version"].is_string()) {
                peer->systemVersion = info["system_version"].get<std::string>();
            } else if (peer->systemVersion.empty() && info.contains("version") && info["version"].is_string()) {
                peer->systemVersion = info["version"].get<std::string>();
            }
            if (info.contains("system_platform") && info["system_platform"].is_string()) {
                peer->systemPlatform = info["system_platform"].get<std::string>();
            } else if (info.contains("platform") && info["platform"].is_string()) {
                peer->systemPlatform = info["platform"].get<std::string>();
            }
            if (info.contains("system_browser") && info["system_browser"].is_string()) {
                peer->systemBrowser = info["system_browser"].get<std::string>();
            } else if (info.contains("Browser") && info["Browser"].is_string()) {
                peer->systemBrowser = info["Browser"].get<std::string>();
            } else if (info.contains("browser") && info["browser"].is_string()) {
                peer->systemBrowser = info["browser"].get<std::string>();
            }
        }

        const bool alphaFieldPresent = info.contains("alpha_receive");
        std::string alphaReceiveMode;
        if (alphaFieldPresent && info["alpha_receive"].is_string()) {
            alphaReceiveMode = info["alpha_receive"].get<std::string>();
        }
        if (alphaFieldPresent) {
            const bool alphaAllowed = alphaReceiveMode == "vp9-dualtrack-v1";
            const bool previousAlphaAllowed = peer->alphaAllowed.load(std::memory_order_relaxed);
            peer->alphaAllowed.store(alphaAllowed, std::memory_order_relaxed);
            if (alphaAllowed && !previousAlphaAllowed) {
                // Do not replay a completed pair from before capability was
                // acknowledged; that peer has already consumed newer primary
                // RTP timestamps without alpha.
                reservePeerAlphaAdmissionCutoff(peer);
                peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
            }
            {
                std::lock_guard<std::mutex> diagnosticsLock(peer->diagnosticsMutex);
                peer->alphaReceiveMode = alphaAllowed ? alphaReceiveMode : "";
            }
            if (previousAlphaAllowed != alphaAllowed) {
                spdlog::info("[App] Peer info {}:{} alphaReceive={} mode={}",
                             peer->uuid,
                             peer->session,
                             alphaAllowed,
                             alphaAllowed ? alphaReceiveMode : "none");
                if (peer->initReceived.load(std::memory_order_relaxed)) {
                    // The native receiver may reject the inactive section in
                    // its first answer. Start a fresh transport on capability
                    // changes so both ends install the active track together.
                    if (usesVp9AlphaTrack(videoStateSnapshot().config)) {
                        sendPeerOffer(peer, "peer-alpha-capability", true);
                    } else {
                        applyPeerMediaPlan(peer, "peer-alpha-capability");
                    }
                    sendPeerDataInfo(peer, true);
                }
            }
        }
    }

    if (msg.contains("ping")) {
        nlohmann::json pong;
        pong["pong"] = msg["ping"];
        peer->client->sendDataMessage(pong.dump());
    }

    const bool audioSettingsRequested =
        msg.contains("getAudioSettings") && jsonBoolLike(msg["getAudioSettings"], true);
    const bool videoSettingsRequested =
        msg.contains("getVideoSettings") && jsonBoolLike(msg["getVideoSettings"], true);
    const std::string controlToken = controlTokenFromMessage();
    const bool controlAuthorized = isControlMessageAuthorized(peer, controlToken);
    const bool directorAuthorized =
        peer &&
        peer->roomMode &&
        peer->roleValid.load(std::memory_order_relaxed) &&
        peer->role.load(std::memory_order_relaxed) == PeerRole::Director;
    const bool sharedControlAuthorized = controlAuthorized;
    auto sendRejectedControl = [this, &peer](const char *rejectedName,
                                             const char *reason,
                                             const char *message) {
        nlohmann::json rejected;
        rejected["rejected"] = rejectedName;
        rejected["reason"] = reason;
        if (message && *message) {
            rejected["message"] = message;
        }
        peer->rejectedControlCount.fetch_add(1, std::memory_order_relaxed);
        recordPeerEvent(peer, std::string("rejected-control ") + (rejectedName ? rejectedName : "unknown"));
        spdlog::warn("[App] Sending rejected control {} to {}:{} reason={} message={}",
                     rejectedName ? rejectedName : "unknown",
                     peer->uuid,
                     peer->session,
                     reason ? reason : "unknown",
                     message ? message : "");
        peer->client->sendDataMessage(rejected.dump());
    };

    const bool hasRequestAsTargetedControl =
        msg.contains("requestAs") &&
        (msg.contains("targetBitrate") ||
         msg.contains("optimizedBitrate") ||
         msg.contains("targetAudioBitrate") ||
         msg.contains("requestResolution"));
    if (hasRequestAsTargetedControl) {
        const std::string requesterUuid = msg.contains("UUID") ? parseStringValue(msg["UUID"]) : "";
        const std::string requestAsTarget = parseStringValue(msg["requestAs"]);
        const std::string streamId = lifecycleStateSnapshot().streamId;
        const std::string nativeStatsKey = streamId.empty() ? std::string("game-capture") : streamId;
        const bool targetMatchesNative =
            !requestAsTarget.empty() &&
            (requestAsTarget == nativeStatsKey || requestAsTarget == peer->streamId);

        if (requesterUuid.empty()) {
            spdlog::warn("[App] Ignoring requestAs control from {} without requester UUID", peer->uuid);
            return;
        }
        if (!targetMatchesNative) {
            spdlog::warn("[App] Ignoring requestAs control from {} for non-native target '{}'",
                         peer->uuid,
                         requestAsTarget);
            return;
        }
        if (!sharedControlAuthorized) {
            spdlog::warn("[App] Ignoring unauthorized requestAs control from {} for '{}'",
                         peer->uuid,
                         requestAsTarget);
            const char *rejectedName = msg.contains("targetBitrate")
                ? "targetBitrate"
                : (msg.contains("optimizedBitrate")
                       ? "optimizedBitrate"
                       : (msg.contains("targetAudioBitrate")
                              ? "targetAudioBitrate"
                              : "requestResolution"));
            const bool anonymousResolutionHint =
                std::string(rejectedName) == "requestResolution" &&
                !shouldReportUnauthorizedResolutionControl(
                    directorAuthorized,
                    !controlToken.empty());
            if (anonymousResolutionHint) {
                recordPeerEvent(peer, "ignored-viewer-resolution-hint");
                spdlog::debug(
                    "[App] Silently ignored anonymous viewer resolution hint from {}:{}",
                    peer->uuid,
                    peer->session);
            } else {
                sendRejectedControl(
                    rejectedName,
                    "unauthorized",
                    "This shared-stream control is not authorized.");
            }
            return;
        }
    }

    if (msg.contains("hangup")) {
        if (!controlAuthorized) {
            spdlog::warn("[App] Rejected unauthorized VDO hangup from {}", peer->uuid);
            sendRejectedControl("hangup", "unauthorized", "Remote hangup is not authorized.");
        } else {
            spdlog::info("[App] Remote hangup requested by {}:{}; stopping stream", peer->uuid, peer->session);
            stopLive();
            stopCapture();
            emitRuntimeEvent("Stopped by remote VDO.Ninja hangup.", true);
        }
        return;
    }

    if (audioSettingsRequested || videoSettingsRequested) {
        if (!directorAuthorized || !sharedControlAuthorized) {
            spdlog::warn("[App] Rejected unauthorized Control Center settings request from {}", peer->uuid);
            if (audioSettingsRequested) {
                sendRejectedControl(
                    "getAudioSettings",
                    "unauthorized",
                    "Audio settings are only available to the room director.");
            }
            if (videoSettingsRequested) {
                sendRejectedControl(
                    "getVideoSettings",
                    "unauthorized",
                    "Video settings are only available to the room director.");
            }
        } else {
            if (audioSettingsRequested) {
                sendPeerAudioOptions(peer);
            }
            if (videoSettingsRequested) {
                sendPeerVideoOptions(peer);
            }
            sendPeerMediaDevices(peer);
        }
    }
    if (msg.contains("refreshMicrophone")) {
        if (!directorAuthorized || !sharedControlAuthorized) {
            spdlog::warn("[App] Rejected unauthorized refreshMicrophone from {}", peer->uuid);
            sendRejectedControl(
                "refreshMicrophone",
                "unauthorized",
                "Remote microphone refresh is not authorized.");
        } else {
            sendPeerAudioOptions(peer);
            sendPeerMediaDevices(peer);
        }
    }
    if (msg.contains("refreshVideo")) {
        if (!controlAuthorized) {
            spdlog::warn("[App] Rejected unauthorized refreshVideo from {}", peer->uuid);
            sendRejectedControl("refreshVideo", "unauthorized", "Remote video refresh is not authorized.");
        } else {
            sendPeerVideoOptions(peer);
            sendPeerMediaDevices(peer);
        }
    }
    if (msg.contains("changeCamera")) {
        if (!directorAuthorized || !sharedControlAuthorized) {
            spdlog::warn("[App] Rejected unauthorized changeCamera from {}", peer->uuid);
            sendRejectedControl("changeCamera", "unauthorized", "Remote camera changes are not authorized.");
        } else {
            const std::string deviceId = msg["changeCamera"].is_string() ? msg["changeCamera"].get<std::string>() : "";
            const std::string selectedWindowId = lifecycleStateSnapshot().selectedWindowId;
            const std::string currentWindowDeviceId = selectedWindowId.empty()
                ? "game-capture-window"
                : selectedWindowId;
            const bool sameDevice = deviceId.empty() || deviceId == "game-capture-window" || deviceId == currentWindowDeviceId;
            sendPeerMediaDeviceChange(
                peer,
                "camera",
                sameDevice,
                deviceId,
                sameDevice ? "" : "Changing the captured window from VDO.Ninja Control Center is not supported.");
            if (sameDevice) {
                sendPeerVideoOptions(peer);
                sendPeerMediaDevices(peer);
            }
        }
    }
    if (msg.contains("changeMicrophone")) {
        const std::string deviceId =
            msg["changeMicrophone"].is_string() ? msg["changeMicrophone"].get<std::string>() : "";
        if (!directorAuthorized || !sharedControlAuthorized) {
            spdlog::warn("[App] Rejected unauthorized changeMicrophone from {}", peer->uuid);
            sendRejectedControl(
                "changeMicrophone",
                "unauthorized",
                "Remote microphone changes are not authorized.");
        } else {
            const LifecycleStateSnapshot lifecycleState = lifecycleStateSnapshot();
            const bool microphoneAvailable =
                lifecycleState.audioSourceMode == AudioSourceMode::DefaultMicrophone ||
                lifecycleState.includeMicrophone;
            const std::string currentDeviceId = lifecycleState.microphoneDeviceId.empty()
                ? std::string("default")
                : lifecycleState.microphoneDeviceId;
            const bool sameDevice =
                microphoneAvailable &&
                (deviceId.empty() || deviceId == currentDeviceId);
            sendPeerMediaDeviceChange(
                peer,
                "microphone",
                sameDevice,
                deviceId,
                sameDevice
                    ? ""
                    : (microphoneAvailable
                           ? "Changing microphone devices live from VDO.Ninja Control Center is not supported."
                           : "Spout Put is not publishing a microphone track."));
            if (sameDevice) {
                sendPeerAudioOptions(peer);
                sendPeerMediaDevices(peer);
            }
        }
    }
    if (msg.contains("changeSpeaker")) {
        const std::string deviceId =
            msg["changeSpeaker"].is_string() ? msg["changeSpeaker"].get<std::string>() : "";
        if (!directorAuthorized || !sharedControlAuthorized) {
            spdlog::warn("[App] Rejected unauthorized changeSpeaker from {}", peer->uuid);
            sendRejectedControl("changeSpeaker", "unauthorized", "Remote speaker changes are not authorized.");
        } else {
            sendPeerMediaDeviceChange(
                peer,
                "speaker",
                false,
                deviceId,
                "Changing speaker/output devices from Spout Put is not applicable.");
        }
    }
    const std::array<const char *, 39> unsupportedVdoControlKeys = {
        "obsCommand",
        "getOBSState",
        "requestAudioHack",
        "requestVideoRecord",
        "changeOrder",
        "changeURL",
        "changeLabel",
        "restartWhip",
        "reload",
        "scale",
        "pan",
        "tilt",
        "zoom",
        "focus",
        "autofocus",
        "exposure",
        "keyframeRate",
        "requestChangeEQ",
        "requestChangeLowcut",
        "requestChangeGating",
        "requestChangeCompressor",
        "requestChangeSubGain",
        "requestChangeMicPanning",
        "requestChangeMicDelay",
        "lowerhand",
        "displayMute",
        "speakerMute",
        "micIsolate",
        "micIsolated",
        "lowerVolume",
        "requestUpload",
        "stopClock",
        "resumeClock",
        "setClock",
        "hideClock",
        "showClock",
        "startClock",
        "pauseClock",
        "showTime"};
    for (const char *unsupportedKey : unsupportedVdoControlKeys) {
        if (msg.contains(unsupportedKey)) {
            spdlog::warn("[App] Rejected unsupported VDO control {} from {}", unsupportedKey, peer->uuid);
            sendRejectedControl(
                unsupportedKey,
                "unsupported",
                "This VDO.Ninja Control Center command is not supported by Spout Put.");
        }
    }
    if (msg.contains("group")) {
        spdlog::warn("[App] Rejected unsupported VDO control group from {}", peer->uuid);
        sendRejectedControl(
            "group",
            "unsupported",
            "This VDO.Ninja Control Center command is not supported by Spout Put.");
    }
    if (msg.contains("rotate")) {
        spdlog::warn("[App] Rejected unsupported VDO control rotate from {}", peer->uuid);
        sendRejectedControl(
            "rotate",
            "unsupported",
            "This VDO.Ninja Control Center command is not supported by Spout Put.");
    }
    if (msg.contains("mirrorGuestState") && msg.contains("mirrorGuestTarget")) {
        spdlog::warn("[App] Rejected unsupported VDO control mirrorGuestState from {}", peer->uuid);
        sendRejectedControl(
            "mirrorGuestState",
            "unsupported",
            "This VDO.Ninja Control Center command is not supported by Spout Put.");
    }
    if (msg.contains("getConnectionMap") && jsonBoolLike(msg["getConnectionMap"], true)) {
        if (!sharedControlAuthorized) {
            spdlog::warn("[App] Rejected unauthorized VDO control getConnectionMap from {}", peer->uuid);
        }
        sendPeerConnectionMap(peer, msg, sharedControlAuthorized);
        return;
    }
    if (msg.contains("reconnectPeer")) {
        spdlog::warn("[App] Rejected unsupported VDO control reconnectPeer from {}", peer->uuid);
        sendRejectedControl(
            "reconnectPeer",
            "unsupported",
            "This VDO.Ninja Control Center command is not supported by Spout Put.");
    }

    const bool hasInlineInitFields =
        msg.contains("role") ||
        msg.contains("scene") ||
        msg.contains("director") ||
        msg.contains("guest") ||
        msg.contains("viewer") ||
        msg.contains("video") ||
        msg.contains("audio") ||
        actionIsVideo ||
        actionIsAudio;
    const nlohmann::json *initPtr = nullptr;
    const bool infoHasInitFields = infoPtr &&
        (infoPtr->contains("role") ||
         infoPtr->contains("scene") ||
         infoPtr->contains("director") ||
         infoPtr->contains("guest") ||
         infoPtr->contains("viewer") ||
         infoPtr->contains("video") ||
         infoPtr->contains("audio"));
    if (msg.contains("init") && msg["init"].is_object()) {
        initPtr = &msg["init"];
    } else if (hasInlineInitFields) {
        initPtr = &msg;
    } else if (infoHasInitFields) {
        initPtr = infoPtr;
    } else if (!peer->roomMode && infoPtr) {
        // For direct viewers, receiving the standard VDO.Ninja info handshake is
        // enough to classify the peer as a viewer and negotiate media.
        initPtr = &msg;
    }

    if (initPtr) {
        const auto &init = *initPtr;
        PeerRole role = PeerRole::Unknown;
        bool roleValid = false;
        const bool hasRoleString = init.contains("role") && init["role"].is_string();
        // Stock VDO.Ninja room scene links advertise the scene slot id (often "0"),
        // not a boolean role flag. Treat any present non-false scene field as a scene request.
        const bool sceneRequested =
            init.contains("scene") &&
            !init["scene"].is_null() &&
            !(init["scene"].is_boolean() && !init["scene"].get<bool>());
        const bool directorRequested = init.contains("director") && jsonBoolLike(init["director"], false);
        const bool guestRequested = init.contains("guest") && jsonBoolLike(init["guest"], false);
        const bool viewerRequested = init.contains("viewer") && jsonBoolLike(init["viewer"], false);
        const bool hasExplicitRoleSignal =
            hasRoleString || sceneRequested || directorRequested || guestRequested || viewerRequested;

        if (!peer->roomMode && !hasExplicitRoleSignal) {
            role = PeerRole::Viewer;
            roleValid = true;
        }

        if (hasRoleString) {
            role = parsePeerRole(init["role"].get<std::string>());
            roleValid = role != PeerRole::Unknown;
        }
        if (!roleValid && sceneRequested) {
            role = PeerRole::Scene;
            roleValid = true;
        }
        if (!roleValid && directorRequested) {
            role = PeerRole::Director;
            roleValid = true;
        }
        if (!roleValid && guestRequested) {
            role = PeerRole::Guest;
            roleValid = true;
        }
        if (!roleValid && viewerRequested) {
            role = PeerRole::Viewer;
            roleValid = true;
        }

        const bool hasExplicitMediaSignal = init.contains("video") || init.contains("audio") || actionIsVideo || actionIsAudio;
        const bool invalidExplicitRoleSignal = hasExplicitRoleSignal && !roleValid;
        if (invalidExplicitRoleSignal) {
            spdlog::warn("[App] Ignoring invalid peer init role {}:{}",
                         peer->uuid,
                         peer->session);

            sendPeerDataInfo(peer, true);
            return;
        }

        const bool initAlreadyReceived = peer->initReceived.load(std::memory_order_relaxed);
        const bool currentVideoEnabled = peer->videoEnabled.load(std::memory_order_relaxed);
        const bool currentAudioEnabled = peer->audioEnabled.load(std::memory_order_relaxed);
        bool videoEnabled = initAlreadyReceived ? currentVideoEnabled : true;
        bool audioEnabled = initAlreadyReceived ? currentAudioEnabled : true;
        if (init.contains("video")) {
            videoEnabled = jsonToggleBool(init["video"], currentVideoEnabled, videoEnabled);
        }
        if (init.contains("audio")) {
            audioEnabled = jsonToggleBool(init["audio"], currentAudioEnabled, audioEnabled);
        }
        if (actionIsVideo) {
            videoEnabled = actionValue ? jsonToggleBool(*actionValue, currentVideoEnabled, !currentVideoEnabled)
                                       : !currentVideoEnabled;
        }
        if (actionIsAudio) {
            audioEnabled = actionValue ? jsonToggleBool(*actionValue, currentAudioEnabled, !currentAudioEnabled)
                                       : !currentAudioEnabled;
        }

        {
            std::lock_guard<std::mutex> diagnosticsLock(peer->diagnosticsMutex);
            if (init.contains("label") && init["label"].is_string()) {
                peer->peerLabel = init["label"].get<std::string>();
            }
            if (init.contains("system") && init["system"].is_object()) {
                const auto &system = init["system"];
                if (system.contains("app") && system["app"].is_string()) {
                    peer->systemApp = system["app"].get<std::string>();
                }
                if (system.contains("version") && system["version"].is_string()) {
                    peer->systemVersion = system["version"].get<std::string>();
                }
                if (system.contains("platform") && system["platform"].is_string()) {
                    peer->systemPlatform = system["platform"].get<std::string>();
                }
                if (system.contains("browser") && system["browser"].is_string()) {
                    peer->systemBrowser = system["browser"].get<std::string>();
                }
            }
            if (init.contains("platform") && init["platform"].is_string()) {
                peer->systemPlatform = init["platform"].get<std::string>();
            }
            if (init.contains("Browser") && init["Browser"].is_string()) {
                peer->systemBrowser = init["Browser"].get<std::string>();
            } else if (init.contains("browser") && init["browser"].is_string()) {
                peer->systemBrowser = init["browser"].get<std::string>();
            }
        }

        if (!hasExplicitRoleSignal && initAlreadyReceived) {
            role = peer->role.load(std::memory_order_relaxed);
            roleValid = peer->roleValid.load(std::memory_order_relaxed);
        }

        const bool metadataOnlyRefresh =
            !hasExplicitRoleSignal && !hasExplicitMediaSignal && initAlreadyReceived;
        if (metadataOnlyRefresh) {
            // Direct viewers often send a later info heartbeat after they have
            // already been promoted through the grace-window fallback. Treat
            // that as metadata/capability refresh only, not a second init. Do
            // not return here; VDO data-channel messages can carry additional
            // top-level requests such as keyframe or requestStats.
            if (peer->roomMode) {
                sendPeerDataInfo(peer, true);
            }
        } else {
            const bool videoMuteStateChanged = initAlreadyReceived && currentVideoEnabled != videoEnabled;
            const bool audioMuteStateChanged = initAlreadyReceived && currentAudioEnabled != audioEnabled;

            applyPeerInitState(peer, roleValid, role, videoEnabled, audioEnabled);
            if (peer->roomMode && roleValid) {
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
            }

            sendPeerDataInfo(peer, true);
            if ((videoMuteStateChanged || audioMuteStateChanged) && peer->client && peer->client->isDataChannelOpen()) {
                nlohmann::json muteState;
                if (videoMuteStateChanged) {
                    muteState["videoMuted"] = !videoEnabled;
                }
                if (audioMuteStateChanged) {
                    muteState["muteState"] = !audioEnabled;
                }
                peer->client->sendDataMessage(muteState.dump());
            }
            applyPeerMediaPlan(peer, hasExplicitRoleSignal ? "peer-init" : "peer-media-update");
        }
    }

    const bool requestKeyframe = (msg.contains("keyframe") ? jsonBoolLike(msg["keyframe"], false) : false) ||
                                 (msg.contains("requestKeyframe") ? jsonBoolLike(msg["requestKeyframe"], false) : false) ||
                                 action == "forcekeyframe";
    if (requestKeyframe) {
        pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
    }

    bool directorMediaStateChanged = false;
    bool directorMediaStateAuthorized = true;
    if (msg.contains("remoteVideoMuted") || msg.contains("volume")) {
        directorMediaStateAuthorized = directorAuthorized && sharedControlAuthorized;
    }
    if (msg.contains("remoteVideoMuted")) {
        if (!directorMediaStateAuthorized) {
            spdlog::warn("[App] Rejected unauthorized remoteVideoMuted from {}", peer->uuid);
            sendRejectedControl(
                "remoteVideoMuted",
                "unauthorized",
                "Remote video mute control is not authorized.");
        } else {
            const bool muted = jsonBoolLike(msg["remoteVideoMuted"], false);
            peer->videoEnabled.store(!muted, std::memory_order_relaxed);
            peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
            reservePeerAlphaAdmissionCutoff(peer);
            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
            lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
            nlohmann::json confirm;
            confirm["videoMuted"] = muted;
            peer->client->sendDataMessage(confirm.dump());
            directorMediaStateChanged = true;
        }
    }
    if (msg.contains("volume")) {
        if (!directorMediaStateAuthorized) {
            spdlog::warn("[App] Rejected unauthorized volume control from {}", peer->uuid);
            sendRejectedControl(
                "volume",
                "unauthorized",
                "Remote audio mute control is not authorized.");
        } else {
            const int volume = jsonIntLike(msg["volume"], 100);
            const bool muted = volume <= 0;
            peer->audioEnabled.store(!muted, std::memory_order_relaxed);
            nlohmann::json confirm;
            confirm["muteState"] = muted;
            peer->client->sendDataMessage(confirm.dump());
            directorMediaStateChanged = true;
        }
    }
    if (directorMediaStateChanged) {
        if (peer->initReceived.load(std::memory_order_relaxed)) {
            applyPeerMediaPlan(peer, "director-media-control");
        }
        sendPeerDataInfo(peer, true);
    }

    bool peerMediaRateChanged = false;
    bool peerVideoRouteRejected = false;
    int requestedBitrate = 0;
    auto applyPeerVideoRouteControl = [&](const char *controlName, int value) {
        const int previous = peer->requestedVideoBitrateKbps.load(std::memory_order_relaxed);
        int next = previous;
        if (value == 0) {
            next = 0;
        } else if (value < 0) {
            next = -1;
        } else {
            // A non-zero per-peer quality value cannot change this shared
            // encoded stream. If video was Off, restore the peer's assigned
            // HQ/LQ route, but do not pretend the requested quality applied.
            if (previous == 0) {
                next = -1;
            }
            if (!peerVideoRouteRejected) {
                sendRejectedControl(
                    controlName,
                    "unsupported",
                    "Per-peer Low/High quality selection is not supported; video uses its assigned stream tier.");
                peerVideoRouteRejected = true;
            }
        }
        if (next == previous) {
            if (value <= 0) {
                // Off and On/unlock are supported route controls; echo the
                // actual unchanged state when they are requested again.
                peerMediaRateChanged = true;
            }
            return;
        }
        peer->requestedVideoBitrateKbps.store(next, std::memory_order_relaxed);
        peerMediaRateChanged = true;
        peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
        reservePeerAlphaAdmissionCutoff(peer);
        pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
        lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
    };
    if (msg.contains("bitrate")) {
        const int requestedPeerBitrate = parseRateLimitValue(msg["bitrate"], -1);
        applyPeerVideoRouteControl("bitrate", requestedPeerBitrate);
    }
    if (msg.contains("audioBitrate")) {
        const int requestedAudioBitrate = parseRateLimitValue(msg["audioBitrate"], -1);
        peer->requestedAudioBitrateKbps.store(requestedAudioBitrate, std::memory_order_relaxed);
        peerMediaRateChanged = true;
    }
    if (msg.contains("targetBitrate")) {
        if (!sharedControlAuthorized) {
            spdlog::warn("[App] Rejected unauthorized targetBitrate from {}", peer->uuid);
            sendRejectedControl(
                "targetBitrate",
                "unauthorized",
                "Shared-stream bitrate control is not authorized.");
        } else {
            const bool unlockTargetBitrate =
                msg["targetBitrate"].is_boolean() && !msg["targetBitrate"].get<bool>();
            const int requestedTargetBitrate = unlockTargetBitrate ? -1 : jsonIntLike(msg["targetBitrate"], -1);
            if (unlockTargetBitrate || requestedTargetBitrate > 0) {
                if (requestedTargetBitrate > 0) {
                    requestedBitrate = requestedTargetBitrate;
                } else {
                    requestedBitrate = configuredVideoBitrateKbps_.load(std::memory_order_relaxed);
                }
                // This changes the shared encoder, not this peer's route.
                // Keep delivering its current prediction chain while a
                // replacement prepares; applyRuntimeVideoControl requests a
                // keyframe when the new configuration is committed.
            }
        }
    }
    if (msg.contains("optimizedBitrate")) {
        const bool unlockOptimizedBitrate =
            msg["optimizedBitrate"].is_boolean() && !msg["optimizedBitrate"].get<bool>();
        const int requestedOptimizedBitrate =
            unlockOptimizedBitrate ? -1 : jsonIntLike(msg["optimizedBitrate"], -1);
        if (unlockOptimizedBitrate || requestedOptimizedBitrate >= 0) {
            applyPeerVideoRouteControl("optimizedBitrate", requestedOptimizedBitrate);
        }
    }
    if (msg.contains("targetAudioBitrate")) {
        if (!sharedControlAuthorized) {
            spdlog::warn("[App] Rejected unauthorized targetAudioBitrate from {}", peer->uuid);
            sendRejectedControl(
                "targetAudioBitrate",
                "unauthorized",
                "Shared-stream audio bitrate control is not authorized.");
        } else {
            const bool unlockTargetAudioBitrate =
                msg["targetAudioBitrate"].is_boolean() && !msg["targetAudioBitrate"].get<bool>();
            const int requestedAudioBitrate =
                unlockTargetAudioBitrate ? -1 : jsonIntLike(msg["targetAudioBitrate"], -1);
            if (unlockTargetAudioBitrate || requestedAudioBitrate > 0) {
                peer->requestedAudioBitrateKbps.store(requestedAudioBitrate, std::memory_order_relaxed);
                peerMediaRateChanged = true;
                if (!applyRuntimeAudioControl(requestedAudioBitrate)) {
                    spdlog::warn("[App] Failed to apply data-channel audio bitrate request from {}", peer->uuid);
                }
            }
        }
    }
    bool sendPeerInfoAfterRateChange = false;
    if (peerMediaRateChanged) {
        if (peer->initReceived.load(std::memory_order_relaxed)) {
            applyPeerMediaPlan(peer, "peer-rate-limit");
            sendPeerInfoAfterRateChange = true;
        }
    }

    int requestedWidth = 0;
    int requestedHeight = 0;
    int requestedFps = 0;
    bool vdoScaleResolutionRequest = false;
    bool vdoScaleResolutionCover = false;
    const bool actionRequestsResolution =
        action == "requestresolution" ||
        action == "setwidth" ||
        action == "width" ||
        action == "setheight" ||
        action == "height";
    const bool actionRequestsBitrate = action == "bitrate" && actionValue;
    const bool messageRequestsResolution = msg.contains("requestResolution");
    const bool globalVideoControlDenied =
        (actionRequestsResolution || actionRequestsBitrate || messageRequestsResolution) &&
        !sharedControlAuthorized;
    if (globalVideoControlDenied) {
        const bool bitrateControlDenied = actionRequestsBitrate && !messageRequestsResolution;
        const bool reportRejection =
            bitrateControlDenied ||
            shouldReportUnauthorizedResolutionControl(
                directorAuthorized,
                !controlToken.empty());
        if (reportRejection) {
            spdlog::warn("[App] Rejected unauthorized shared video control {} from {}",
                         bitrateControlDenied ? "bitrate" : "requestResolution",
                         peer->uuid);
            sendRejectedControl(
                bitrateControlDenied ? "bitrate" : "requestResolution",
                "unauthorized",
                bitrateControlDenied
                    ? "Shared-stream bitrate control is not authorized."
                    : "Shared-stream resolution control is not authorized.");
        } else {
            recordPeerEvent(peer, "ignored-viewer-resolution-hint");
            spdlog::debug(
                "[App] Silently ignored anonymous viewer resolution hint from {}:{}",
                peer->uuid,
                peer->session);
        }
    }
    if (!globalVideoControlDenied && actionRequestsBitrate) {
        requestedBitrate = jsonIntLike(*actionValue, 0);
    }
    if (!globalVideoControlDenied &&
        msg.contains("requestResolution") && msg["requestResolution"].is_object()) {
        const auto &resolution = msg["requestResolution"];
        vdoScaleResolutionRequest = resolution.contains("w") || resolution.contains("h");
        if (resolution.contains("c")) {
            vdoScaleResolutionCover = jsonBoolLike(resolution["c"], false);
        }
        if (resolution.contains("w")) {
            requestedWidth = jsonIntLike(resolution["w"], 0);
        }
        if (resolution.contains("h")) {
            requestedHeight = jsonIntLike(resolution["h"], 0);
        }
        if (resolution.contains("f")) {
            requestedFps = jsonIntLike(resolution["f"], 0);
        } else if (resolution.contains("fps")) {
            requestedFps = jsonIntLike(resolution["fps"], 0);
        }
    } else if (!globalVideoControlDenied &&
               msg.contains("requestResolution") && msg["requestResolution"].is_string()) {
        parseResolutionString(msg["requestResolution"].get<std::string>(), requestedWidth, requestedHeight);
    }
    if (!globalVideoControlDenied && action == "requestresolution" && actionValue) {
        if (actionValue->is_string()) {
            parseResolutionString(actionValue->get<std::string>(), requestedWidth, requestedHeight);
        } else if (actionValue->is_object()) {
            if (actionValue->contains("w")) {
                requestedWidth = jsonIntLike((*actionValue)["w"], requestedWidth);
            }
            if (actionValue->contains("h")) {
                requestedHeight = jsonIntLike((*actionValue)["h"], requestedHeight);
            }
            if (actionValue->contains("f")) {
                requestedFps = jsonIntLike((*actionValue)["f"], requestedFps);
            } else if (actionValue->contains("fps")) {
                requestedFps = jsonIntLike((*actionValue)["fps"], requestedFps);
            }
        }
    }
    if (!globalVideoControlDenied &&
        (action == "setwidth" || action == "width") && actionValue) {
        requestedWidth = jsonIntLike(*actionValue, requestedWidth);
    }
    if (!globalVideoControlDenied &&
        (action == "setheight" || action == "height") && actionValue) {
        requestedHeight = jsonIntLike(*actionValue, requestedHeight);
    }

    bool videoSettingsControlRequested = false;
    if (msg.contains("requestVideoHack")) {
        if (!sharedControlAuthorized) {
            spdlog::warn("[App] Rejected unauthorized requestVideoHack from {}", peer->uuid);
            sendRejectedControl(
                "requestVideoHack",
                "unauthorized",
                "Remote video settings control is not authorized.");
        } else {
            const std::string keyName = msg.contains("keyname") && msg["keyname"].is_string()
                ? toLowerCopy(msg["keyname"].get<std::string>())
                : "";
            const nlohmann::json *value = msg.contains("value") ? &msg["value"] : nullptr;
            const bool lockAspect = msg.contains("ctrl") && jsonBoolLike(msg["ctrl"], false);
            if (value && (keyName == "width" || keyName == "setwidth")) {
                requestedWidth = jsonIntLike(*value, requestedWidth);
                if (!lockAspect && requestedHeight <= 0) {
                    requestedHeight = videoStateSnapshot().hqHeight;
                }
                videoSettingsControlRequested = true;
            } else if (value && (keyName == "height" || keyName == "setheight")) {
                requestedHeight = jsonIntLike(*value, requestedHeight);
                if (!lockAspect && requestedWidth <= 0) {
                    requestedWidth = videoStateSnapshot().hqWidth;
                }
                videoSettingsControlRequested = true;
            } else if (value && (keyName == "framerate" || keyName == "fps")) {
                requestedFps = jsonIntLike(*value, requestedFps);
                videoSettingsControlRequested = true;
            } else {
                nlohmann::json rejected;
                rejected["rejected"] = "requestVideoHack";
                rejected["reason"] = "unsupported";
                rejected["message"] = "This Spout Put setting cannot be changed from VDO.Ninja Control Center.";
                if (!keyName.empty()) {
                    rejected["keyname"] = keyName;
                }
                peer->client->sendDataMessage(rejected.dump());
            }
        }
    }

    const bool hasControlRequest =
        requestedBitrate > 0 ||
        requestedWidth > 0 ||
        requestedHeight > 0 ||
        requestedFps > 0;

    bool sentPeerInfoForControl = false;
    if (hasControlRequest) {
        if (peer->roomMode && !peer->initReceived.load(std::memory_order_relaxed)) {
            spdlog::debug("[App] Ignoring data-channel bitrate/resolution request before room init from {}", peer->uuid);
            return;
        }

        const bool ok = applyRuntimeVideoControl(requestedBitrate,
                                                 requestedWidth,
                                                 requestedHeight,
                                                 requestedFps,
                                                 vdoScaleResolutionRequest,
                                                 vdoScaleResolutionCover);
        if (ok) {
            sendPeerDataInfo(peer, true);
            sentPeerInfoForControl = true;
            if (videoSettingsControlRequested) {
                sendPeerVideoOptions(peer);
            }
        } else {
            spdlog::warn("[App] Failed to apply data-channel bitrate/resolution request from {}", peer->uuid);
        }
    }
    if (sendPeerInfoAfterRateChange && !sentPeerInfoForControl) {
        sendPeerDataInfo(peer, true);
    }

    const bool refreshConnectionRequested =
        msg.contains("refreshConnection");
    const bool refreshAllRequested =
        msg.contains("refreshAll");
    if (refreshConnectionRequested || refreshAllRequested) {
        const std::string token = controlTokenFromMessage();
        if (!isControlMessageAuthorized(peer, token)) {
            spdlog::warn("[App] Rejected unauthorized connection refresh from {}", peer->uuid);
            sendRejectedControl(
                refreshAllRequested ? "refreshAll" : "refreshConnection",
                "unauthorized",
                refreshAllRequested
                    ? "Remote full refresh is not authorized."
                    : "Remote connection refresh is not authorized.");
        } else {
            if (refreshAllRequested) {
                sendPeerAudioOptions(peer);
                sendPeerVideoOptions(peer);
                sendPeerMediaDevices(peer);
            }
            const char *reason = refreshAllRequested ? "refresh-all" : "refresh-connection";
            std::vector<std::shared_ptr<PeerSession>> peersToRefresh;
            {
                std::lock_guard<std::mutex> lock(peerSessionsMutex_);
                peersToRefresh.reserve(peerSessions_.size());
                for (const auto &entry : peerSessions_) {
                    if (entry.second && entry.second->client) {
                        peersToRefresh.push_back(entry.second);
                    }
                }
            }
            spdlog::info("[App] Control recovery {} requested by {}:{}; rebuilding {} peer connection(s)",
                         reason,
                         peer->uuid,
                         peer->session,
                         peersToRefresh.size());
            for (const auto &refreshPeer : peersToRefresh) {
                if (!refreshPeer || !refreshPeer->client) {
                    continue;
                }
                refreshPeer->waitingForKeyframe.store(true, std::memory_order_relaxed);
                reservePeerAlphaAdmissionCutoff(refreshPeer);
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
                if (!sendPeerOffer(refreshPeer, reason, true)) {
                    spdlog::warn("[App] Failed to refresh peer connection {}:{}",
                                 refreshPeer->uuid,
                                 refreshPeer->session);
                }
            }
        }
    }

    if (msg.contains("requestStatsContinuous")) {
        const bool enabled = jsonBoolLike(msg["requestStatsContinuous"], false);
        peer->statsContinuous.store(enabled, std::memory_order_relaxed);
        if (enabled) {
            sendPeerDataInfo(peer, true);
            sendPeerRemoteStats(peer);
        }
    }

    const bool statsRequested = (msg.contains("requestStats") && jsonBoolLike(msg["requestStats"], false)) ||
                                (msg.contains("getStats") && jsonBoolLike(msg["getStats"], false)) ||
                                action == "requeststats" ||
                                action == "getstats" ||
                                action == "getdetails";
    if (statsRequested) {
        sendPeerDataInfo(peer, true);
        sendPeerRemoteStats(peer);
    }
}

// Pack one captured frame into the reusable SBS alpha frame handed to the HQ
// encoder: 2W x H NV12, colour left / greyscale alpha right, colour in straight
// alpha. One fused pass (GPU compute when available, CPU kernel otherwise) avoids
// the 16.6 MB packed BGRA intermediate. `stride == width`; the data size equals
// nv12FrameBytes(). Association is decided once from the first classifiable frame
// and cached. Returns false (after logging) when the frame cannot be packed; the
// caller drops it, because the encoder would accept a malformed buffer and ship a
// wrong picture rather than fail.
bool VersusApp::packAlphaFrameForHq(const video::CapturedFrame &frame) {
    if (frame.format != video::CapturedFrame::Format::BGRA) {
        spdlog::error("[AlphaPack] Cannot pack a non-BGRA frame (format={}); dropping the frame",
                      static_cast<int>(frame.format));
        return false;
    }

    // A Spout frame received over the GPU route carries its pixels as a texture
    // and no host bytes. The sender's alpha convention is decided from PIXELS, so
    // while the convention is still open the frame comes back to the host and
    // this same method then runs on the bytes - which is why the byte-exact CPU
    // contracts apply unchanged to it. Once the convention is decided the texture
    // is packed where it lies, below, and nothing is staged.
    video::CapturedFrame hostFrame;
    if (frame.texture && frame.data.empty() &&
        packedAlphaAssociation_.load(std::memory_order_relaxed) ==
            AlphaSourceAssociation::Undecided) {
        if (!gpuPacker_.readbackBgra(
                frame.texture.get(), frame.width, frame.height, hostFrame.data)) {
            spdlog::error(
                "[AlphaPack] Could not read a {}x{} texture-only frame back to classify its alpha "
                "convention; dropping it and retrying on the next frame",
                frame.width,
                frame.height);
            return false;
        }
        hostFrame.width = frame.width;
        hostFrame.height = frame.height;
        hostFrame.stride = frame.width * 4;
        hostFrame.format = video::CapturedFrame::Format::BGRA;
        hostFrame.timestamp = frame.timestamp;
        hostFrame.timestampIsSteadyClock = frame.timestampIsSteadyClock;
        hostFrame.captureEntryTimestamp = frame.captureEntryTimestamp;
        // Depth one, and not a loop: the inner call is handed a frame with bytes
        // and no texture, so it cannot come back through this branch - and if the
        // bytes still cannot be classified, the inner call says so and drops it.
        return packAlphaFrameForHq(hostFrame);
    }

    video::AlphaAssociation association = video::AlphaAssociation::Premultiplied;
    bool decidedNow = false;
    if (packedAlphaAssociation_.load(std::memory_order_relaxed) ==
        AlphaSourceAssociation::Undecided) {
        if (!video::detectAlphaAssociation(
                frame.data.data(),
                frame.data.size(),
                frame.width,
                frame.height,
                static_cast<std::size_t>(frame.stride),
                association)) {
            // Nothing is cached here on purpose: an unreadable frame proves
            // nothing, and caching the premultiplied default from one would
            // divide a straight sender's colours for the rest of the stream.
            spdlog::error(
                "[AlphaPack] Cannot classify the alpha convention of an unreadable {}x{} frame "
                "(stride={}, bytes={}); dropping it and retrying on the next frame",
                frame.width,
                frame.height,
                frame.stride,
                frame.data.size());
            return false;
        }
        decidedNow = true;
    } else {
        association =
            packedAlphaAssociation_.load(std::memory_order_relaxed) == AlphaSourceAssociation::Straight
            ? video::AlphaAssociation::Straight
            : video::AlphaAssociation::Premultiplied;
    }

    // The geometry the encoder is configured for, which the packed frame MUST
    // match: the encoder sizes its sample from its own config and refuses a
    // passthrough it cannot resample, so a frame packed at the capture geometry
    // would be refused on every frame. These are BASE dimensions, the same two
    // numbers the call site derives primaryFrameWidth/Height from.
    const int outputBaseWidth =
        activeHqWidth_ > 0 ? activeHqWidth_ : std::max(2, videoConfig_.width & ~1);
    const int outputBaseHeight =
        activeHqHeight_ > 0 ? activeHqHeight_ : std::max(2, videoConfig_.height & ~1);
    const bool needsScale =
        outputBaseWidth != frame.width || outputBaseHeight != frame.height;

    // Whether this frame's packed output can go to the encoder as a TEXTURE rather
    // than being read back to the host first. Asked of the encoder, with this
    // frame's OWN wire geometry, rather than assumed: the external FFmpeg child is
    // fed on a pipe and a software MFT converts on the CPU, so both answer false;
    // a geometry the transform will not take answers false too, which keeps the
    // refusal off the frame path; and while the transform still holds the sample of
    // the previous hand-off it answers false as well, so the surface the packer
    // would write is not one that sample still references.
    const bool textureHandoff = gpuPacker_.available() &&
        videoEncoder_.acceptsPackedNv12Texture(outputBaseWidth * 2, outputBaseHeight);

    // The frame's own NV12 size is the size the encoder will be handed, and the
    // declaration below is where it is written down, from these same two numbers.

    // The GPU pass first, then the CPU kernel. `packToNv12` touches its output
    // only after every stage succeeded, so a failed GPU pack leaves the buffer
    // untouched and the fallback below fills it from scratch.
    bool packed = false;
    // True when this frame was packed into the packer's texture and the encoder is
    // to be handed that surface, with no host bytes at either end.
    bool packedToTexture = false;
    if (frame.texture && frame.data.empty()) {
        // The texture route: the sender's pixels are already on this device, so
        // the fused scale pack reads them through a view and there is no upload
        // at all. Only the alpha convention's own classification above ever
        // stages them, and only while the convention is still open. The scaled
        // overload covers the identity case too - a destination equal to the
        // source is an axis map with zero weights, not a second code path.
        //
        // No CPU fallback here, on purpose: there are no bytes to fall back to,
        // and a buffer the pack did not write must not reach the encoder.
        if (textureHandoff) {
            packedToTexture = gpuPacker_.packToPackedTexture(frame.texture.get(),
                                                             frame.width,
                                                             frame.height,
                                                             outputBaseWidth,
                                                             outputBaseHeight,
                                                             association);
            if (!packedToTexture) {
                // Rate-limited like every other per-frame log in this path: a
                // sustained refusal would otherwise write 60 warn lines a second.
                static std::atomic<int> handoffPackFailureLog{0};
                if (handoffPackFailureLog.fetch_add(1, std::memory_order_relaxed) % 100 == 0) {
                    spdlog::warn(
                        "[AlphaPack] The zero-copy pack could not write the {}x{} texture-only frame "
                        "configured {}x{}; falling back to the readback for this frame",
                        frame.width,
                        frame.height,
                        outputBaseWidth,
                        outputBaseHeight);
                }
            }
        }
        if (!packedToTexture) {
            packed = gpuPacker_.available() &&
                gpuPacker_.packScaledToNv12(frame.texture.get(),
                                            frame.width,
                                            frame.height,
                                            outputBaseWidth,
                                            outputBaseHeight,
                                            association,
                                            packedFrame_.data);
        }
        if (!packed && !packedToTexture) {
            spdlog::error(
                "[AlphaPack] The fused GPU pack could not read the {}x{} texture-only frame "
                "configured {}x{}; dropping it",
                frame.width,
                frame.height,
                outputBaseWidth,
                outputBaseHeight);
            return false;
        }
    } else if (gpuPacker_.available()) {
        if (textureHandoff) {
            packedToTexture = gpuPacker_.packToPackedTexture(
                frame,
                needsScale ? outputBaseWidth : 0,
                needsScale ? outputBaseHeight : 0,
                association);
        }
        if (!packedToTexture) {
            packed = needsScale
                ? gpuPacker_.packScaledToNv12(frame, outputBaseWidth, outputBaseHeight,
                                              association, packedFrame_.data)
                : gpuPacker_.packToNv12(frame, association, packedFrame_.data);
        }
    }
    if (!packed && !packedToTexture && needsScale) {
        // The fallback chain's CPU-scale step, reached through the accessor for
        // the ONE scale in the tree rather than through a second implementation
        // of the same arithmetic - two copies of one algorithm can drift
        // silently, which is how a chroma defect survived a green gate here.
        //
        // This is NOT a borrowed buffer, which is why nothing here can dangle:
        // std::vector::swap transfers ownership, so exactly one vector owns the
        // storage at each instant and both are locals. packToNv12 copies the bytes
        // out before returning, so no path retains the scaled frame. The second swap
        // returns storage; an early return would only force a reallocation next
        // frame, never a stale read.
        static thread_local std::vector<uint8_t> scaledBase;
        scaledBase.resize(static_cast<std::size_t>(outputBaseWidth) *
                          static_cast<std::size_t>(outputBaseHeight) * 4u);
        video::scaleBgraAspectFit(frame.data.data(),
                                  frame.width,
                                  frame.height,
                                  frame.stride,
                                  scaledBase.data(),
                                  outputBaseWidth,
                                  outputBaseHeight,
                                  outputBaseWidth * 4,
                                  videoConfig_);

        video::CapturedFrame scaled;
        scaled.width = outputBaseWidth;
        scaled.height = outputBaseHeight;
        scaled.stride = outputBaseWidth * 4;
        scaled.format = video::CapturedFrame::Format::BGRA;
        scaled.data.swap(scaledBase);
        spdlog::warn(
            "[AlphaPack] The fused GPU scale pack did not run for a {}x{} capture configured {}x{}; "
            "scaling on the CPU and packing by whichever step works",
            frame.width,
            frame.height,
            outputBaseWidth,
            outputBaseHeight);
        if (gpuPacker_.available()) {
            packed = gpuPacker_.packToNv12(scaled, association, packedFrame_.data);
        }
        const int maskCeiling = packedAlphaShoulderClampEnabled()
            ? video::nv12_kernel_detail::kDefaultMaskOpaqueCeiling
            : 255;
        if (!packed) {
            packed = video::fuseToPackedNv12(scaled.data.data(),
                                             scaled.data.size(),
                                             outputBaseWidth,
                                             outputBaseHeight,
                                             static_cast<std::size_t>(scaled.stride),
                                             association,
                                             packedFrame_.data,
                                             maskCeiling);
        }
        scaledBase.swap(scaled.data);
        if (!packed) {
            spdlog::error(
                "[AlphaPack] Both the GPU and the CPU pack failed for a {}x{} capture scaled to "
                "{}x{}; dropping the frame",
                frame.width,
                frame.height,
                outputBaseWidth,
                outputBaseHeight);
            return false;
        }
    }
    if (!packed && !packedToTexture) {
        const int maskCeiling = packedAlphaShoulderClampEnabled()
            ? video::nv12_kernel_detail::kDefaultMaskOpaqueCeiling
            : 255;
        packed = video::fuseToPackedNv12(
            frame.data.data(),
            frame.data.size(),
            frame.width,
            frame.height,
            static_cast<std::size_t>(frame.stride),
            association,
            packedFrame_.data,
            maskCeiling);
    }
    if (!packed && !packedToTexture) {
        spdlog::error(
            "[AlphaPack] Fused pack-and-convert failed for {}x{} (stride={}, bytes={}); dropping the frame",
            frame.width,
            frame.height,
            frame.stride,
            frame.data.size());
        return false;
    }

    // Catch a wrongly sized packed buffer before the encoder, BEFORE caching the
    // association: a failed pack must not latch the convention. Declare from the
    // geometry this pass PRODUCED; declaring from the capture (before F146)
    // misdescribed scaled packs and both ingest paths refused them far from here.
    // For the zero-copy route, check the produced surface's extent instead. Not
    // lastBytesOut() == packedNv12Bytes(same numbers): that is true by construction
    // and would be a gate that can never fail.
    if (packedToTexture) {
        ID3D11Texture2D *surface = gpuPacker_.outputTexture();
        D3D11_TEXTURE2D_DESC surfaceDesc{};
        if (surface == nullptr) {
            spdlog::error("[AlphaPack] The zero-copy pack reported a surface it did not produce; "
                          "dropping the frame");
            return false;
        }
        surface->GetDesc(&surfaceDesc);
        const int wireWidth = outputBaseWidth * 2;
        if (surfaceDesc.Format != DXGI_FORMAT_NV12 ||
            surfaceDesc.Width != static_cast<UINT>(wireWidth) ||
            surfaceDesc.Height != static_cast<UINT>(outputBaseHeight)) {
            spdlog::error(
                "[AlphaPack] The zero-copy pack produced a {}x{} ({}) surface for a {}x{} frame; "
                "dropping the frame rather than handing the encoder a wrongly sized surface",
                surfaceDesc.Width,
                surfaceDesc.Height,
                static_cast<int>(surfaceDesc.Format),
                wireWidth,
                outputBaseHeight);
            return false;
        }
    } else if (!video::declarePackedFrameGeometry(packedFrame_, outputBaseWidth, outputBaseHeight)) {
        spdlog::error(
            "[AlphaPack] Fused pack produced {} bytes for a {}x{} frame, which owes {}; "
            "dropping the frame rather than handing the encoder a wrongly sized buffer",
            packedFrame_.data.size(),
            packedFrame_.width,
            packedFrame_.height,
            video::nv12FrameBytes(packedFrame_.width, packedFrame_.height));
        return false;
    }

    if (decidedNow) {
        packedAlphaAssociation_.store(
            association == video::AlphaAssociation::Straight
                ? AlphaSourceAssociation::Straight
                : AlphaSourceAssociation::Premultiplied,
            std::memory_order_relaxed);
        if (association == video::AlphaAssociation::Straight) {
            spdlog::info(
                "[AlphaPack] Captured sender is straight (unassociated) alpha; the packed colour half is copied unchanged");
        } else {
            // The one-sidedness of the detector is worth stating once per stream:
            // this branch also covers a sender that merely never exceeded its own
            // alpha, and dividing such a sender brightens its soft edges.
            spdlog::warn(
                "[AlphaPack] No captured pixel is brighter than its own alpha, which is only consistent with "
                "premultiplied alpha (the detector is one-sided); un-premultiplying the packed colour half for this "
                "stream. A straight-alpha sender whose partial pixels never exceed their alpha would be brightened "
                "into halos by this choice");
        }
    }

    packedFrame_.format = video::CapturedFrame::Format::NV12;
    packedFrame_.timestamp = frame.timestamp;
    return true;
}

video::EncoderConfig VersusApp::primaryEncoderConfigForActiveSource(
    const video::EncoderConfig &config) const {
    video::EncoderConfig primary = primaryVideoEncoderConfig(config);
    const VideoSourceMode mode = activeVideoSourceMode_.load(std::memory_order_acquire);
    if (gpuPacker_.available() &&
        config.alphaPacking == video::AlphaPacking::None &&
        !usesVp9AlphaTrack(config) &&
        config.alphaBackgroundMode == video::AlphaBackgroundMode::None &&
        (mode == VideoSourceMode::Window || mode == VideoSourceMode::Camera) &&
        // PrintWindow compatibility capture delivers host BGRA, not a resident
        // texture. Preferring NV12 there would only force convertBGRAtoNV12 on
        // every frame; the RGB32 path consumes the BGRA host bytes directly.
        !(mode == VideoSourceMode::Window && windowCapture_.usingCompatibilityCapture())) {
        primary.prefersNv12Frames = true;
    }
    return primary;
}

bool VersusApp::prepareOpaqueTextureFrameForHq(const video::CapturedFrame &frame,
                                               int dstWidth,
                                               int dstHeight,
                                               ID3D11Texture2D *&surfaceOut,
                                               bool &handoffOut) {
    surfaceOut = nullptr;
    handoffOut = false;
    if (!frame.texture || !gpuPacker_.available() || dstWidth <= 0 || dstHeight <= 0) {
        return false;
    }

    const bool textureHandoff = videoEncoder_.acceptsPackedNv12Texture(dstWidth, dstHeight);
    if (textureHandoff && handedSourceTexture_) {
        // The encoder has confirmed the previous hand-off's sample is gone, so the
        // capture slot it pinned may be reused now.
        handedSourceTexture_.reset();
    }
    if (frame.format == video::CapturedFrame::Format::NV12) {
        if (textureHandoff) {
            D3D11_TEXTURE2D_DESC desc{};
            frame.texture->GetDesc(&desc);
            if (desc.Format == DXGI_FORMAT_NV12 &&
                desc.Width == static_cast<UINT>(dstWidth) &&
                desc.Height == static_cast<UINT>(dstHeight)) {
                // Direct zero-shader hand-off: the camera already produced an
                // NV12 surface on the shared device at the exact encoder geometry.
                // Pin the capture-owned shared_ptr until the encoder confirms the
                // sample is released (see handedSourceTexture_).
                surfaceOut = frame.texture.get();
                handoffOut = true;
                handedSourceTexture_ = frame.texture;
                packedFrame_.timestamp = frame.timestamp;
                return true;
            }
            if (gpuPacker_.scaleNv12ToTexture(
                    frame.texture.get(), frame.width, frame.height, dstWidth, dstHeight)) {
                ID3D11Texture2D *surface = gpuPacker_.outputTexture();
                if (surface) {
                    D3D11_TEXTURE2D_DESC surfaceDesc{};
                    surface->GetDesc(&surfaceDesc);
                    if (surfaceDesc.Format == DXGI_FORMAT_NV12 &&
                        surfaceDesc.Width == static_cast<UINT>(dstWidth) &&
                        surfaceDesc.Height == static_cast<UINT>(dstHeight)) {
                        surfaceOut = surface;
                        handoffOut = true;
                        packedFrame_.timestamp = frame.timestamp;
                        return true;
                    }
                }
            }
        }
        if (!gpuPacker_.scaleNv12ToHost(
                frame.texture.get(), frame.width, frame.height, dstWidth, dstHeight,
                packedFrame_.data)) {
            spdlog::error(
                "[VideoPath] GPU NV12 scale/readback failed for {}x{} texture configured {}x{}; dropping frame",
                frame.width, frame.height, dstWidth, dstHeight);
            return false;
        }
    } else if (frame.format == video::CapturedFrame::Format::BGRA) {
        if (textureHandoff &&
            gpuPacker_.convertOpaqueToNv12Texture(
                frame.texture.get(), frame.width, frame.height, dstWidth, dstHeight)) {
            ID3D11Texture2D *surface = gpuPacker_.outputTexture();
            if (surface) {
                D3D11_TEXTURE2D_DESC surfaceDesc{};
                surface->GetDesc(&surfaceDesc);
                if (surfaceDesc.Format == DXGI_FORMAT_NV12 &&
                    surfaceDesc.Width == static_cast<UINT>(dstWidth) &&
                    surfaceDesc.Height == static_cast<UINT>(dstHeight)) {
                    surfaceOut = surface;
                    handoffOut = true;
                    packedFrame_.timestamp = frame.timestamp;
                    return true;
                }
            }
        }
        if (!gpuPacker_.convertOpaqueToNv12(
                frame.texture.get(), frame.width, frame.height, dstWidth, dstHeight,
                packedFrame_.data)) {
            spdlog::error(
                "[VideoPath] GPU opaque BGRA->NV12 readback failed for {}x{} texture configured {}x{}; dropping frame",
                frame.width, frame.height, dstWidth, dstHeight);
            return false;
        }
    } else {
        spdlog::error(
            "[VideoPath] Unsupported texture-only frame format {} for non-packed HQ encode; dropping frame",
            static_cast<int>(frame.format));
        return false;
    }

    const size_t expectedBytes = video::nv12FrameBytes(dstWidth, dstHeight);
    if (packedFrame_.data.size() != expectedBytes) {
        spdlog::error(
            "[VideoPath] GPU opaque NV12 pass produced {} bytes for {}x{} (expected {}); dropping frame",
            packedFrame_.data.size(), dstWidth, dstHeight, expectedBytes);
        return false;
    }
    packedFrame_.width = dstWidth;
    packedFrame_.height = dstHeight;
    packedFrame_.stride = dstWidth;
    packedFrame_.format = video::CapturedFrame::Format::NV12;
    packedFrame_.timestamp = frame.timestamp;
    packedFrame_.timestampIsSteadyClock = frame.timestampIsSteadyClock;
    packedFrame_.captureEntryTimestamp = frame.captureEntryTimestamp;
    return true;
}

bool VersusApp::encodeAndSendVideoFrame(const video::CapturedFrame &frame,
                                        bool forceKeyframe,
                                        int64_t outputTimestamp,
                                        versus::diag::FramePhases *phases) {
    if (!live_) {
        return false;
    }

    const int64_t frameOutputTimestamp =
        outputTimestamp == std::numeric_limits<int64_t>::min()
        ? frame.timestamp
        : outputTimestamp;
    if (frameOutputTimestamp == std::numeric_limits<int64_t>::min()) {
        return false;
    }

    const auto totalStart = std::chrono::steady_clock::now();
    // Microsecond origin for the phase counters. The millisecond values below
    // stay as they are for the existing [VideoPath] line.
    const int64_t totalStartUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                     totalStart.time_since_epoch())
                                     .count();
    int64_t lockWaitElapsedMs = 0;
    int64_t hqEncodeElapsedMs = 0;
    int64_t lqEncodeElapsedMs = 0;
    int64_t sendElapsedMs = 0;
    int64_t encodeElapsedUs = 0;
    int64_t sendElapsedUs = 0;
    // Fill in when packing ran this frame; the phase record is emitted after the
    // HQ branch closes, so it has to outlive that block.
    int64_t fuseUs = 0;
    // The GPU pack dispatch, in microseconds, and whether that is a resolved
    // sample. Read from the packer straight after the pack for the same reason
    // fuseUs is measured there: it belongs to this frame's pack, and the next
    // frame's pack overwrites it. Zero with `gpuPackResolved` false is "not
    // measured", which the diag line counts rather than averaging.
    int64_t gpuPackUs = 0;
    bool gpuPackAttempted = false;
    bool gpuPackResolved = false;

    struct VideoPeerCandidate {
        std::string mapKey;
        std::shared_ptr<PeerSession> peer;
        bool activeVideo = false;
    };
    std::function<void()> beforeActiveVideoTrackQuery;
    {
        std::lock_guard<std::mutex> hookLock(roomQualityArchitectureTestHookMutex_);
        beforeActiveVideoTrackQuery = beforePeerActiveVideoTrackQueryForTesting_;
    }
    std::vector<VideoPeerCandidate> candidates;
    {
        std::lock_guard<std::mutex> peersLock(peerSessionsMutex_);
        candidates.reserve(peerSessions_.size());
        for (const auto &entry : peerSessions_) {
            if (entry.second) {
                candidates.push_back({entry.first, entry.second, false});
            }
        }
    }
    for (auto &candidate : candidates) {
        const auto &peer = candidate.peer;
        if (!peer) {
            continue;
        }
        std::unique_lock<std::recursive_mutex> clientLock(
            peer->clientOperationMutex,
            std::try_to_lock);
        if (clientLock.owns_lock() && peer->client) {
            if (beforeActiveVideoTrackQuery) {
                beforeActiveVideoTrackQuery();
            }
            const bool activeVideo = peer->client->hasActiveVideoTrack();
            const bool activeAudio = peer->client->hasActiveAudioTrack();
            peer->lastObservedVideoTrackActive.store(
                activeVideo,
                std::memory_order_relaxed);
            peer->lastObservedAudioTrackActive.store(
                activeAudio,
                std::memory_order_relaxed);
        }
        candidate.activeVideo = peer->lastObservedVideoTrackActive.load(
            std::memory_order_relaxed);
    }

    const auto enterEncodeStage = [this](EncodeStage stage) {
        encodeStageEnteredMs_.store(steadyNowMs(), std::memory_order_relaxed);
        encodeStage_.store(static_cast<uint8_t>(stage), std::memory_order_release);
    };
    struct EncodeStageGuard {
        std::atomic<uint8_t> &stage;
        std::atomic<int64_t> &enteredMs;
        ~EncodeStageGuard() {
            stage.store(static_cast<uint8_t>(EncodeStage::Idle), std::memory_order_release);
            enteredMs.store(0, std::memory_order_relaxed);
        }
    } encodeStageGuard{encodeStage_, encodeStageEnteredMs_};

    enterEncodeStage(EncodeStage::LockWait);
    const auto lockWaitStart = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(videoSendMutex_);
    lockWaitElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - lockWaitStart)
                            .count();
    if (!live_) {
        return false;
    }
    // A reconfiguration can hold this lock for hundreds of milliseconds.
    // Discard a scheduled slot that expired while waiting, before consuming
    // keyframe requests or admitting an alpha pair. The worker will select the
    // latest image for its next slot. Unscheduled callers use source timestamps
    // that need not share the output clock's epoch.
    if (outputTimestamp != std::numeric_limits<int64_t>::min() &&
        outputFrameSlotExpired(outputTimestamp, std::chrono::steady_clock::now(),
                               outputFrameInterval(videoConfig_.frameRate))) {
        detail::FrameTrace::instance().record("expired", &frame, outputTimestamp);
        // The frame was discarded rather than encoded late, so it reached neither
        // the encoder nor the wire. Count it here: the QA frame trace this also
        // records into is opt-in and closed in ordinary runs, which is why this
        // loss was previously invisible to the operator.
        videoFramesDroppedExpiredSlot_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool renegotiateH264CodecFallback = false;
    std::unique_lock<std::mutex> decisionLock(roomQualityDecisionMutex_);
    const RoomQualityDecision roomQuality = roomQualityState_.decision;
    const bool lqRoutingAllowed = lqRoutingAllowedLocked(roomQuality);

    std::vector<std::shared_ptr<PeerSession>> hqPeers;
    std::vector<std::shared_ptr<PeerSession>> lqPeers;
    {
        std::lock_guard<std::mutex> peersLock(peerSessionsMutex_);
        hqPeers.reserve(candidates.size());
        lqPeers.reserve(candidates.size());
        for (const auto &candidate : candidates) {
            const auto current = peerSessions_.find(candidate.mapKey);
            if (current == peerSessions_.end() ||
                current->second != candidate.peer ||
                !candidate.activeVideo) {
                continue;
            }
            const auto &peer = current->second;
            const PeerRouteState route{
                peer->roomMode,
                lqRoutingAllowed,
                peer->initReceived.load(std::memory_order_relaxed),
                peer->roleValid.load(std::memory_order_relaxed),
                peer->role.load(std::memory_order_relaxed),
                peer->videoEnabled.load(std::memory_order_relaxed),
                peer->audioEnabled.load(std::memory_order_relaxed)};
            if (!canSendVideo(route)) {
                continue;
            }

            const int requestedVideoBitrate = peer->requestedVideoBitrateKbps.load(std::memory_order_relaxed);
            if (requestedVideoBitrate == 0) {
                continue;
            }
            const StreamTier tier = roomQualityPeerTierLocked(
                peer,
                roomQuality,
                lqRoutingAllowed);
            peer->assignedTier.store(tier, std::memory_order_relaxed);
            if (tier == StreamTier::HQ) {
                hqPeers.push_back(peer);
            } else if (tier == StreamTier::LQ) {
                lqPeers.push_back(peer);
            }
        }
    }
    decisionLock.unlock();

    const auto external = externalOutput_.load();
    const bool externalVideo = external && external->wantsVideo();
    if (hqPeers.empty() && lqPeers.empty() && !externalVideo) {
        shutdownLqEncoderLocked();
        return false;
    }

    enterEncodeStage(EncodeStage::Adapt);
    const int64_t nowMs = steadyNowMs();

    if (!hqPeers.empty() || externalVideo) {
        if (!adaptHqEncoderToFrameLocked(frame, nowMs)) {
            return false;
        }
    }

    bool requestKeyframe = forceKeyframe || pendingGlobalKeyframe_.exchange(false, std::memory_order_relaxed);

    video::EncodedPacket hqPacket;
    video::EncodedPacket lqPacket;
    bool haveLqPacket = false;
    // The external FFmpeg path can answer a call with more than one packet:
    // packets it parsed for earlier frames while waiting for this one's, then
    // this frame's own. They are dispatched in that order, so delivery order
    // is submission order even when the encode call batches.
    std::vector<video::EncodedPacket> hqPacketsToSend;
    std::size_t hqPacketBytes = 0;

    const bool alphaWorkflowForFrame = !hqPeers.empty() && usesVp9AlphaTrack(videoConfig_);
    // Whether the primary stream packs this frame. This MUST read
    // videoConfig_.alphaPacking, the app's BASE state: primaryVideoEncoderConfig()
    // clears alphaPacking on the copy it returns, so a check against the config
    // handed to the encoder would read None forever and packing would silently
    // never happen. The alpha track is a property of the HQ stream alone, so the
    // LQ encoder below never packs.
    const bool packingPrimaryFrame =
        !hqPeers.empty() &&
        videoConfig_.alphaPacking == video::AlphaPacking::SideBySideHorizontal;
    // BASE geometry, because the alpha track's dimensions are derived from it
    // and packing never applies to the alpha track.
    const int primaryFrameWidth = activeHqWidth_ > 0
        ? activeHqWidth_
        : std::max(2, videoConfig_.width & ~1);
    const int primaryFrameHeight = activeHqHeight_ > 0
        ? activeHqHeight_
        : std::max(2, videoConfig_.height & ~1);
    // What the primary encoder actually emits, which is what a peer received
    // and what lastSentWidth_/Height_ must therefore record. Declared outside
    // the HQ branch below because the phase record is emitted after that branch
    // closes and checks the NV12 size invariant against this geometry.
    const int primaryWireWidth = packedFrameWidth(videoConfig_, primaryFrameWidth);
    const int primaryWireHeight = packedFrameHeight(videoConfig_, primaryFrameHeight);
    AlphaFrameAdmission alphaFrameAdmission;
    if (alphaWorkflowForFrame) {
        if (requestKeyframe) {
            std::lock_guard<std::mutex> alphaEncoderLock(alphaEncoderMutex_);
            // The protected VP9 contract is explicit and non-overrideable;
            // every other backend must honor a real keyframe request.
            if (!videoEncoderAlpha_.guaranteesEveryFrameKeyframe()) {
                videoEncoderAlpha_.requestKeyframe();
            }
        }
        const auto [alphaWidth, alphaHeight] =
            alphaTrackDimensions(videoConfig_, primaryFrameWidth, primaryFrameHeight);
        if (buildAspectFitAlphaPlane(frame, alphaWidth, alphaHeight, alphaGrayBuffer_)) {
            // Start the independent alpha encoder before the primary encode so
            // both pipelines overlap. Dispatch remains delayed until the exact
            // generation+admission mate from each encoder has completed.
            alphaFrameAdmission = queueAlphaEncodeFrame(
                alphaWidth,
                alphaHeight,
                frameOutputTimestamp,
                std::move(alphaGrayBuffer_));
        }
    }

    if (!hqPeers.empty() || externalVideo) {
        const bool externalFfmpegEncoder =
            videoEncoder_.activeEncoderName().find("FFmpeg") != std::string::npos;
        auto fallbackUnstableSoftwareCodec = [&](const char *reason) {
            if (videoEncoder_.activeCodec() == video::VideoCodec::H264) {
                return false;
            }
            if (usesVp9AlphaTrack(videoConfig_)) {
                const video::EncoderConfig recoveryConfig = primaryEncoderConfigForActiveSource(videoConfig_);
                spdlog::warn("[App] {}. Restarting the {} color encoder while preserving alpha",
                             reason,
                             videoCodecName(videoConfig_.codec));
                videoEncoder_.shutdown();
                if (videoEncoder_.initialize(recoveryConfig)) {
                    // BASE width: recoveryConfig carries the doubled packed width,
                    // which is exactly what activeHq*_ must not record.
                    activeHqWidth_ = std::max(2, videoConfig_.width & ~1);
                    activeHqHeight_ = std::max(2, videoConfig_.height & ~1);
                    publishVideoStateSnapshotLocked();
                    softwareExternalEncodeFailCount_ = 0;
                    softwareExternalFailWindowStartMs_ = 0;
                    softwareOverloadSamples_.store(0, std::memory_order_relaxed);
                    pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                    lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
                    emitRuntimeEvent(
                        "VP9 color encoder was restarted after a hard failure; alpha remained enabled.",
                        false);
                    return false;
                }

                const int64_t warnNowMs = steadyNowMs();
                const int64_t lastWarnMs = lastAlphaWarningMs_.load(std::memory_order_relaxed);
                if (lastWarnMs == 0 || (warnNowMs - lastWarnMs) > 15000) {
                    lastAlphaWarningMs_.store(warnNowMs, std::memory_order_relaxed);
                    emitRuntimeEvent(
                        "VP9 color encoder failed and could not be restarted while alpha was enabled.",
                        true);
                }
                softwareExternalEncodeFailCount_ = 0;
                softwareExternalFailWindowStartMs_ = 0;
                spdlog::error("[App] {}. Failed to restart the VP9 color encoder", reason);
                return false;
            }

            video::EncoderConfig fallbackConfig = videoConfig_;
            fallbackConfig.codec = video::VideoCodec::H264;
            fallbackConfig.enableAlpha = false;
            fallbackConfig.forceFfmpegNvenc = false;

            videoEncoder_.shutdown();
            // Only the config handed to the encoder goes through the packing
            // seam; fallbackConfig stays BASE because it is stored into
            // videoConfig_ below.
            if (!videoEncoder_.initialize(primaryEncoderConfigForActiveSource(fallbackConfig))) {
                spdlog::error("[App] {} but H.264 fallback initialization failed", reason);
                return false;
            }

            videoConfig_ = fallbackConfig;
            updateRoomQualityDecisionForCodecLocked();
            publishVideoStateSnapshotLocked();
            softwareExternalEncodeFailCount_ = 0;
            softwareExternalFailWindowStartMs_ = 0;
            softwareOverloadSamples_.store(0, std::memory_order_relaxed);
            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
            lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
            emitRuntimeEvent("Software fallback encoder was unstable; switched to H.264 for stability.", false);
            spdlog::warn("[App] {}. Switched to '{}' ({})",
                         reason,
                         videoEncoder_.activeEncoderName(),
                         videoEncoder_.activeCodecName());
            return true;
        };
        if (keyframe_policy::shouldDispatchEncoderRequest(
                requestKeyframe,
                externalFfmpegEncoder,
                videoEncoder_.guaranteesEveryFrameKeyframe())) {
            videoEncoder_.requestKeyframe();
        }

        // The HQ encoder is handed the fused packed 2W x H NV12 frame when
        // packing is on; every other consumer of `frame` in this function (the
        // LQ encode, the frame trace, the send-side bookkeeping) keeps the
        // original base-width frame.
        //
        // `fuseUs` below is the whole fused pass - pack AND BGRA-to-NV12
        // conversion, plus the GPU upload, dispatch and readback when the
        // compute path runs - and the encoder is then handed the bytes with no
        // conversion left to do. That is why `encodeUs` no longer contains the
        // conversion it used to.
        const video::CapturedFrame *hqInputFrame = &frame;
        // Set when a GPU pass (packed SBS or opaque Window/Camera NV12) handed
        // its surface over instead of host bytes, so the encode below takes the
        // zero-copy entry point rather than a buffer.
        bool packedHandoff = false;
        ID3D11Texture2D *handoffSurface = nullptr;
        const bool opaqueTexturePrimaryFrame =
            !packingPrimaryFrame && frame.texture && frame.data.empty();
        // Recorded for every HQ frame, so the pack/GPU conversion cost is known
        // even when packing is off.
        enterEncodeStage(EncodeStage::PrepareGpu);
        const auto fuseStart = std::chrono::steady_clock::now();
        bool packOk = true;
        if (packingPrimaryFrame) {
            packOk = packAlphaFrameForHq(frame);
        } else if (opaqueTexturePrimaryFrame) {
            packOk = prepareOpaqueTextureFrameForHq(
                frame, primaryFrameWidth, primaryFrameHeight, handoffSurface, packedHandoff);
        }
        fuseUs = std::chrono::duration_cast<std::chrono::microseconds>(
                     std::chrono::steady_clock::now() - fuseStart)
                     .count();
        if ((packingPrimaryFrame || opaqueTexturePrimaryFrame) && packOk) {
            // The packer's own GPU interval for the pass that just produced this
            // frame's bytes/surface. It is the PREVIOUS pass's dispatch by construction -
            // an interval cannot be read in the submission that opens it - which is
            // stated on lastDispatchUs() and is invisible in a 5 s window.
            gpuPackAttempted = gpuPacker_.gpuTimingAvailable();
            gpuPackUs = gpuPacker_.lastDispatchUs();
            gpuPackResolved = gpuPacker_.lastDispatchWasMeasured();
        }
        if (packingPrimaryFrame) {
            if (!packOk) {
                // Dropping the frame is the only safe option: an unpacked or
                // wrongly sized buffer would be accepted by the encoder, which
                // sizes its sample from its own config, and would ship a wrong
                // picture rather than failing.
                return false;
            }
            // Which transport produced this frame is the PACKER's answer, not a
            // re-decision here: a texture-only pack leaves the bytes stale (and
            // the encoder takes the surface instead), and handing the stale buffer
            // to the byte path would ship the previous frame.
            packedHandoff = gpuPacker_.lastPackWroteTextureOnly();
            if (packedHandoff) {
                handoffSurface = gpuPacker_.outputTexture();
            } else {
                hqInputFrame = &packedFrame_;
            }
        } else if (opaqueTexturePrimaryFrame) {
            if (!packOk) {
                return false;
            }
            if (!packedHandoff) {
                hqInputFrame = &packedFrame_;
            }
        }

        // Packing doubles the width the primary encoder is handed, so the geometry
        // is worth naming once on the success path: the next [AlphaPack] verdict
        // states the alpha association but not the dimensions, and the only other
        // geometry message fires when the ceiling is exceeded, which leaves a
        // working run with nothing to read. This sits beside the pack site rather
        // than inside the LQ branch below, so that a packed run with no LQ peers
        // still reports its geometry.
        if (packingPrimaryFrame &&
            !packedGeometryLogged_.load(std::memory_order_relaxed)) {
            packedGeometryLogged_.store(true, std::memory_order_relaxed);
            spdlog::info("[AlphaPack] Packing {}x{} -> {}x{} (HQ)",
                         primaryFrameWidth,
                         primaryFrameHeight,
                         primaryWireWidth,
                         primaryWireHeight);
        }

        enterEncodeStage(EncodeStage::EncodeHq);
        const auto encodeStart = std::chrono::steady_clock::now();
        const bool hardwareEncodingBefore = videoEncoder_.isHardwareEncoderActive();
        const int64_t encoderSourceTimestamp = alphaFrameAdmission.valid()
            ? alphaFrameAdmission.sourceTimestamp
            : frameOutputTimestamp;
        detail::FrameTrace::instance().record("submit", &frame, encoderSourceTimestamp);
        bool encodeOk = (packedHandoff && handoffSurface != nullptr)
            ? videoEncoder_.encodePackedTextureWithSourceTimestamp(
                  handoffSurface,
                  primaryWireWidth,
                  primaryWireHeight,
                  packedFrame_.timestamp,
                  hqPacket,
                  encoderSourceTimestamp)
            : videoEncoder_.encodeWithSourceTimestamp(
                  *hqInputFrame,
                  hqPacket,
                  encoderSourceTimestamp);
        if (!encodeOk && packedHandoff) {
            // The hand-off was refused after the pack (an allocation failure, a
            // surface this transform will not take). The encoder latches that, so it
            // answers acceptsPackedNv12Texture() false from now on; re-packing THIS
            // frame therefore takes the host-byte path, and the frame is encoded
            // instead of dropped. Failure path only - it costs a second pack once.
            const video::EncodeFailureKind refusal = videoEncoder_.lastEncodeFailureKind();
            // Timeout is deliberately NOT in this set, and must not be added back.
            // A bounded miss is not a lost frame: the transform still holds the input,
            // and the next call's prefetch delivers that frame's packet late. Re-packing
            // it would code the SAME sourceTimestamp a second time one interval later -
            // two packets for one frame, the second one behind the first in the
            // reference chain - which is worse than dropping the one frame. What a miss
            // needs is the surface it was handed left alone until the packet arrives,
            // and that is the ownership rule's job (acceptsPackedNv12Texture refuses
            // the next hand-off) plus the byte pack's own surface (kBytePackSlot).
            if (refusal == video::EncodeFailureKind::InvalidInput ||
                refusal == video::EncodeFailureKind::Unsupported ||
                refusal == video::EncodeFailureKind::Backpressure) {
                static std::atomic<int> handoffFallbackLog{0};
                if (handoffFallbackLog.fetch_add(1, std::memory_order_relaxed) % 100 == 0) {
                    spdlog::warn(
                        "[VideoPath] The NV12 texture hand-off was refused (kind={}); converting "
                        "this frame to host bytes and encoding it once",
                        static_cast<int>(refusal));
                }
                if (packingPrimaryFrame) {
                    if (packAlphaFrameForHq(frame)) {
                        packedHandoff = gpuPacker_.lastPackWroteTextureOnly();
                        if (!packedHandoff) {
                            hqInputFrame = &packedFrame_;
                            encodeOk = videoEncoder_.encodeWithSourceTimestamp(
                                *hqInputFrame, hqPacket, encoderSourceTimestamp);
                        }
                    }
                } else if (opaqueTexturePrimaryFrame) {
                    ID3D11Texture2D *retrySurface = nullptr;
                    bool retryHandoff = false;
                    if (prepareOpaqueTextureFrameForHq(
                            frame, primaryFrameWidth, primaryFrameHeight,
                            retrySurface, retryHandoff) &&
                        !retryHandoff) {
                        packedHandoff = false;
                        hqInputFrame = &packedFrame_;
                        encodeOk = videoEncoder_.encodeWithSourceTimestamp(
                            *hqInputFrame, hqPacket, encoderSourceTimestamp);
                    }
                }
            }
        }
        // The external FFmpeg path may have parsed packets for earlier frames
        // while looking for this one's. Those are older by construction, so
        // they are dispatched first, in order, and the packet this call
        // returned is dispatched last. A caller that never drains starves.
        hqPacketsToSend = videoEncoder_.takePendingPackets();
        if (!hqPacketsToSend.empty()) {
            spdlog::info("[VideoPath] External encoder returned {} earlier packet(s) alongside the submitted frame",
                         hqPacketsToSend.size());
        }
        hqEncodeElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - encodeStart)
                                 .count();
        encodeElapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
                              std::chrono::steady_clock::now() - encodeStart)
                              .count();
        video::EncodeFailureKind encodeFailureKind = videoEncoder_.lastEncodeFailureKind();
        if (!encodeOk && encodeFailureKind == video::EncodeFailureKind::None) {
            encodeFailureKind = video::EncodeFailureKind::Timeout;
        }
        if (!encodeOk) {
            if (encodeFailureKind == video::EncodeFailureKind::Timeout ||
                encodeFailureKind == video::EncodeFailureKind::Backpressure) {
                videoEncodeTimeouts_.fetch_add(1, std::memory_order_relaxed);
            } else {
                videoEncodeFailures_.fetch_add(1, std::memory_order_relaxed);
                videoEncodeHardFailures_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        if (hardwareEncodingBefore && !externalFfmpegEncoder) {
            hardwareEncodeSampleCount_++;
            if (!encodeOk) {
                hardwareEncodeFailCount_++;
            }
            if (!hardwareAutoFallbackTriggered_ && hardwareEncodeSampleCount_ >= kHardwareFailSampleWindow) {
                const double failRate = static_cast<double>(hardwareEncodeFailCount_) /
                                        static_cast<double>(std::max(1, hardwareEncodeSampleCount_));
                if (failRate >= kHardwareFailRatioThreshold) {
                    const std::string unstableEncoder = videoEncoder_.activeEncoderName();
                    const std::string unstableEncoderLower = toLowerCopy(unstableEncoder);
                    spdlog::warn(
                        "[App] Hardware encoder '{}' unstable (failures={}/{} {:.1f}%), attempting hardware-only recovery",
                        unstableEncoder,
                        hardwareEncodeFailCount_,
                        hardwareEncodeSampleCount_,
                        failRate * 100.0);

                    auto reinitAndCheck = [&](const video::EncoderConfig &candidateConfig,
                                              bool rejectSoftware,
                                              bool rejectSameEncoder,
                                              const char *stepLabel,
                                              const char *modeLabel) {
                        videoEncoder_.shutdown();
                        if (!videoEncoder_.initialize(candidateConfig)) {
                            spdlog::warn("[App] {} failed for mode {}", stepLabel, modeLabel);
                            return false;
                        }

                        const std::string candidateName = videoEncoder_.activeEncoderName();
                        const std::string candidateNameLower = toLowerCopy(candidateName);
                        if (rejectSoftware && !videoEncoder_.isHardwareEncoderActive()) {
                            spdlog::warn(
                                "[App] {} for mode {} resolved to software encoder '{}'; rejecting",
                                stepLabel,
                                modeLabel,
                                candidateName);
                            return false;
                        }
                        if (candidateConfig.explicitEncoderSelection &&
                            candidateConfig.preferredHardware != video::HardwareEncoder::None &&
                            !encoderNameMatchesHardwarePreference(candidateName, candidateConfig.preferredHardware)) {
                            spdlog::warn(
                                "[App] {} for mode {} selected mismatched encoder '{}'; rejecting",
                                stepLabel,
                                modeLabel,
                                candidateName);
                            return false;
                        }
                        if (rejectSameEncoder && candidateNameLower == unstableEncoderLower) {
                            spdlog::warn(
                                "[App] {} for mode {} selected the same unstable encoder '{}'; rejecting",
                                stepLabel,
                                modeLabel,
                                candidateName);
                            return false;
                        }
                        return true;
                    };

                    const bool preserveVp9AlphaTrack = usesVp9AlphaTrack(videoConfig_);
                    const auto publishRecoveredConfig = [this, preserveVp9AlphaTrack](
                                                            video::EncoderConfig recoveredConfig) {
                        recoveredConfig.enableAlpha = preserveVp9AlphaTrack;
                        videoConfig_ = std::move(recoveredConfig);
                        updateRoomQualityDecisionForCodecLocked();
                        publishVideoStateSnapshotLocked();
                    };
                    bool switchedToHardware = false;

                    if (hardwareRecoveryAttemptCount_ < kHardwareMaxSelfRecoveries) {
                        video::EncoderConfig selfRecoveryConfig = videoConfig_;
                        selfRecoveryConfig.codec = video::VideoCodec::H264;
                        selfRecoveryConfig.enableAlpha = false;
                        const video::EncoderConfig selfRecoveryEncodedConfig =
                            primaryEncoderConfigForActiveSource(selfRecoveryConfig);
                        if (reinitAndCheck(selfRecoveryEncodedConfig, true, false, "Self-recovery reinit", "current")) {
                            hardwareRecoveryAttemptCount_++;
                            publishRecoveredConfig(selfRecoveryConfig);
                            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                            lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
                            emitRuntimeEvent(
                                "Hardware encoder became unstable; restarted hardware encoder to recover.",
                                false);
                            spdlog::info("[App] Hardware self-recovery succeeded (attempt {}/{}) with '{}'",
                                         hardwareRecoveryAttemptCount_,
                                         kHardwareMaxSelfRecoveries,
                                         videoEncoder_.activeEncoderName());
                            switchedToHardware = true;
                        }
                    }

                    if (!switchedToHardware && !videoConfig_.explicitEncoderSelection) {
                        const std::array<video::HardwareEncoder, 3> hardwareFallbackOrder = {
                            video::HardwareEncoder::QuickSync,
                            video::HardwareEncoder::AMF,
                            video::HardwareEncoder::NVENC};

                        for (const auto mode : hardwareFallbackOrder) {
                            if (mode == videoConfig_.preferredHardware) {
                                continue;
                            }

                            video::EncoderConfig candidateConfig = videoConfig_;
                            candidateConfig.preferredHardware = mode;
                            candidateConfig.codec = video::VideoCodec::H264;
                            candidateConfig.enableAlpha = false;
                            candidateConfig.forceFfmpegNvenc = false;
                            const video::EncoderConfig candidateEncodedConfig =
                                primaryEncoderConfigForActiveSource(candidateConfig);

                            if (!reinitAndCheck(candidateEncodedConfig,
                                                true,
                                                true,
                                                "Alternate hardware recovery",
                                                hardwareEncoderLabel(mode))) {
                                continue;
                            }

                            hardwareRecoveryAttemptCount_ = 0;
                            publishRecoveredConfig(candidateConfig);
                            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                            lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
                            emitRuntimeEvent(
                                "Primary hardware encoder became unstable; switched to alternate hardware encoder.",
                                false);
                            spdlog::info("[App] Switched to alternate hardware encoder '{}'",
                                         videoEncoder_.activeEncoderName());
                            switchedToHardware = true;
                            break;
                        }
                    }

                    if (!switchedToHardware && !videoConfig_.explicitEncoderSelection) {
                        video::EncoderConfig fallbackConfig = videoConfig_;
                        fallbackConfig.preferredHardware = video::HardwareEncoder::None;
                        fallbackConfig.codec = video::VideoCodec::H264;
                        fallbackConfig.enableAlpha = false;
                        fallbackConfig.forceFfmpegNvenc = false;

                        videoEncoder_.shutdown();
                        if (videoEncoder_.initialize(primaryEncoderConfigForActiveSource(fallbackConfig))) {
                            publishRecoveredConfig(fallbackConfig);
                            hardwareAutoFallbackTriggered_ = true;
                            hardwareRecoveryAttemptCount_ = 0;
                            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                            lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
                            emitRuntimeEvent(
                                "All hardware encoder options were unstable; switched to software H.264.",
                                false);
                            spdlog::warn("[App] All hardware fallback options failed; switched to software H.264");
                        } else {
                            spdlog::error("[App] Software fallback encoder initialization failed");
                        }
                    }
                    if (!switchedToHardware && videoConfig_.explicitEncoderSelection) {
                        const std::string requestedMode = videoEncoder_.requestedEncoderMode();
                        emitRuntimeEvent(
                            "The explicitly selected " + requestedMode +
                                " encoder became unstable. Automatic category fallback is disabled.",
                            true);
                        spdlog::error(
                            "[App] Explicit encoder mode {} could not recover; category fallback is disabled",
                            requestedMode);
                    }
                }
                hardwareEncodeSampleCount_ = 0;
                hardwareEncodeFailCount_ = 0;
            }
        } else if (!hardwareEncodingBefore) {
            hardwareEncodeSampleCount_ = 0;
            hardwareEncodeFailCount_ = 0;
            hardwareRecoveryAttemptCount_ = 0;
        }

        if (encodeOk) {
            const bool hasTrustedSourceTimestamp =
                hqPacket.sourceTimestamp != std::numeric_limits<int64_t>::min();
            if (!hasTrustedSourceTimestamp) {
                videoEncodeFailures_.fetch_add(1, std::memory_order_relaxed);
                videoEncodeHardFailures_.fetch_add(1, std::memory_order_relaxed);
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                static uint64_t missingHqSourceTimestampCount = 0;
                if (++missingHqSourceTimestampCount <= 5 ||
                    (missingHqSourceTimestampCount % 300) == 0) {
                    spdlog::error(
                        "[VideoPath] Dropping encoded primary packet without a trusted source timestamp (count={})",
                        missingHqSourceTimestampCount);
                }
            }
            const bool softwareEncoding = !videoEncoder_.isHardwareEncoderActive();
            if (softwareEncoding) {
                const int frameIntervalMs = std::max(1, 1000 / std::max(1, videoConfig_.frameRate));
                if (hqEncodeElapsedMs > (frameIntervalMs * 2)) {
                    const int samples = softwareOverloadSamples_.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (samples >= 20) {
                        const int64_t nowMsLocal = steadyNowMs();
                        const int64_t lastWarnMs = lastCpuWarningMs_.load(std::memory_order_relaxed);
                        if ((lastWarnMs == 0) || ((nowMsLocal - lastWarnMs) > 15000)) {
                            lastCpuWarningMs_.store(nowMsLocal, std::memory_order_relaxed);
                            emitRuntimeEvent(
                                "CPU encoder appears overloaded. Lower bitrate/resolution/FPS or switch to NVENC/QSV.",
                                false);
                        }
                        softwareOverloadSamples_.store(0, std::memory_order_relaxed);
                    }
                } else {
                    const int current = softwareOverloadSamples_.load(std::memory_order_relaxed);
                    if (current > 0) {
                        softwareOverloadSamples_.store(current - 1, std::memory_order_relaxed);
                    }
                }
            } else {
                softwareOverloadSamples_.store(0, std::memory_order_relaxed);
            }
            if (externalFfmpegEncoder &&
                !hardwareEncodingBefore &&
                videoEncoder_.activeCodec() != video::VideoCodec::H264 &&
                softwareExternalFailWindowStartMs_ != 0 &&
                (steadyNowMs() - softwareExternalFailWindowStartMs_) > 15000) {
                softwareExternalEncodeFailCount_ = 0;
                softwareExternalFailWindowStartMs_ = 0;
            }

            if (keyframe_policy::shouldRearmAfterPacket(
                    requestKeyframe,
                    hqPacket.isKeyframe,
                    externalFfmpegEncoder)) {
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
            }
            if (alphaWorkflowForFrame &&
                videoEncoder_.guaranteesEveryFrameKeyframe() &&
                !hqPacket.isKeyframe) {
                spdlog::error(
                    "[VideoPath] Protected VP9 primary encoder produced a delta frame; restarting before alpha startup can continue");
                videoEncoder_.requestKeyframe();
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
            }
            // Every read of this call's own packet is above. The returned
            // packet is dispatched after the drained ones, which are older.
            hqPacketsToSend.push_back(std::move(hqPacket));
        } else {
            const SoftwareEncoderFailureDisposition softwareFailureDisposition =
                classifySoftwareEncoderFailure(encodeFailureKind);
            const bool transientExternalFailure =
                softwareFailureDisposition == SoftwareEncoderFailureDisposition::Transient;
            const bool immediateSoftwareFallback =
                softwareFailureDisposition == SoftwareEncoderFailureDisposition::ImmediateFallback;
            if (externalFfmpegEncoder &&
                !hardwareEncodingBefore &&
                videoEncoder_.activeCodec() != video::VideoCodec::H264 &&
                immediateSoftwareFallback) {
                if (fallbackUnstableSoftwareCodec(
                        "Software external encoder stopped producing output")) {
                    renegotiateH264CodecFallback = true;
                }
            } else if (externalFfmpegEncoder &&
                       !hardwareEncodingBefore &&
                       videoEncoder_.activeCodec() != video::VideoCodec::H264 &&
                       !transientExternalFailure) {
                const int64_t failNowMs = steadyNowMs();
                if (softwareExternalFailWindowStartMs_ == 0 ||
                    (failNowMs - softwareExternalFailWindowStartMs_) > 15000) {
                    softwareExternalFailWindowStartMs_ = failNowMs;
                    softwareExternalEncodeFailCount_ = 0;
                }
                softwareExternalEncodeFailCount_++;
                if (softwareExternalEncodeFailCount_ >= 2) {
                    if (fallbackUnstableSoftwareCodec("Software external encoder repeatedly failed to encode")) {
                        renegotiateH264CodecFallback = true;
                    }
                }
            } else if (transientExternalFailure) {
                const int64_t warnNowMs = steadyNowMs();
                const int64_t lastWarnMs = lastAlphaWarningMs_.load(std::memory_order_relaxed);
                if (usesVp9AlphaTrack(videoConfig_) &&
                    (lastWarnMs == 0 || (warnNowMs - lastWarnMs) > 15000)) {
                    lastAlphaWarningMs_.store(warnNowMs, std::memory_order_relaxed);
                    emitRuntimeEvent(
                        "VP9 alpha encoder is overloaded. Try 30 FPS, lower resolution, or chroma background mode.",
                        false);
                }
            } else {
                softwareExternalEncodeFailCount_ = 0;
                softwareExternalFailWindowStartMs_ = 0;
            }
            if (keyframe_policy::shouldRearmAfterEncodeFailure(
                    requestKeyframe,
                    externalFfmpegEncoder)) {
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
            }
        }
    }

    if (renegotiateH264CodecFallback) {
        lock.unlock();
        renegotiatePeersForH264CodecFallback("unstable-codec-fallback-h264");
        return false;
    }

    enterEncodeStage(EncodeStage::EncodeLq);
    bool lqFrameSkipped = false;
    if (!lqPeers.empty()) {
        if (ensureLqEncoderInitializedLocked()) {
            if (requestKeyframe) {
                videoEncoderLq_.requestKeyframe();
            }
            // The encoder's frame-rate setting does not throttle its input.
            // Admit one frame per LQ slot while retaining the original timestamp,
            // before paying for any texture readback.
            const int64_t slot = frameOutputTimestamp / (10000000LL / kLqFps);
            if (slot == lastLqFrameSlot_) {
                lqFrameSkipped = true;
            } else {
                lastLqFrameSlot_ = slot;
                // LQ is H.264 without alpha, so it is handed the BASE-width frame,
                // never the packed buffer: lqInputFrame binds to `frame` (or a host
                // readback of it), not to packedFrame_, so the guarantee is
                // structural. The old guard compared the same object and was
                // unreachable; removed 2026-10-08 because the binding is what keeps
                // the packed frame out. A texture-only Spout frame needs a readback
                // here, on the encode thread and only while an LQ peer is connected.
                video::CapturedFrame lqHostFrame;
                const video::CapturedFrame *lqInput = &frame;
                if (frame.texture && frame.data.empty()) {
                    if (frame.format == video::CapturedFrame::Format::NV12) {
                        std::vector<uint8_t> lqNv12;
                        if (gpuPacker_.scaleNv12ToHost(
                                frame.texture.get(), frame.width, frame.height,
                                kLqWidth, kLqHeight, lqNv12) &&
                            convertNv12ToBgra(
                                lqNv12.data(), lqNv12.size(),
                                kLqWidth, kLqHeight, lqHostFrame.data)) {
                            lqHostFrame.width = kLqWidth;
                            lqHostFrame.height = kLqHeight;
                            lqHostFrame.stride = kLqWidth * 4;
                            lqHostFrame.format = video::CapturedFrame::Format::BGRA;
                            lqHostFrame.timestamp = frame.timestamp;
                            lqHostFrame.timestampIsSteadyClock = frame.timestampIsSteadyClock;
                            lqInput = &lqHostFrame;
                        } else {
                            spdlog::error(
                                "[VideoPath] Could not read the {}x{} NV12 texture-only frame back for the LQ "
                                "encoder; the LQ encode is skipped this frame",
                                frame.width,
                                frame.height);
                            lqInput = nullptr;
                        }
                    } else if (gpuPacker_.readbackBgra(
                            frame.texture.get(), frame.width, frame.height, lqHostFrame.data)) {
                        lqHostFrame.width = frame.width;
                        lqHostFrame.height = frame.height;
                        lqHostFrame.stride = frame.width * 4;
                        lqHostFrame.format = video::CapturedFrame::Format::BGRA;
                        lqHostFrame.timestamp = frame.timestamp;
                        lqHostFrame.timestampIsSteadyClock = frame.timestampIsSteadyClock;
                        lqInput = &lqHostFrame;
                    } else {
                        spdlog::error(
                            "[VideoPath] Could not read the {}x{} texture-only frame back for the LQ "
                            "encoder; the LQ encode is skipped this frame",
                            frame.width,
                            frame.height);
                        lqInput = nullptr;
                    }
                }
                if (lqInput) {
                    const video::CapturedFrame &lqInputFrame = *lqInput;
                    const auto lqEncodeStart = std::chrono::steady_clock::now();
                    if (videoEncoderLq_.encodeWithSourceTimestamp(
                            lqInputFrame,
                            lqPacket,
                            frameOutputTimestamp)) {
                        lqEncodeElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::steady_clock::now() - lqEncodeStart)
                                                .count();
                        haveLqPacket =
                            lqPacket.sourceTimestamp != std::numeric_limits<int64_t>::min();
                        if (!haveLqPacket) {
                            videoEncodeFailures_.fetch_add(1, std::memory_order_relaxed);
                            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                            static uint64_t missingLqSourceTimestampCount = 0;
                            if (++missingLqSourceTimestampCount <= 5 ||
                                (missingLqSourceTimestampCount % 300) == 0) {
                                spdlog::error(
                                    "[VideoPath] Dropping encoded LQ packet without a trusted source timestamp (count={})",
                                    missingLqSourceTimestampCount);
                            }
                        } else if (requestKeyframe && !lqPacket.isKeyframe) {
                            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                        }
                    } else {
                        lqEncodeElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::steady_clock::now() - lqEncodeStart)
                                                .count();
                        videoEncodeFailures_.fetch_add(1, std::memory_order_relaxed);
                        if (requestKeyframe) {
                            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                        }
                    }
                } else {
                    videoEncodeFailures_.fetch_add(1, std::memory_order_relaxed);
                    if (requestKeyframe) {
                        pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                    }
                }
            }
        }
    } else {
        shutdownLqEncoderLocked();
    }

    std::vector<ExactAlphaFramePair> completedAlphaPairs;
    if (alphaWorkflowForFrame) {
        ExactAlphaFramePacket completedAlpha;
        while (takeNextAlphaPacket(completedAlpha)) {
            if (auto pair = alphaFramePairer_.submitAlpha(std::move(completedAlpha))) {
                completedAlphaPairs.push_back(std::move(*pair));
            }
        }
    }

    if (hqPacketsToSend.empty() && !haveLqPacket && completedAlphaPairs.empty()) {
        return lqFrameSkipped && hqPeers.empty();
    }

    bool sentAny = false;
    bool sentKeyframe = false;
    uint64_t videoBytesSentThisCall = 0;
    std::vector<int64_t> primaryPtsSentThisCall;
    int sentWidth = 0;
    int sentHeight = 0;
    const auto sendStart = std::chrono::steady_clock::now();

    enterEncodeStage(EncodeStage::SendPeers);
    // One iteration per packet, in submission order. The alpha pairer survives
    // the batch because it resolves by identity below, not by call.
    for (video::EncodedPacket &hqPacket : hqPacketsToSend) {
        hqPacketBytes += hqPacket.data.size();
        const uint64_t videoBytesSentBeforePacket = videoBytesSentThisCall;
        const std::size_t primaryPtsBeforePacket = primaryPtsSentThisCall.size();
        // Per-packet, not per-call: a batch of two carries two frames, and the
        // deliverable is what each packet actually did. `sentAny` is cumulative
        // across the batch, so it cannot answer for this packet alone.
        bool sentThisPacket = false;
        ++primaryPacketSequence_;
        detail::FrameTrace::instance().record("packet", nullptr, hqPacket.sourceTimestamp);
        if (hqPacket.isKeyframe) detail::FrameTrace::instance().record("keyframe", nullptr, hqPacket.sourceTimestamp);
        webrtc::EncodedVideoPacket packet;
        packet.data = hqPacket.data;
        packet.pts = hqPacket.sourceTimestamp;
        packet.isKeyframe = hqPacket.isKeyframe;
        if (externalVideo) {
            if (external->sendVideo(packet, primaryFrameWidth, primaryFrameHeight)) {
                sentAny = true; videoBytesSentThisCall += packet.data.size();
                primaryPtsSentThisCall.push_back(packet.pts);
                sentWidth = primaryFrameWidth; sentHeight = primaryFrameHeight;
                sentKeyframe = packet.isKeyframe;
            } else videoSendFailures_.fetch_add(1, std::memory_order_relaxed);
        }
        for (const auto &peer : hqPeers) {
            if (!peer || !peer->client) {
                continue;
            }
            // Alpha-capable peers are handled only after both independently
            // encoded halves with this exact source PTS are available.
            if (alphaWorkflowForFrame &&
                peer->alphaAllowed.load(std::memory_order_relaxed)) {
                continue;
            }
            if (peer->waitingForKeyframe.load(std::memory_order_relaxed) && !packet.isKeyframe) {
                continue;
            }
            std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
            // Re-check track readiness under clientLock: a concurrent transport rebuild may have
            // swapped in an unopened generation while this frame was waiting for clientOperationMutex.
            if (!peer->client || !peer->client->hasActiveVideoTrack()) {
                peer->lastObservedVideoTrackActive.store(false, std::memory_order_relaxed);
                continue;
            }
            const int64_t lastReserved =
                peer->lastVideoWirePtsReserved.load(std::memory_order_relaxed);
            packet.pts = nextMonotonicVideoTransportPts(
                hqPacket.sourceTimestamp,
                lastReserved);
            if (packet.pts <= lastReserved) {
                continue;
            }
            advanceMonotonic(peer->lastVideoWirePtsReserved, packet.pts);
            webrtc::VideoSendFailure failure = webrtc::VideoSendFailure::None;
            if (peer->client->sendVideo(packet, &failure)) {
                detail::FrameTrace::instance().record("sent", nullptr, hqPacket.sourceTimestamp);
                sentAny = true;
                sentThisPacket = true;
                videoBytesSentThisCall += packet.data.size();
                primaryPtsSentThisCall.push_back(packet.pts);
                peer->videoBytesSent.fetch_add(packet.data.size(), std::memory_order_relaxed);
                peer->videoFramesSent.fetch_add(1, std::memory_order_relaxed);
                advanceMonotonic(peer->lastPrimaryPtsSent, packet.pts);
                sentWidth = primaryWireWidth;
                sentHeight = primaryWireHeight;
                if (packet.isKeyframe) {
                    sentKeyframe = true;
                    peer->waitingForKeyframe.store(false, std::memory_order_relaxed);
                }
            } else {
                recordPeerVideoSendFailure(failure);
            }
        }

        if (alphaWorkflowForFrame) {
            ExactAlphaFramePacket completedPrimary;
            const auto admission = alphaFrameAdmissionTracker_.resolvePrimary(
                hqPacket.sourceTimestamp);
            if (admission &&
                admission->pipelineGeneration ==
                    alphaPipelineGeneration_.load(std::memory_order_acquire)) {
                completedPrimary.packet = std::move(hqPacket);
                completedPrimary.pipelineGeneration = admission->pipelineGeneration;
                completedPrimary.sourceAdmissionSequence = admission->sequence;
                completedPrimary.encodedSequence = primaryPacketSequence_;
                completedPrimary.encodedWidth = primaryWireWidth;
                completedPrimary.encodedHeight = primaryWireHeight;
                if (auto pair = alphaFramePairer_.submitPrimary(std::move(completedPrimary))) {
                    completedAlphaPairs.push_back(std::move(*pair));
                }
            }
        }

        // Per-packet, not per-call: a batch of two carries two frames, and the
        // deliverable is what each packet actually did. videoFramesSent_ counts
        // one per frame the encoder handed over, however many peers took it.
        if (sentThisPacket) {
            std::sort(primaryPtsSentThisCall.begin() + primaryPtsBeforePacket,
                      primaryPtsSentThisCall.end());
            primaryPtsSentThisCall.erase(
                std::unique(primaryPtsSentThisCall.begin() + primaryPtsBeforePacket,
                            primaryPtsSentThisCall.end()),
                primaryPtsSentThisCall.end());
            // Distinct source frames this packet reached at least one peer on,
            // after the dedupe above. This is a frame count, not a per-peer
            // figure: it counts a frame once however many viewers received it,
            // so no divisor makes it per-peer.
            const std::size_t distinctPrimaryFrames =
                std::max<std::size_t>(
                    1,
                    primaryPtsSentThisCall.size() - primaryPtsBeforePacket);
            primaryFramesDeliveredToPeers_.fetch_add(
                distinctPrimaryFrames,
                std::memory_order_relaxed);
            videoFramesSent_.fetch_add(1, std::memory_order_relaxed);
            videoBytesSent_.fetch_add(
                videoBytesSentThisCall - videoBytesSentBeforePacket,
                std::memory_order_relaxed);
            if (sentWidth > 0 && sentHeight > 0) {
                lastSentWidth_.store(sentWidth, std::memory_order_relaxed);
                lastSentHeight_.store(sentHeight, std::memory_order_relaxed);
            }
            if (sentKeyframe) {
                lastKeyframeSendMs_.store(nowMs, std::memory_order_relaxed);
            }
        }
    }

    // Everything `primaryPtsSentThisCall` holds so far was counted packet by
    // packet inside the loop above. The alpha pairer and the LQ branch below
    // push their own primary PTS values, and those are still owed one count -
    // but only those: counting the whole vector again at the end of the call
    // counted every HQ packet twice.
    const std::size_t primaryPtsCountedPerPacket = primaryPtsSentThisCall.size();

    // The ninja-plugin consumes alpha by RTP timestamp at primary decode time.
    // Queue alpha first, then the exact matching primary, while holding the
    // peer operation lock so a transport reset cannot split the pair.
    for (const auto &pair : completedAlphaPairs) {
        detail::FrameTrace::instance().record("alpha-pair", nullptr, pair.primary.packet.sourceTimestamp);
        if (pair.primary.pipelineGeneration !=
                alphaPipelineGeneration_.load(std::memory_order_acquire)) {
            continue;
        }
        // This pair-level preflight is deliberately outside the peer loop.
        // One malformed completed pair yields one telemetry increment and at
        // most one cooldown-bounded recovery request, regardless of viewers.
        const auto contract = alphaContractRecovery_.observe(pair, nowMs);
        if (!contract.validation.valid()) {
            for (const auto &peer : hqPeers) {
                if (!peer ||
                    !peer->alphaAllowed.load(std::memory_order_relaxed)) {
                    continue;
                }
                peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
                reservePeerAlphaAdmissionCutoff(peer);
            }
            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
            lastKeyframeSendMs_.store(0, std::memory_order_relaxed);

            if (contract.recoveryScheduled) {
                const auto rejection = contract.validation.rejection;
                const bool recoverPrimary =
                    rejection == ProtectedAlphaContractRejection::PairIdentityInvalid ||
                    rejection == ProtectedAlphaContractRejection::PrimaryCodecUnsupported ||
                    rejection == ProtectedAlphaContractRejection::PrimaryVp9NotKeyframe;
                const bool recoverAlpha =
                    rejection == ProtectedAlphaContractRejection::PairIdentityInvalid ||
                    rejection == ProtectedAlphaContractRejection::AlphaCodecNotVp9 ||
                    rejection == ProtectedAlphaContractRejection::AlphaNotKeyframe;
                if (recoverPrimary) {
                    videoEncoder_.requestKeyframe();
                }
                if (recoverAlpha) {
                    std::lock_guard<std::mutex> alphaEncoderLock(alphaEncoderMutex_);
                    videoEncoderAlpha_.requestKeyframe();
                }
            }

            const int64_t lastDiagnostic =
                lastAlphaContractDiagnosticMs_.load(std::memory_order_relaxed);
            if (lastDiagnostic == 0 || nowMs < lastDiagnostic ||
                nowMs - lastDiagnostic >= 5000) {
                lastAlphaContractDiagnosticMs_.store(nowMs, std::memory_order_relaxed);
                spdlog::warn(
                    "[VideoPath] Rejected completed alpha pair reason={} sequence={} generation={} rejectedPairs={} recoveryAttempts={}",
                    protectedAlphaContractRejectionName(
                        contract.validation.rejection),
                    pair.primary.sourceAdmissionSequence,
                    pair.primary.pipelineGeneration,
                    alphaContractRecovery_.rejectedPairCount(),
                    alphaContractRecovery_.recoveryAttemptCount());
            }
            continue;
        }
        if (contract.recovered) {
            spdlog::info(
                "[VideoPath] Protected alpha pair contract recovered at sequence={} generation={}",
                pair.primary.sourceAdmissionSequence,
                pair.primary.pipelineGeneration);
        }
        webrtc::EncodedVideoPacket alphaPacket;
        alphaPacket.data = pair.alpha.packet.data;
        alphaPacket.pts = pair.transportPts;
        alphaPacket.isKeyframe = pair.alpha.packet.isKeyframe;
        webrtc::EncodedVideoPacket primaryPacket;
        primaryPacket.data = pair.primary.packet.data;
        primaryPacket.pts = pair.transportPts;
        primaryPacket.isKeyframe = pair.primary.packet.isKeyframe;

        for (const auto &peer : hqPeers) {
            if (!peer || !peer->client ||
                !peer->alphaAllowed.load(std::memory_order_relaxed)) {
                continue;
            }

            webrtc::VideoSendFailure primaryFailure = webrtc::VideoSendFailure::None;
            int64_t peerPairWirePts = std::numeric_limits<int64_t>::min();
            const auto result = dispatchExactAlphaFramePair(
                pair,
                peer->clientOperationMutex,
                [&]() {
                    if (!peer->alphaAllowed.load(std::memory_order_relaxed)) {
                        return false;
                    }
                    if (!isAlphaPairNewerThan(
                            pair,
                            peer->lastVideoWirePtsReserved.load(std::memory_order_relaxed),
                            peer->alphaAdmissionCutoffSequence.load(std::memory_order_relaxed))) {
                        return false;
                    }
                    if (peer->waitingForKeyframe.load(std::memory_order_relaxed) &&
                        !canStartAlphaTransportWithPair(pair)) {
                        return false;
                    }
                    if (!preservesAlphaPrimaryPredictionChain(pair,
                            peer->lastAlphaPrimaryEncodedSequence.load(std::memory_order_relaxed))) {
                        // Missing an alpha half must not let the next H.264 P
                        // frame reference a primary packet this peer never got.
                        peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
                        reservePeerAlphaAdmissionCutoff(peer);
                        pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                        lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
                        detail::FrameTrace::instance().record("alpha-chain-gap", nullptr, pair.primary.packet.sourceTimestamp);
                        return false;
                    }
                    const uint64_t clientGeneration = peer->client->transportGeneration();
                    {
                        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
                        if (peer->removed ||
                            peer->clientTransportGeneration != clientGeneration) {
                            return false;
                        }
                    }
                    const int64_t lastReserved =
                        peer->lastVideoWirePtsReserved.load(std::memory_order_relaxed);
                    peerPairWirePts = nextMonotonicVideoTransportPts(
                        pair.transportPts,
                        lastReserved);
                    if (peerPairWirePts <= lastReserved) {
                        return false;
                    }
                    alphaPacket.pts = peerPairWirePts;
                    primaryPacket.pts = peerPairWirePts;
                    advanceMonotonic(
                        peer->lastVideoWirePtsReserved,
                        peerPairWirePts);
                    return true;
                },
                [&](const video::EncodedPacket &) {
                    return peer->client->sendAlphaVideo(alphaPacket);
                },
                [&](const video::EncodedPacket &) {
                    return peer->client->sendVideo(primaryPacket, &primaryFailure);
                });
            if (!result.admitted) {
                continue;
            }
            if (!result.alphaSent) {
                alphaSendFailures_.fetch_add(1, std::memory_order_relaxed);
                advanceMonotonic(
                    peer->alphaSourceCutoffTimestamp,
                    pair.primary.packet.sourceTimestamp);
                advanceMonotonic(
                    peer->alphaAdmissionCutoffSequence,
                    pair.primary.sourceAdmissionSequence);
                peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
                continue;
            }
            peer->videoBytesSent.fetch_add(alphaPacket.data.size(), std::memory_order_relaxed);
            alphaPacketsSent_.fetch_add(1, std::memory_order_relaxed);
            if (!result.primarySent) {
                recordPeerVideoSendFailure(primaryFailure);
                advanceMonotonic(
                    peer->alphaSourceCutoffTimestamp,
                    pair.primary.packet.sourceTimestamp);
                advanceMonotonic(
                    peer->alphaAdmissionCutoffSequence,
                    pair.primary.sourceAdmissionSequence);
                peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
                continue;
            }

            detail::FrameTrace::instance().record("alpha-sent", nullptr, pair.primary.packet.sourceTimestamp);
            peer->lastAlphaPrimaryEncodedSequence.store(pair.primary.encodedSequence, std::memory_order_relaxed);
            sentAny = true;
            videoBytesSentThisCall += primaryPacket.data.size();
            primaryPtsSentThisCall.push_back(primaryPacket.pts);
            peer->videoBytesSent.fetch_add(primaryPacket.data.size(), std::memory_order_relaxed);
            peer->videoFramesSent.fetch_add(1, std::memory_order_relaxed);
            advanceMonotonic(peer->lastPrimaryPtsSent, primaryPacket.pts);
            sentWidth = primaryWireWidth;
            sentHeight = primaryWireHeight;
            if (primaryPacket.isKeyframe) {
                sentKeyframe = true;
            }
            if (canStartAlphaTransportWithPair(pair)) {
                // A new/replaced alpha transport is ready only after both
                // keyframe halves were accepted on the same transport bundle.
                peer->waitingForKeyframe.store(false, std::memory_order_relaxed);
            }
        }
    }
    if (haveLqPacket) {
        webrtc::EncodedVideoPacket packet;
        packet.data = lqPacket.data;
        packet.pts = lqPacket.sourceTimestamp;
        packet.isKeyframe = lqPacket.isKeyframe;
        for (const auto &peer : lqPeers) {
            if (!peer || !peer->client) {
                continue;
            }
            if (peer->waitingForKeyframe.load(std::memory_order_relaxed) && !packet.isKeyframe) {
                continue;
            }
            std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
            // Re-check track readiness under clientLock: a concurrent transport rebuild may have
            // swapped in an unopened generation while this frame was waiting for clientOperationMutex.
            if (!peer->client || !peer->client->hasActiveVideoTrack()) {
                peer->lastObservedVideoTrackActive.store(false, std::memory_order_relaxed);
                continue;
            }
            const int64_t lastReserved =
                peer->lastVideoWirePtsReserved.load(std::memory_order_relaxed);
            packet.pts = nextMonotonicVideoTransportPts(
                lqPacket.sourceTimestamp,
                lastReserved);
            if (packet.pts <= lastReserved) {
                continue;
            }
            advanceMonotonic(peer->lastVideoWirePtsReserved, packet.pts);
            webrtc::VideoSendFailure failure = webrtc::VideoSendFailure::None;
            if (peer->client->sendVideo(packet, &failure)) {
                sentAny = true;
                videoBytesSentThisCall += packet.data.size();
                primaryPtsSentThisCall.push_back(packet.pts);
                peer->videoBytesSent.fetch_add(packet.data.size(), std::memory_order_relaxed);
                peer->videoFramesSent.fetch_add(1, std::memory_order_relaxed);
                advanceMonotonic(peer->lastPrimaryPtsSent, packet.pts);
                if (sentWidth <= 0 || sentHeight <= 0) {
                    sentWidth = kLqWidth;
                    sentHeight = kLqHeight;
                }
                if (packet.isKeyframe) {
                    sentKeyframe = true;
                    peer->waitingForKeyframe.store(false, std::memory_order_relaxed);
                }
            } else {
                recordPeerVideoSendFailure(failure);
            }
        }
    }
    sendElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - sendStart)
                        .count();
    sendElapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - sendStart)
                        .count();

    if (primaryPtsSentThisCall.size() > primaryPtsCountedPerPacket) {
        // The tail only: the alpha-primary and LQ PTS values. Distinct source
        // frames that reached at least one peer there, after the dedupe. This is
        // a frame-count, not a per-peer figure: it counts a frame once however
        // many viewers received it, so no divisor makes it per-peer.
        std::sort(primaryPtsSentThisCall.begin() + primaryPtsCountedPerPacket,
                  primaryPtsSentThisCall.end());
        primaryPtsSentThisCall.erase(
            std::unique(primaryPtsSentThisCall.begin() + primaryPtsCountedPerPacket,
                        primaryPtsSentThisCall.end()),
            primaryPtsSentThisCall.end());
        // A source frame can reach a viewer through the HQ loop AND through the
        // alpha-primary or LQ push in the same call, and the head has already
        // counted it. Count only tail values the head did not, or one frame
        // delivered to both a plain and an alpha peer is counted twice.
        const auto headBegin = primaryPtsSentThisCall.begin();
        const auto headEnd = headBegin + primaryPtsCountedPerPacket;
        const auto tailBegin = headEnd;
        const auto newTailEnd = std::remove_if(
            tailBegin, primaryPtsSentThisCall.end(),
            [headBegin, headEnd](int64_t pts) {
                return std::find(headBegin, headEnd, pts) != headEnd;
            });
        primaryFramesDeliveredToPeers_.fetch_add(
            std::distance(tailBegin, newTailEnd), std::memory_order_relaxed);
    }

    const int frameIntervalMs = std::max(1, 1000 / std::max(1, videoConfig_.frameRate));
    const int64_t totalElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - totalStart)
                                       .count();
    if (totalElapsedMs > frameIntervalMs * 2 || hqEncodeElapsedMs > frameIntervalMs * 2 ||
        sendElapsedMs > frameIntervalMs * 2) {
        static int slowVideoPathLogCount = 0;
        if (slowVideoPathLogCount < 10 || (slowVideoPathLogCount % 600) == 0) {
            spdlog::info("[VideoPath] slow frame total={}ms lockWait={}ms hqEncode={}ms lqEncode={}ms send={}ms hqBytes={} lqBytes={} hqPeers={} lqPeers={} keyframe={} sent={}",
                         totalElapsedMs,
                         lockWaitElapsedMs,
                         hqEncodeElapsedMs,
                         lqEncodeElapsedMs,
                         sendElapsedMs,
                         hqPacketBytes,
                         lqPacket.data.size(),
                         hqPeers.size(),
                         lqPeers.size(),
                         sentKeyframe,
                         sentAny);
        }
        slowVideoPathLogCount++;
    }

    if (phases) {
        // Tagged with the settings in force for this frame. The codec is the
        // one the encoder resolved rather than the one the config requested,
        // because a runtime fallback changes the answer mid-run.
        phases->fuseUs = fuseUs;
        phases->gpuPackUs = gpuPackUs;
        phases->gpuPackAttempted = gpuPackAttempted;
        phases->gpuPackResolved = gpuPackResolved;
        phases->encodeUs = encodeElapsedUs;
        phases->sendUs = sendElapsedUs;
        phases->baseWidth = primaryFrameWidth;
        phases->baseHeight = primaryFrameHeight;
        phases->wireWidth = primaryWireWidth;
        phases->wireHeight = primaryWireHeight;
        phases->frameRate = videoConfig_.frameRate;
        phases->bitrateKbps = videoConfig_.bitrate;
        phases->codec = videoEncoder_.activeCodecName();
        // The NV12 bytes this frame's WIRE geometry implies: 2W x H x 1.5 when
        // the pack is on, W x H x 1.5 when it is off. Derived from the geometry
        // in force rather than from the base dimensions with a hardcoded x2, so
        // an unpacked run does not claim twice the encoder's input. It is still
        // the intended size and not a measurement of the encoder's buffer:
        // nothing here can see how much the encoder allocated, and the real
        // byte count belongs to the ingest site that owns that buffer.
        phases->bytesOut =
            versus::diag::expectedNv12BytesForGeometry(primaryWireWidth,
                                                       primaryWireHeight);
        // Only a frame that reached this block has timings and settings to
        // record. Frames that returned earlier are not counted, so they cannot
        // dilute the window's averages or overwrite its geometry with 0x0.
        phases->measured = true;
    }
    return sentAny;
}

bool VersusApp::adaptHqEncoderToFrameLocked(const video::CapturedFrame &frame, int64_t nowMs) {
    if (frame.width <= 0 || frame.height <= 0) {
        return true;
    }

    const bool captureResized = frame.width != lastCaptureWidth_ || frame.height != lastCaptureHeight_;
    if (captureResized) {
        lastCaptureWidth_ = frame.width;
        lastCaptureHeight_ = frame.height;
        lastCaptureResizeMs_ = nowMs;

        if ((lastResizeKeyframeRequestMs_ == 0) ||
            ((nowMs - lastResizeKeyframeRequestMs_) >= kResizeKeyframeCooldownMs)) {
            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
            lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
            lastResizeKeyframeRequestMs_ = nowMs;
        }
    }
    return true;
}

std::shared_ptr<const video::CapturedFrame> VersusApp::getCachedVideoFrame() {
    std::lock_guard<std::mutex> lock(latestVideoFrameMutex_);
    return cachedVideoFrame_;
}

void VersusApp::handleVideoFrame(video::CapturedFrame frame) {
    static int frameCount = 0;
    static auto lastLog = std::chrono::steady_clock::now();
    frameCount++;
    videoFramesCaptured_.fetch_add(1, std::memory_order_relaxed);
    updateSourceHealthFromFrame(frame);

    const video::EncoderConfig config = videoStateSnapshot().config;
    compositeAlphaBackground(frame, config);

    detail::FrameTrace::instance().record("capture", &frame, 0);

    const auto sharedFrame = std::make_shared<const video::CapturedFrame>(std::move(frame));
    // Publish to the paced encode worker without encoding on the capture thread.
    {
        std::lock_guard<std::mutex> notifyLock(encodeNotifyMutex_);
        std::lock_guard<std::mutex> lock(latestVideoFrameMutex_);
        if (pendingVideoFrames_.size() >= 2) {
            pendingVideoFrames_.pop_front();
            videoFramesDropped_.fetch_add(1, std::memory_order_relaxed);
        }
        pendingVideoFrames_.push_back(sharedFrame);
        cachedVideoFrame_ = sharedFrame;
        encodeFrameReady_ = true;
    }

    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::seconds>(now - lastLog).count() >= 5) {
        spdlog::info("[Frame] Received {} frames in last 5s, live={}", frameCount, live_.load());
        frameCount = 0;
        lastLog = now;
    }

}

void VersusApp::startSignalingRecovery() {
    if (reconnecting_.exchange(true)) {
        return;
    }

    emitRuntimeEvent("Signaling connection dropped. Attempting to reconnect...", false);
    stopSignalingRecoveryThread();
    signalingRecoveryThread_ = std::thread([this]() {
        int attempt = 0;
        while (true) {
            if (!live_ || stopRequested_.load()) {
                reconnecting_.store(false);
                return;
            }

            attempt++;
            pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
            spdlog::warn("[App] Signaling recovery attempt {}", attempt);

            const LifecycleStateSnapshot lifecycleState = lifecycleStateSnapshot();
            bool recovered = false;
            {
                std::lock_guard<std::mutex> lock(signalingOpsMutex_);
                signaling_.disconnect();

                if (signaling_.connect(lifecycleState.startOptions.server, [this]() {
                        return stopRequested_.load() || !live_.load();
                    })) {
                    signaling_.setPassword(lifecycleState.password);
                    if (lifecycleState.password == "false" ||
                        lifecycleState.password == "0" ||
                        lifecycleState.password == "off") {
                        signaling_.disableEncryption();
                    }

                    bool joined = true;
                    if (!lifecycleState.room.empty()) {
                        signaling::RoomConfig roomConfig;
                        roomConfig.room = lifecycleState.room;
                        roomConfig.password = lifecycleState.password;
                        roomConfig.label = lifecycleState.startOptions.label;
                        roomConfig.streamId = lifecycleState.streamId;
                        roomConfig.salt = lifecycleState.salt;
                        joined = signaling_.joinRoom(roomConfig);
                    }

                    if (joined) {
                        recovered = signaling_.publish(
                            lifecycleState.streamId,
                            lifecycleState.startOptions.label);
                    }
                }

                if (!recovered) {
                    signaling_.disconnect();
                }
            }

            if (recovered) {
                spdlog::info("[App] Signaling recovery succeeded");
                emitRuntimeEvent("Reconnected to signaling server.", false);
                reconnecting_.store(false);
                return;
            }

            if (attempt == 5 || (attempt % 10) == 0) {
                emitRuntimeEvent(
                    "Still reconnecting to signaling server. Existing viewers may continue, but new viewers cannot join until reconnect succeeds.",
                    false);
            }
            const int waitSeconds = std::min(10, attempt);
            for (int tick = 0; tick < waitSeconds * 10; ++tick) {
                if (!live_ || stopRequested_.load()) {
                    reconnecting_.store(false);
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    });
}

void VersusApp::stopSignalingRecoveryThread() {
    if (!signalingRecoveryThread_.joinable()) {
        return;
    }

    if (signalingRecoveryThread_.get_id() == std::this_thread::get_id()) {
        signalingRecoveryThread_.detach();
        return;
    }
    signalingRecoveryThread_.join();
}

void VersusApp::startVideoMaintenanceThread() {
    if (videoMaintenanceRunning_.exchange(true)) {
        return;
    }
    spoutStallStopNotice_.store(false, std::memory_order_relaxed);

    const VideoSourceMode sourceMode = lifecycleStateSnapshot().videoSourceMode;
    videoMaintenanceThread_ = std::thread([this, sourceMode]() {
        int64_t lastInfoBroadcastMs = 0;
        bool wasWindowMinimized = false;
        while (videoMaintenanceRunning_.load()) {
            bool sourceCapturing = false;
            switch (sourceMode) {
                case VideoSourceMode::Camera:
                    sourceCapturing = cameraCapture_.isCapturing();
                    break;
                case VideoSourceMode::Spout:
                    sourceCapturing = spoutCapture_.isCapturing();
                    break;
                case VideoSourceMode::Window:
                default:
                    sourceCapturing = windowCapture_.isCapturing();
                    break;
            }
            if (capturing_.load(std::memory_order_relaxed) && !sourceCapturing) {
                videoTrackActive_.store(false, std::memory_order_relaxed);
                pendingGlobalKeyframe_.store(false, std::memory_order_relaxed);
                if (!captureBackendFailureNotified_.exchange(true, std::memory_order_relaxed)) {
                    std::string message;
                    switch (sourceMode) {
                        case VideoSourceMode::Camera:
                            message = cameraCapture_.lastError();
                            if (message.empty()) {
                                message =
                                    "Camera capture stopped. Check the camera connection and Windows privacy settings, then start streaming again.";
                            }
                            break;
                        case VideoSourceMode::Spout:
                            message =
                                "Spout2 capture stopped. Select a valid Spout2 sender and start streaming again.";
                            break;
                        case VideoSourceMode::Window:
                        default:
                            message = windowCapture_.lastError();
                            if (message.empty()) {
                                message = windowCapture_.isTargetClosed()
                                    ? "Target window closed — streaming stopped."
                                    : "Window capture stopped. Select a valid window and start streaming again.";
                            }
                            break;
                    }
                    spdlog::warn("[App] {}", message);
                    emitRuntimeEvent(message, true);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            if (!live_ || !capturing_) {
                videoTrackActive_.store(false, std::memory_order_relaxed);
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }

            if (sourceMode == VideoSourceMode::Window) {
                const bool minimized = windowCapture_.isTargetMinimized();
                if (minimized != wasWindowMinimized) {
                    wasWindowMinimized = minimized;
                    if (minimized) {
                        spdlog::info("[App] Target window minimized; holding last frame until restored.");
                    } else {
                        spdlog::info("[App] Target window restored; resuming live capture.");
                        pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                    }
                }
            }

            // A Spout sender that stops responding is ended deliberately rather
            // than left frozen: the capture loop holds the last good frame for
            // the policy's hold window, and past its stop window the stream is
            // closed so a receiver's source is removed (OBS fades it out)
            // instead of holding an orphaned avatar indefinitely. Unreadable
            // (held access mutex) stops sooner than a readable stall (paused or
            // loading sender), which is allowed to run longer.
            if (sourceMode == VideoSourceMode::Spout) {
                const video::SpoutStallPolicy stallPolicy = spoutCapture_.stallPolicy();
                const video::SpoutStallStop stallStop = video::spoutStallStopReason(
                    spoutCapture_.freshFrameAge(), spoutCapture_.successfulReadAge(), stallPolicy);
                if (stallStop != video::SpoutStallStop::None) {
                    if (!spoutStallStopNotice_.exchange(true, std::memory_order_relaxed)) {
                        const char *message = stallStop == video::SpoutStallStop::Unreadable
                            ? "Spout2 sender stopped responding (locked). Held the last frame, then ended the live stream so receivers release it."
                            : "Spout2 sender stopped producing frames. Held the last frame, then ended the live stream so receivers release it.";
                        spdlog::warn("[App] {}", message);
                        emitRuntimeEvent(message, false);
                    }
                    stopLive();
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    continue;
                }
            }

            const int64_t nowMs = steadyNowMs();
            pruneTimedOutPeerInits(nowMs);
            {
                const EncodeStage activeStage =
                    static_cast<EncodeStage>(encodeStage_.load(std::memory_order_acquire));
                const int64_t enteredMs = encodeStageEnteredMs_.load(std::memory_order_relaxed);
                if (activeStage != EncodeStage::Idle && enteredMs > 0 && (nowMs - enteredMs) >= 5000) {
                    const int64_t lastWarnMs =
                        lastEncodeStallWarningMs_.load(std::memory_order_relaxed);
                    if (lastWarnMs == 0 || (nowMs - lastWarnMs) >= 10000) {
                        lastEncodeStallWarningMs_.store(nowMs, std::memory_order_relaxed);
                        const VideoStateSnapshot stateSnapshot = videoStateSnapshot();
                        spdlog::error(
                            "[VideoPath] Encode thread stalled for {}ms in stage={} packerStep={} encoder='{}' codec={}",
                            nowMs - enteredMs,
                            encodeStageName(activeStage),
                            gpuPacker_.activePackStepName(),
                            stateSnapshot.encoderName,
                            stateSnapshot.codecName);
                    }
                }
            }
            const bool trackActive = hasAnyActiveVideoTrack();
            const bool wasTrackActive = videoTrackActive_.exchange(trackActive, std::memory_order_relaxed);
            if (trackActive && !wasTrackActive) {
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
            }
            if (!trackActive) {
                if (lqEncoderInitialized_.load(std::memory_order_relaxed)) {
                    std::unique_lock<std::mutex> lock(videoSendMutex_, std::try_to_lock);
                    if (lock.owns_lock()) {
                        shutdownLqEncoderLocked();
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(120));
                continue;
            }
            bool hasPendingInitPeer = false;
            {
                std::lock_guard<std::mutex> lock(peerSessionsMutex_);
                for (const auto &entry : peerSessions_) {
                    if (!entry.second || !entry.second->dataChannelOpen.load(std::memory_order_relaxed)) {
                        continue;
                    }
                    if (!entry.second->initReceived.load(std::memory_order_relaxed)) {
                        hasPendingInitPeer = true;
                        break;
                    }
                }
            }

            if (!hasPendingInitPeer && (nowMs - lastInfoBroadcastMs) >= kDataInfoIntervalMs) {
                std::vector<std::shared_ptr<PeerSession>> peers;
                {
                    std::lock_guard<std::mutex> lock(peerSessionsMutex_);
                    peers.reserve(peerSessions_.size());
                    for (const auto &entry : peerSessions_) {
                        if (entry.second && entry.second->dataChannelOpen.load(std::memory_order_relaxed)) {
                            peers.push_back(entry.second);
                        }
                    }
                }
                for (const auto &peer : peers) {
                    const bool continuousStats = peer->statsContinuous.load(std::memory_order_relaxed);
                    sendPeerDataInfo(peer, continuousStats);
                    if (continuousStats) {
                        sendPeerRemoteStats(peer);
                    }
                }
                lastInfoBroadcastMs = nowMs;
            }

            const int64_t lastKeyframeMs = lastKeyframeSendMs_.load(std::memory_order_relaxed);
            const bool periodicKeyframeDue =
                (lastKeyframeMs == 0) || ((nowMs - lastKeyframeMs) >= kPeriodicKeyframeMs);

            if (periodicKeyframeDue) {
                // The encode worker already replays cached images at the
                // requested cadence, including while capture is idle. Request
                // its next keyframe instead of inserting an unpaced frame from
                // a second thread with a competing output timestamp.
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });
}

void VersusApp::stopVideoMaintenanceThread() {
    videoMaintenanceRunning_.store(false);
    if (!videoMaintenanceThread_.joinable()) {
        return;
    }
    if (videoMaintenanceThread_.get_id() == std::this_thread::get_id()) {
        videoMaintenanceThread_.detach();
        return;
    }
    videoMaintenanceThread_.join();
}

void VersusApp::startAlphaEncodeThread() {
    if (alphaEncodeThreadRunning_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    alphaEncodeThread_ = std::thread([this]() {
        spdlog::info("[AlphaEncodeThread] Started");
        while (alphaEncodeThreadRunning_.load(std::memory_order_acquire)) {
            AlphaEncodeJob job;
            video::EncoderConfig reconfigureConfig;
            bool reconfigureEncoder = false;
            {
                std::unique_lock<std::mutex> lock(alphaEncodeMutex_);
                alphaEncodeCV_.wait(lock, [this]() {
                    return !alphaEncodeThreadRunning_.load(std::memory_order_acquire) ||
                           pendingAlphaEncoderReconfigure_ ||
                           pendingAlphaEncodeJobReady_;
                });
                if (!alphaEncodeThreadRunning_.load(std::memory_order_acquire)) {
                    break;
                }
                if (pendingAlphaEncoderReconfigure_) {
                    reconfigureConfig = pendingAlphaEncoderConfig_;
                    pendingAlphaEncoderConfig_ = video::EncoderConfig{};
                    pendingAlphaEncoderReconfigure_ = false;
                    reconfigureEncoder = true;
                } else if (pendingAlphaEncodeJobReady_) {
                    job = std::move(pendingAlphaEncodeJob_);
                    pendingAlphaEncodeJob_ = AlphaEncodeJob{};
                    pendingAlphaEncodeJobReady_ = false;
                } else {
                    continue;
                }
            }

            if (reconfigureEncoder) {
                bool initialized = false;
                {
                    std::lock_guard<std::mutex> encoderLock(alphaEncoderMutex_);
                    videoEncoderAlpha_.shutdown();
                    initialized = videoEncoderAlpha_.initialize(reconfigureConfig);
                }
                {
                    std::lock_guard<std::mutex> packetLock(alphaPacketMutex_);
                    completedAlphaPackets_.clear();
                }
                if (initialized) {
                    spdlog::info("[AlphaEncodeThread] Reconfigured VP9 alpha encoder: {}x{} {}kbps",
                                 reconfigureConfig.width,
                                 reconfigureConfig.height,
                                 reconfigureConfig.bitrate);
                } else {
                    alphaEncodeFailures_.fetch_add(1, std::memory_order_relaxed);
                    {
                        std::lock_guard<std::mutex> videoLock(videoSendMutex_);
                        if (usesVp9AlphaTrack(videoConfig_)) {
                            videoConfig_.enableAlpha = false;
                            updateRoomQualityDecisionForCodecLocked();
                            publishVideoStateSnapshotLocked();
                        }
                    }
                    {
                        std::lock_guard<std::mutex> queueLock(alphaEncodeMutex_);
                        pendingAlphaEncodeJob_ = AlphaEncodeJob{};
                        pendingAlphaEncodeJobReady_ = false;
                    }
                    emitRuntimeEvent(
                        "VP9 alpha track encoder failed to apply a runtime bitrate update. Alpha output was disabled.",
                        false);
                }
                continue;
            }

            if (job.gray.empty() || job.width <= 0 || job.height <= 0 ||
                !job.admission.valid()) {
                continue;
            }

            video::CapturedFrame alphaFrame;
            alphaFrame.format = video::CapturedFrame::Format::Gray;
            alphaFrame.width = job.width;
            alphaFrame.height = job.height;
            alphaFrame.stride = job.width;
            alphaFrame.timestamp = job.admission.sourceTimestamp;
            alphaFrame.data = std::move(job.gray);

            video::EncodedPacket alphaPacket;
            bool encoded = false;
            video::EncodeFailureKind failureKind = video::EncodeFailureKind::None;
            {
                std::lock_guard<std::mutex> encoderLock(alphaEncoderMutex_);
                encoded = videoEncoderAlpha_.encode(alphaFrame, alphaPacket);
                failureKind = videoEncoderAlpha_.lastEncodeFailureKind();
            }
            if (!encoded && failureKind == video::EncodeFailureKind::None) {
                failureKind = video::EncodeFailureKind::Timeout;
            }

            if (encoded) {
                if (alphaPacket.sourceTimestamp == std::numeric_limits<int64_t>::min()) {
                    alphaEncodeFailures_.fetch_add(1, std::memory_order_relaxed);
                    alphaFramesDropped_.fetch_add(1, std::memory_order_relaxed);
                    pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                    static uint64_t missingAlphaSourceTimestampCount = 0;
                    if (++missingAlphaSourceTimestampCount <= 5 ||
                        (missingAlphaSourceTimestampCount % 300) == 0) {
                        spdlog::error(
                            "[AlphaEncodeThread] Dropping encoded alpha packet without a trusted source timestamp (count={})",
                            missingAlphaSourceTimestampCount);
                    }
                    continue;
                }
                const auto admission = alphaFrameAdmissionTracker_.resolveAlpha(
                    alphaPacket.sourceTimestamp);
                if (!admission ||
                    admission->pipelineGeneration !=
                        alphaPipelineGeneration_.load(std::memory_order_acquire)) {
                    alphaFramesDropped_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (!alphaPacket.isKeyframe) {
                    pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                    std::lock_guard<std::mutex> encoderLock(alphaEncoderMutex_);
                    videoEncoderAlpha_.requestKeyframe();
                    if (videoEncoderAlpha_.guaranteesEveryFrameKeyframe()) {
                        spdlog::error(
                            "[AlphaEncodeThread] Protected VP9 alpha encoder produced a delta frame; restarting before alpha startup can continue");
                    }
                }
                std::lock_guard<std::mutex> packetLock(alphaPacketMutex_);
                // Keep completed masks until the primary worker can match
                // them. A single latest slot loses valid pairs when two
                // completions straddle a consumer tick, breaking H.264's
                // prediction chain as well as dropping visible VP9 frames.
                if (completedAlphaPackets_.size() >= 16) {
                    completedAlphaPackets_.pop_front();
                    alphaFramesDropped_.fetch_add(1, std::memory_order_relaxed);
                }
                ExactAlphaFramePacket completed;
                completed.packet = std::move(alphaPacket);
                completed.pipelineGeneration = admission->pipelineGeneration;
                completed.sourceAdmissionSequence = admission->sequence;
                completed.encodedWidth = job.width;
                completed.encodedHeight = job.height;
                completedAlphaPackets_.push_back(std::move(completed));
                continue;
            }

            alphaEncodeFailures_.fetch_add(1, std::memory_order_relaxed);
            if (failureKind == video::EncodeFailureKind::Timeout ||
                failureKind == video::EncodeFailureKind::Backpressure) {
                alphaEncodeTimeouts_.fetch_add(1, std::memory_order_relaxed);
            }

            const int64_t warnNowMs = steadyNowMs();
            const int64_t lastWarnMs = lastAlphaWarningMs_.load(std::memory_order_relaxed);
            if (lastWarnMs == 0 || (warnNowMs - lastWarnMs) > 15000) {
                lastAlphaWarningMs_.store(warnNowMs, std::memory_order_relaxed);
                emitRuntimeEvent(
                    "VP9 alpha track encoder is overloaded. Transparency is being preserved, but alpha frames may be dropped; try 30 FPS, lower resolution, or chroma background mode.",
                    false);
            }
        }
        spdlog::info("[AlphaEncodeThread] Stopped");
    });
}

void VersusApp::stopAlphaEncodeThread() {
    alphaEncodeThreadRunning_.store(false, std::memory_order_release);
    alphaEncodeCV_.notify_all();
    if (alphaEncodeThread_.joinable()) {
        if (alphaEncodeThread_.get_id() == std::this_thread::get_id()) {
            alphaEncodeThread_.detach();
        } else {
            alphaEncodeThread_.join();
        }
    }
    clearAlphaEncodeQueues();
}

void VersusApp::clearAlphaEncodeQueues() {
    {
        std::lock_guard<std::mutex> lock(alphaEncodeMutex_);
        alphaPipelineGeneration_.fetch_add(1, std::memory_order_acq_rel);
        alphaFrameAdmissionTracker_.clearPending();
        pendingAlphaEncodeJob_ = AlphaEncodeJob{};
        pendingAlphaEncodeJobReady_ = false;
        pendingAlphaEncoderConfig_ = video::EncoderConfig{};
        pendingAlphaEncoderReconfigure_ = false;
    }
    {
        std::lock_guard<std::mutex> lock(alphaPacketMutex_);
        completedAlphaPackets_.clear();
    }
    alphaFramePairer_.clear();
}

AlphaFrameAdmission VersusApp::queueAlphaEncodeFrame(int width,
                                                     int height,
                                                     int64_t timestamp,
                                                     std::vector<uint8_t> gray) {
    if (!alphaEncodeThreadRunning_.load(std::memory_order_acquire) ||
        gray.empty() ||
        width <= 0 ||
        height <= 0) {
        return {};
    }

    AlphaFrameAdmission admission;
    {
        std::lock_guard<std::mutex> lock(alphaEncodeMutex_);
        const uint64_t pipelineGeneration =
            alphaPipelineGeneration_.load(std::memory_order_acquire);
        admission = alphaFrameAdmissionTracker_.admit(timestamp, pipelineGeneration);
        if (!admission.valid()) {
            alphaFramesDropped_.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
        if (pendingAlphaEncodeJobReady_) {
            alphaFramesDropped_.fetch_add(1, std::memory_order_relaxed);
        }
        pendingAlphaEncodeJob_.gray = std::move(gray);
        pendingAlphaEncodeJob_.width = width;
        pendingAlphaEncodeJob_.height = height;
        pendingAlphaEncodeJob_.admission = admission;
        pendingAlphaEncodeJobReady_ = true;
        alphaFramesQueued_.fetch_add(1, std::memory_order_relaxed);
    }
    alphaEncodeCV_.notify_one();
    return admission;
}

void VersusApp::queueAlphaEncoderReconfigure(video::EncoderConfig config) {
    if (!alphaEncodeThreadRunning_.load(std::memory_order_acquire)) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(alphaEncodeMutex_);
        alphaPipelineGeneration_.fetch_add(1, std::memory_order_acq_rel);
        alphaFrameAdmissionTracker_.clearPending();
        if (pendingAlphaEncodeJobReady_) {
            alphaFramesDropped_.fetch_add(1, std::memory_order_relaxed);
        }
        pendingAlphaEncodeJob_ = AlphaEncodeJob{};
        pendingAlphaEncodeJobReady_ = false;
        pendingAlphaEncoderConfig_ = std::move(config);
        pendingAlphaEncoderReconfigure_ = true;
    }
    {
        std::lock_guard<std::mutex> lock(alphaPacketMutex_);
        alphaFramesDropped_.fetch_add(completedAlphaPackets_.size(), std::memory_order_relaxed);
        completedAlphaPackets_.clear();
    }
    alphaFramePairer_.clear();
    alphaEncodeCV_.notify_one();
}

bool VersusApp::takeNextAlphaPacket(ExactAlphaFramePacket &packet) {
    std::lock_guard<std::mutex> lock(alphaPacketMutex_);
    if (completedAlphaPackets_.empty()) {
        return false;
    }
    packet = std::move(completedAlphaPackets_.front());
    completedAlphaPackets_.pop_front();
    return true;
}

void VersusApp::reservePeerAlphaAdmissionCutoff(const std::shared_ptr<PeerSession> &peer) {
    if (!peer) {
        return;
    }
    const AlphaFrameAdmission watermark = alphaFrameAdmissionTracker_.latestAdmission();
    if (!watermark.valid()) {
        return;
    }
    advanceMonotonic(peer->alphaAdmissionCutoffSequence, watermark.sequence);
    advanceMonotonic(peer->alphaSourceCutoffTimestamp, watermark.sourceTimestamp);
}

void VersusApp::startEncodeThread() {
    if (encodeThreadRunning_.exchange(true)) {
        return;
    }

    startAlphaEncodeThread();

    encodeThread_ = std::thread([this]() {
        spdlog::info("[EncodeThread] Started");
        using Clock = std::chrono::steady_clock;
        video::detail::FrameWaiter frameWaiter;
        auto nextFrameDue = Clock::now();
        // The single record site for every loop outcome. An encoded frame and an
        // idle or frame-less slot are recorded through it, so the 5s line is
        // emitted on wall clock whether or not anything was encoded. `kind`
        // says which of the three the slot was; only a frame carries phase time
        // and geometry.
        const auto recordAndReportSlot =
            [this](versus::diag::FramePhases &phases,
                   versus::diag::FramePhases::Slot kind,
                   int64_t waitStartUs,
                   const VideoStateSnapshot &videoState) {
                if (!versus::diag::enabled()) {
                    return;
                }
                // The slot's own interval, set for every kind, the encoded
                // frame included: the residual check compares the phase sum
                // against it, and a record that reached validate() without one
                // would make that check unfailable. This overwrites the encode
                // path's finer measurement of the same cycle - the two span the
                // same wait-start to now, and wait/grace belong to the loop.
                versus::diag::prepareSlot(
                    phases,
                    kind,
                    waitStartUs,
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        Clock::now().time_since_epoch())
                        .count(),
                    videoState.config.frameRate,
                    videoState.config.bitrate);
                // Per-window delta, not the app's running total: the diagnostic
                // resets its own copy every window and must never reset the
                // app's counter, so the subtraction happens here.
                const uint64_t deliveredTotal =
                    primaryFramesDeliveredToPeers_.load(std::memory_order_relaxed);
                pipelineDiag_.addFramesDeliveredToPeers(
                    static_cast<std::size_t>(
                        deliveredTotal > primaryFramesDeliveredToPeersSeen_
                            ? deliveredTotal - primaryFramesDeliveredToPeersSeen_
                            : 0));
                primaryFramesDeliveredToPeersSeen_ = deliveredTotal;
                pipelineDiag_.record(phases);
                // Rate-limited by wall clock inside report(), not by a line cap:
                // a uniformly slow run and a stalled run must both keep
                // producing lines.
                const std::string line = pipelineDiag_.report();
                if (!line.empty()) {
                    spdlog::info("{}", line);
                }
            };
        while (encodeThreadRunning_.load()) {
            const VideoStateSnapshot videoState = videoStateSnapshot();
            const auto frameInterval = outputFrameInterval(
                std::max(1, videoState.config.frameRate));
            const int64_t loopIntervalUs =
                std::chrono::duration_cast<std::chrono::microseconds>(frameInterval).count();
            pipelineDiag_.setLoopIntervalUs(loopIntervalUs);
            auto scheduledFrameDue = nextFrameDue;
            std::shared_ptr<const video::CapturedFrame> frame;
            const int64_t waitStartUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                            Clock::now().time_since_epoch())
                                            .count();
            frameWaiter.waitUntil(scheduledFrameDue);
            const int64_t waitEndUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                          Clock::now().time_since_epoch())
                                          .count();
            versus::diag::FramePhases phases;
            phases.waitUs = waitEndUs - waitStartUs;
            {
                std::unique_lock<std::mutex> lock(encodeNotifyMutex_);
                // Independent capture/output clocks can straddle a compositor
                // update. Briefly wait for that fresh image before replaying the
                // cached one; static sources still keep the output cadence.
                if (!encodeFrameReady_ && encodeThreadRunning_.load()) {
                    const auto graceStartUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                                  Clock::now().time_since_epoch())
                                                  .count();
                    const auto grace = std::min(frameInterval / 4,
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::milliseconds(4)));
                    const auto graceDeadline = scheduledFrameDue + grace;
                    while (!encodeFrameReady_ && encodeThreadRunning_.load() && Clock::now() < graceDeadline) {
                        lock.unlock();
                        frameWaiter.waitUntil(std::min(graceDeadline, Clock::now() + std::chrono::milliseconds(1)));
                        lock.lock();
                    }
                    phases.graceUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                         Clock::now().time_since_epoch())
                                         .count() -
                                     graceStartUs;
                    // Follow the capture phase after a successful fresh-frame
                    // wait. Otherwise every slot can keep landing just before
                    // capture arrives. A timeout must not shift the clock:
                    // paused sources still need full-rate cached output.
                    if (encodeFrameReady_ && encodeThreadRunning_.load()) {
                        scheduledFrameDue = Clock::now();
                    }
                }
                if (!encodeThreadRunning_.load()) {
                    break;
                }
                // Consume the frame and its readiness flag atomically with
                // capture publication. A late notification for an already
                // consumed image must not suppress the next fresh-frame wait.
                std::lock_guard<std::mutex> frameLock(latestVideoFrameMutex_);
                if (pendingVideoFrames_.empty()) {
                    frame = cachedVideoFrame_;
                } else {
                    frame = std::move(pendingVideoFrames_.front());
                    pendingVideoFrames_.pop_front();
                }
                encodeFrameReady_ = !pendingVideoFrames_.empty();
            }
            // Both frame-age figures are taken at the hand-off. captureEntryTimestamp
            // is a steady 100 ns stamp, so the lag is a duration. `timestamp` is only
            // an age for a source that says so AND a non-zero stamp: a camera sample
            // time is another epoch, and a desktop-duplication zero means no desktop
            // update. Unmeasured stays 0.
            //
            // shortcut: /10 assumes a 100 ns stamp; holds for WGC's TimeSpan, but for
            // desktop duplication's raw QPC ticks only on a 10 MHz QPC (measured).
            // Other QPC frequencies are wrong by frequency/10MHz; upgrade by deriving
            // the divisor from the counter frequency.
            const int64_t consumeNowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                             Clock::now().time_since_epoch())
                                             .count();
            if (frame) {
                if (versus::diag::frameAgeMeasurable(frame->timestampIsSteadyClock,
                                                     frame->timestamp)) {
                    phases.frameAgeUs = consumeNowUs - frame->timestamp / 10;
                }
                if (frame->captureEntryTimestamp > 0) {
                    phases.captureToEncodeLagUs =
                        consumeNowUs - frame->captureEntryTimestamp / 10;
                }
            }

            nextFrameDue = advanceOutputFrameDeadline(
                scheduledFrameDue,
                Clock::now(),
                frameInterval);

            if (!live_) {
                continue;
            }

            const bool trackActive = hasAnyActiveVideoTrack();
            const bool wasTrackActive = videoTrackActive_.exchange(trackActive);
            if (!trackActive) {
                // An idle slot is recorded, not skipped: "no frames this window"
                // has to be readable as frame loss, as an idle loop, or as a
                // loop that stopped running, and only the record site can tell
                // them apart. It still gets one record and one report() call so
                // the line keeps coming on wall clock even when nothing encodes.
                recordAndReportSlot(phases,
                                    versus::diag::FramePhases::Slot::Idle,
                                    waitStartUs,
                                    videoState);
                continue;
            }

            if (!wasTrackActive) {
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                spdlog::info("[EncodeThread] Video track became active; forcing keyframe on next frame");
            }

            if (!frame || !versus::app::frameSlotOccupied(!frame->data.empty(), frame->texture != nullptr)) {
                // Active track, nothing to encode: only a frame with neither
                // host bytes nor a texture is "no frame". A texture-only frame
                // is encodable - HQ packs it only while alpha packing is on
                // (videoConfig_.alphaPacking == SideBySideHorizontal), LQ reads
                // it back - and dropping it here loses every frame the texture
                // route delivers. The case must not be confusable with an idle
                // slot.
                recordAndReportSlot(phases,
                                    versus::diag::FramePhases::Slot::NoFrame,
                                    waitStartUs,
                                    videoState);
                continue;
            }

            const int64_t outputTimestamp = outputFrameTimestamp100ns(
                scheduledFrameDue);
            const bool frameMeasured = encodeAndSendVideoFrame(
                *frame,
                false,
                outputTimestamp,
                &phases);
            if (!frameMeasured) {
                static int sendFailCount = 0;
                if (++sendFailCount % 100 == 1) {
                    spdlog::warn("[EncodeThread] encodeAndSendVideoFrame failed (count={})", sendFailCount);
                }
            }
            recordAndReportSlot(phases,
                                versus::diag::FramePhases::Slot::Frame,
                                waitStartUs,
                                videoState);
            // Allow one late slot for normal encode jitter. A longer stall
            // must not be followed by a backlog of stale scheduled frames.
            nextFrameDue = outputFrameDeadlineAfterEncode(
                scheduledFrameDue, Clock::now(), frameInterval);
        }
        spdlog::info("[EncodeThread] Stopped");
    });
}

void VersusApp::stopEncodeThread() {
    encodeThreadRunning_.store(false);
    if (encodeThread_.joinable()) {
        if (encodeThread_.get_id() == std::this_thread::get_id()) {
            encodeThread_.detach();
        } else {
            encodeThread_.join();
        }
    }
    stopAlphaEncodeThread();
}

void VersusApp::refreshPeerTrackObservations(
    bool observeVideo,
    bool observeAudio) const {
    std::vector<std::shared_ptr<PeerSession>> peers;
    {
        std::lock_guard<std::mutex> peersLock(peerSessionsMutex_);
        peers.reserve(peerSessions_.size());
        for (const auto &entry : peerSessions_) {
            if (entry.second) {
                peers.push_back(entry.second);
            }
        }
    }
    for (const auto &peer : peers) {
        std::unique_lock<std::recursive_mutex> clientLock(
            peer->clientOperationMutex,
            std::try_to_lock);
        if (!clientLock.owns_lock() || !peer->client) {
            continue;
        }
        if (observeVideo) {
            peer->lastObservedVideoTrackActive.store(
                peer->client->hasActiveVideoTrack(),
                std::memory_order_relaxed);
        }
        if (observeAudio) {
            peer->lastObservedAudioTrackActive.store(
                peer->client->hasActiveAudioTrack(),
                std::memory_order_relaxed);
        }
    }
}

bool VersusApp::hasAnyActiveVideoTrack() const {
    if (auto external = externalOutput_.load()) return external->wantsVideo();
    refreshPeerTrackObservations(true, false);
    return roomQualityDiagnosticsSnapshot().counts.activeVideo > 0;
}

bool VersusApp::hasAnyActiveAudioTrack() const {
    if (auto external = externalOutput_.load()) return external->wantsAudio();
    refreshPeerTrackObservations(false, true);
    return roomQualityDiagnosticsSnapshot().counts.activeAudio > 0;
}

VersusApp::PeerCounts VersusApp::collectPeerCounts() const {
    return roomQualityDiagnosticsSnapshot().counts;
}

void VersusApp::refreshDiagnosticsTrackObservationsForTesting() const {
    std::function<bool()> activeVideoTrackForDiagnostics;
    {
        std::lock_guard<std::mutex> hookLock(roomQualityArchitectureTestHookMutex_);
        activeVideoTrackForDiagnostics = peerActiveVideoTrackForDiagnosticsTesting_;
    }
    if (!activeVideoTrackForDiagnostics) {
        return;
    }

    std::vector<std::shared_ptr<PeerSession>> peers;
    {
        std::lock_guard<std::mutex> peersLock(peerSessionsMutex_);
        peers.reserve(peerSessions_.size());
        for (const auto &entry : peerSessions_) {
            if (entry.second) {
                peers.push_back(entry.second);
            }
        }
    }
    for (const auto &peer : peers) {
        peer->lastObservedVideoTrackActive.store(
            activeVideoTrackForDiagnostics(),
            std::memory_order_relaxed);
    }
}

VersusApp::RoomQualityDiagnosticsSnapshot
VersusApp::roomQualityDiagnosticsSnapshot() const {
    RoomQualityDiagnosticsSnapshot snapshot;
    std::lock_guard<std::mutex> decisionLock(roomQualityDecisionMutex_);
    snapshot.generation = roomQualityState_.generation;
    snapshot.decision = roomQualityState_.decision;
    snapshot.activeRoom = roomQualityState_.activeRoom;
    snapshot.codec = roomQualityState_.codec;

    std::lock_guard<std::mutex> peersLock(peerSessionsMutex_);
    snapshot.peers.reserve(peerSessions_.size());
    for (const auto &entry : peerSessions_) {
        const auto &peer = entry.second;
        if (!peer || isPeerTerminallyRetired(*peer)) {
            continue;
        }
        const StreamTier assignedTier =
            peer->assignedTier.load(std::memory_order_relaxed);
        const bool lastObservedVideo =
            peer->lastObservedVideoTrackActive.load(std::memory_order_relaxed);
        const bool lastObservedAudio =
            peer->lastObservedAudioTrackActive.load(std::memory_order_relaxed);
        const PeerRouteState route{
            peer->roomMode,
            snapshot.decision.effective,
            peer->initReceived.load(std::memory_order_relaxed),
            peer->roleValid.load(std::memory_order_relaxed),
            peer->role.load(std::memory_order_relaxed),
            peer->videoEnabled.load(std::memory_order_relaxed),
            peer->audioEnabled.load(std::memory_order_relaxed)};

        ++snapshot.counts.total;

        if (route.roomMode && route.initReceived && route.roleValid) {
            if (route.role == PeerRole::Guest) {
                ++snapshot.counts.roomGuests;
            } else if (route.role == PeerRole::Scene) {
                ++snapshot.counts.roomScenes;
            } else {
                ++snapshot.counts.roomNonGuestViewers;
            }
        }

        const bool activeVideo = lastObservedVideo &&
            peer->requestedVideoBitrateKbps.load(std::memory_order_relaxed) != 0 &&
            canSendVideo(route);
        if (assignedTier == StreamTier::HQ) {
            ++snapshot.counts.hq;
        } else if (assignedTier == StreamTier::LQ) {
            ++snapshot.counts.lq;
        }
        if (activeVideo) {
            ++snapshot.counts.activeVideo;
        }
        const bool activeAudio = lastObservedAudio &&
            peer->requestedAudioBitrateKbps.load(std::memory_order_relaxed) != 0 &&
            canSendAudio(route);
        if (activeAudio) {
            ++snapshot.counts.activeAudio;
        }

        std::string activeWireSession;
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            activeWireSession = peer->activeWireSession;
        }

        snapshot.peers.push_back({
            peer,
            peer->uuid,
            activeWireSession,
            peer->streamId,
            peer->candidateType,
            peer->createdAtMs,
            assignedTier,
            activeVideo,
            activeAudio});
    }
    return snapshot;
}

VersusApp::VideoStateSnapshot VersusApp::buildVideoStateSnapshotLocked() const {
    VideoStateSnapshot snapshot;
    snapshot.config = videoConfig_;
    snapshot.hqWidth = activeHqWidth_ > 0 ? activeHqWidth_ : std::max(2, videoConfig_.width & ~1);
    snapshot.hqHeight = activeHqHeight_ > 0 ? activeHqHeight_ : std::max(2, videoConfig_.height & ~1);
    snapshot.encoderName = videoEncoder_.activeEncoderName();
    snapshot.requestedEncoderMode = videoEncoder_.requestedEncoderMode();
    snapshot.encoderCategory = videoEncoder_.activeEncoderCategory();
    snapshot.encoderFallbackReason = videoEncoder_.encoderFallbackReason();
    snapshot.zeroCopyActive = videoEncoder_.zeroCopyActive();
    snapshot.codecName = videoEncoder_.activeCodecName();
    snapshot.encoderInputFormat = videoEncoder_.activeInputFormatName();
    snapshot.hardwareEncoder = videoEncoder_.isHardwareEncoderActive();
    snapshot.lqEncoderInitialized = lqEncoderInitialized_.load(std::memory_order_relaxed);
    if (snapshot.lqEncoderInitialized) {
        snapshot.lqEncoderName = videoEncoderLq_.activeEncoderName();
    }
    return snapshot;
}

void VersusApp::publishVideoStateSnapshotLocked() const {
    const VideoStateSnapshot snapshot = buildVideoStateSnapshotLocked();
    std::lock_guard<std::mutex> snapshotLock(videoStateSnapshotMutex_);
    cachedVideoStateSnapshot_ = snapshot;
}

VersusApp::VideoStateSnapshot VersusApp::videoStateSnapshot() const {
    std::unique_lock<std::mutex> lock(videoSendMutex_, std::try_to_lock);
    if (lock.owns_lock()) {
        const VideoStateSnapshot snapshot = buildVideoStateSnapshotLocked();
        {
            std::lock_guard<std::mutex> snapshotLock(videoStateSnapshotMutex_);
            cachedVideoStateSnapshot_ = snapshot;
        }
        return snapshot;
    }

    std::lock_guard<std::mutex> snapshotLock(videoStateSnapshotMutex_);
    return cachedVideoStateSnapshot_;
}

VersusApp::LifecycleStateSnapshot VersusApp::lifecycleStateSnapshot() const {
    std::lock_guard<std::mutex> lock(lifecycleStateMutex_);
    LifecycleStateSnapshot snapshot;
    snapshot.startOptions = startOptions_;
    snapshot.streamId = streamId_;
    snapshot.room = room_;
    snapshot.password = password_;
    snapshot.salt = salt_;
    snapshot.remoteControlToken = remoteControlToken_;
    snapshot.selectedWindowId = selectedWindowId_;
    snapshot.videoSourceMode = videoSourceMode_;
    snapshot.audioSourceMode = audioSourceMode_;
    snapshot.includeMicrophone = includeMicrophone_;
    snapshot.microphoneDeviceId = microphoneDeviceId_;
    snapshot.activeMicrophoneSourceName = activeMicrophoneSourceName_;
    return snapshot;
}

void VersusApp::sendAudioPacketToPeers(const versus::webrtc::EncodedAudioPacket &packet) {
    if (auto external = externalOutput_.load()) {
        if (!external->usesPcmInput() && external->wantsAudio()) {
            if (!external->sendOpus(packet)) audioSendFailures_.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    refreshPeerTrackObservations(false, true);
    const RoomQualityDiagnosticsSnapshot roomQualitySnapshot =
        roomQualityDiagnosticsSnapshot();
    std::vector<std::shared_ptr<PeerSession>> peers;
    peers.reserve(roomQualitySnapshot.peers.size());
    for (const auto &peerSnapshot : roomQualitySnapshot.peers) {
        if (peerSnapshot.activeAudio && peerSnapshot.peer) {
            peers.push_back(peerSnapshot.peer);
        }
    }

    uint64_t bytesSent = 0;
    int packetsSent = 0;
    for (const auto &peer : peers) {
        if (!peer) {
            continue;
        }
        std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
        if (!peer->client) {
            continue;
        }
        size_t payloadBytes = 0;
        if (peer->client->sendAudio(packet, &payloadBytes)) {
            if (!payloadBytes) continue; // Other codec selected by this viewer.
            bytesSent += payloadBytes;
            packetsSent++;
            peer->audioBytesSent.fetch_add(payloadBytes, std::memory_order_relaxed);
            peer->audioPacketsSent.fetch_add(1, std::memory_order_relaxed);
        } else {
            audioSendFailures_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (bytesSent > 0) {
        audioBytesSent_.fetch_add(bytesSent, std::memory_order_relaxed);
        audioPacketsSent_.fetch_add(static_cast<uint64_t>(packetsSent), std::memory_order_relaxed);
    }
}

bool VersusApp::tryHandlePeerSignalMessage(const std::shared_ptr<PeerSession> &peer, const std::string &message) {
    if (!peer || !peer->client || message.empty()) {
        return false;
    }

    signaling::ParsedSignalMessage parsed;
    if (!signaling_.tryParseSignalPayload(message, parsed)) {
        return false;
    }

    std::string activeWireSession;
    {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        if (peer->removed) {
            return true;
        }
        activeWireSession = peer->activeWireSession;
    }

    bool handled = false;
    if (parsed.hasOffer) {
        spdlog::warn("[App] Ignoring unexpected datachannel offer {}:{}",
                     peer->uuid,
                     peer->session);
        handled = true;
    }

    if (parsed.hasAnswer) {
        const std::string answerUuid = parsed.answer.uuid.empty() ? peer->uuid : parsed.answer.uuid;
        const std::string answerSession = parsed.answer.session.empty()
            ? activeWireSession
            : parsed.answer.session;
        const bool sameSession = !parsed.answer.session.empty() &&
            answerSession == activeWireSession;
        const bool sameUuid = answerUuid == peer->uuid;
        const bool channelScoped = parsed.answer.session.empty() && parsed.answer.uuid.empty();
        if ((sameUuid && answerSession == activeWireSession) || sameSession || channelScoped) {
            if (!sameUuid && sameSession) {
                spdlog::info("[App] Accepting datachannel answer by session match {}:{} payloadUuid={}",
                             peer->uuid,
                             peer->session,
                             parsed.answer.uuid);
            }
            applyPeerAnswer(peer, parsed.answer.sdp, "datachannel", activeWireSession);
        } else {
            spdlog::warn("[App] Ignoring datachannel answer for mismatched peer uuid={} session={}",
                         parsed.answer.uuid,
                         parsed.answer.session);
        }
        handled = true;
    }

    for (const auto &candidate : parsed.candidates) {
        const std::string candidateUuid = candidate.uuid.empty() ? peer->uuid : candidate.uuid;
        const std::string candidateSession = candidate.session.empty()
            ? activeWireSession
            : candidate.session;
        const bool sameSession = !candidate.session.empty() &&
            candidateSession == activeWireSession;
        const bool sameUuid = candidateUuid == peer->uuid;
        const bool channelScoped = candidate.session.empty() && candidate.uuid.empty();
        if (!((sameUuid && candidateSession == activeWireSession) || sameSession || channelScoped)) {
            spdlog::warn("[App] Ignoring datachannel candidate for mismatched peer uuid={} session={}",
                         candidate.uuid,
                         candidate.session);
            handled = true;
            continue;
        }
        if (!sameUuid && sameSession) {
            spdlog::info("[App] Accepting datachannel candidate by session match {}:{} payloadUuid={}",
                         peer->uuid,
                         peer->session,
                         candidate.uuid);
        }
        signaling::SignalCandidate routedCandidate = candidate;
        routedCandidate.uuid = peer->uuid;
        routedCandidate.session = activeWireSession;
        handlePeerRemoteCandidate(peer, routedCandidate, "datachannel");
        handled = true;
    }

    return handled;
}

bool VersusApp::handleDuplicatePeerOfferRequest(
    const std::shared_ptr<PeerSession> &peer,
    const char *reason) {
    if (!peer || !peer->client) {
        return false;
    }

    std::lock_guard<std::recursive_mutex> callbackGenerationLock(
        peer->callbackOperationMutex);
    bool terminalTransport = false;
    bool sessionInitializing = false;
    std::string activeWireSession;
    {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        if (peer->removed) {
            return false;
        }
        terminalTransport = peer->transportRetired;
        sessionInitializing = peer->sessionInitializing;
        activeWireSession = peer->activeWireSession;
    }
    if (sessionInitializing) {
        spdlog::info(
            "[Signaling] Ignoring duplicate offer request while peer initializes uuid={} activeSession={} reason={}",
            peer->uuid,
            activeWireSession,
            reason ? reason : "unspecified");
        return true;
    }

    const webrtc::ConnectionState connectionState =
        peer->client->connectionState();
    if (connectionState == webrtc::ConnectionState::Connected) {
        peer->duplicateOfferRechecksIgnoredConnected.fetch_add(
            1,
            std::memory_order_relaxed);
        spdlog::info(
            "[Signaling] Ignoring duplicate offer request for connected transport uuid={} activeSession={} reason={}",
            peer->uuid,
            activeWireSession,
            reason ? reason : "unspecified");
        return true;
    }

    if (terminalTransport ||
        connectionState == webrtc::ConnectionState::Failed ||
        connectionState == webrtc::ConnectionState::Closed) {
        spdlog::info(
            "[Signaling] Duplicate offer request is replacing terminal transport uuid={} activeSession={} reason={}",
            peer->uuid,
            activeWireSession,
            reason ? reason : "unspecified");
        return sendPeerOffer(peer, reason ? reason : "duplicate-offer-terminal-recovery", true);
    }
    return scheduleDuplicateOfferRecheck(peer, reason);
}

bool VersusApp::startDuplicateOfferRecheckScheduler() {
    std::lock_guard<std::mutex> lock(duplicateOfferRecheckMutex_);
    if (duplicateOfferRecheckRunning_) {
        return true;
    }
    duplicateOfferRecheckStopRequested_ = false;
    duplicateOfferRecheckAccepting_ = true;
    duplicateOfferRechecks_.clear();
    if (++duplicateOfferRecheckEpoch_ == 0) {
        ++duplicateOfferRecheckEpoch_;
    }
    ++duplicateOfferRecheckRevision_;
    duplicateOfferRecheckRunning_ = true;
    try {
        duplicateOfferRecheckThread_ = std::thread(
            [this]() { duplicateOfferRecheckSchedulerLoop(); });
    } catch (const std::exception &error) {
        duplicateOfferRecheckRunning_ = false;
        duplicateOfferRecheckAccepting_ = false;
        spdlog::error(
            "[Signaling] Failed to start duplicate-offer recheck scheduler: {}",
            error.what());
        return false;
    } catch (...) {
        duplicateOfferRecheckRunning_ = false;
        duplicateOfferRecheckAccepting_ = false;
        spdlog::error(
            "[Signaling] Failed to start duplicate-offer recheck scheduler");
        return false;
    }
    return true;
}

void VersusApp::stopDuplicateOfferRecheckScheduler() {
    std::thread scheduler;
    std::vector<PendingDuplicateOfferRecheck> canceledJobs;
    {
        std::lock_guard<std::mutex> lock(duplicateOfferRecheckMutex_);
        duplicateOfferRecheckAccepting_ = false;
        duplicateOfferRecheckStopRequested_ = true;
        if (++duplicateOfferRecheckEpoch_ == 0) {
            ++duplicateOfferRecheckEpoch_;
        }
        ++duplicateOfferRecheckRevision_;
        canceledJobs.reserve(duplicateOfferRechecks_.size());
        for (auto &[_, job] : duplicateOfferRechecks_) {
            job.state = PendingDuplicateOfferRecheck::State::Canceling;
            canceledJobs.push_back(job);
        }
        scheduler.swap(duplicateOfferRecheckThread_);
    }
    duplicateOfferRecheckCv_.notify_all();
    for (const auto &job : canceledJobs) {
        cancelDuplicateOfferRecheckJob(
            job,
            DuplicateOfferRecheckDisposition::Canceled,
            "scheduler-stop");
    }
    if (scheduler.joinable()) {
        scheduler.join();
    }
    {
        std::lock_guard<std::mutex> lock(duplicateOfferRecheckMutex_);
        duplicateOfferRecheckRunning_ = false;
        duplicateOfferRecheckStopRequested_ = false;
    }
}

void VersusApp::resetDuplicateOfferRecheckSchedulerForLive() {
    std::vector<PendingDuplicateOfferRecheck> canceledJobs;
    {
        std::lock_guard<std::mutex> lock(duplicateOfferRecheckMutex_);
        if (!duplicateOfferRecheckRunning_ ||
            duplicateOfferRecheckStopRequested_) {
            return;
        }
        duplicateOfferRecheckAccepting_ = false;
        canceledJobs.reserve(duplicateOfferRechecks_.size());
        for (auto &[_, job] : duplicateOfferRechecks_) {
            job.state = PendingDuplicateOfferRecheck::State::Canceling;
            canceledJobs.push_back(job);
        }
        if (++duplicateOfferRecheckEpoch_ == 0) {
            ++duplicateOfferRecheckEpoch_;
        }
        ++duplicateOfferRecheckRevision_;
    }
    duplicateOfferRecheckCv_.notify_all();
    for (const auto &job : canceledJobs) {
        cancelDuplicateOfferRecheckJob(
            job,
            DuplicateOfferRecheckDisposition::Canceled,
            "reset-live");
    }
    {
        std::lock_guard<std::mutex> lock(duplicateOfferRecheckMutex_);
        if (duplicateOfferRecheckRunning_ &&
            !duplicateOfferRecheckStopRequested_) {
            duplicateOfferRecheckAccepting_ = true;
            ++duplicateOfferRecheckRevision_;
        }
    }
    duplicateOfferRecheckCv_.notify_all();
}

void VersusApp::cancelDuplicateOfferRechecks(
    bool disableAdmission,
    const char *reason) {
    std::vector<PendingDuplicateOfferRecheck> canceledJobs;
    {
        std::lock_guard<std::mutex> lock(duplicateOfferRecheckMutex_);
        if (disableAdmission) {
            duplicateOfferRecheckAccepting_ = false;
        }
        canceledJobs.reserve(duplicateOfferRechecks_.size());
        for (auto &[_, job] : duplicateOfferRechecks_) {
            job.state = PendingDuplicateOfferRecheck::State::Canceling;
            canceledJobs.push_back(job);
        }
        if (++duplicateOfferRecheckEpoch_ == 0) {
            ++duplicateOfferRecheckEpoch_;
        }
        ++duplicateOfferRecheckRevision_;
    }
    duplicateOfferRecheckCv_.notify_all();
    for (const auto &job : canceledJobs) {
        cancelDuplicateOfferRecheckJob(
            job,
            DuplicateOfferRecheckDisposition::Canceled,
            reason ? reason : "unspecified");
    }
    if (!canceledJobs.empty()) {
        spdlog::info(
            "[Signaling] Completed cancellation barrier for {} duplicate offer recheck(s) reason={}",
            canceledJobs.size(),
            reason ? reason : "unspecified");
    }
}

void VersusApp::cancelDuplicateOfferRecheck(
    const std::shared_ptr<PeerSession> &peer,
    const char *reason) {
    if (!peer) {
        return;
    }
    const std::string ownerKey = makePeerKey(peer->uuid, peer->session);
    std::optional<PendingDuplicateOfferRecheck> canceledJob;
    {
        std::lock_guard<std::mutex> lock(duplicateOfferRecheckMutex_);
        const auto it = duplicateOfferRechecks_.find(ownerKey);
        if (it != duplicateOfferRechecks_.end() &&
            it->second.peer.lock().get() == peer.get()) {
            it->second.state = PendingDuplicateOfferRecheck::State::Canceling;
            canceledJob = it->second;
            ++duplicateOfferRecheckRevision_;
        }
    }
    duplicateOfferRecheckCv_.notify_all();
    if (canceledJob) {
        cancelDuplicateOfferRecheckJob(
            *canceledJob,
            DuplicateOfferRecheckDisposition::Canceled,
            reason ? reason : "unspecified");
    }
}

bool VersusApp::scheduleDuplicateOfferRecheck(
    const std::shared_ptr<PeerSession> &peer,
    const char *reason) {
    if (!peer || !peer->client) {
        return false;
    }

    for (;;) {
        PendingDuplicateOfferRecheck job;
        job.peer = peer;
        job.ownerKey = makePeerKey(peer->uuid, peer->session);
        job.uuid = peer->uuid;
        job.ownerSession = peer->session;
        job.reason = reason ? reason : "unspecified";
        job.deadlineMs = steadyNowMs() + 1000;
        job.control = std::make_shared<DuplicateOfferRecheckControl>();
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            if (peer->removed || peer->sessionInitializing) {
                return false;
            }
            job.activeWireSession = peer->activeWireSession;
            job.offerGeneration = peer->activeOfferGeneration;
            job.transportGeneration = peer->activeTransportGeneration;
            job.clientGeneration = peer->clientTransportGeneration;
        }
        if (job.activeWireSession.empty() || job.transportGeneration == 0 ||
            job.clientGeneration == 0) {
            spdlog::info(
                "[Signaling] Ignoring duplicate offer request without an active transport uuid={} activeSession={} reason={}",
                job.uuid,
                job.activeWireSession,
                job.reason);
            return true;
        }

        std::optional<PendingDuplicateOfferRecheck> supersededJob;
        bool inserted = false;
        {
            std::lock_guard<std::mutex> lock(duplicateOfferRecheckMutex_);
            if (!duplicateOfferRecheckRunning_ ||
                duplicateOfferRecheckStopRequested_ ||
                !duplicateOfferRecheckAccepting_) {
                return false;
            }
            const auto existing = duplicateOfferRechecks_.find(job.ownerKey);
            if (existing != duplicateOfferRechecks_.end()) {
                const auto existingPeer = existing->second.peer.lock();
                const bool sameTransport =
                    existing->second.state !=
                        PendingDuplicateOfferRecheck::State::Canceling &&
                    existingPeer.get() == peer.get() &&
                    existing->second.activeWireSession == job.activeWireSession &&
                    existing->second.transportGeneration == job.transportGeneration &&
                    existing->second.clientGeneration == job.clientGeneration;
                if (sameTransport) {
                    peer->duplicateOfferRechecksCoalesced.fetch_add(
                        1,
                        std::memory_order_relaxed);
                    spdlog::info(
                        "[Signaling] Coalesced unresolved duplicate offer recheck uuid={} activeSession={} offerGeneration={} transportGeneration={} clientGeneration={} delayMs=1000 reason={}",
                        existing->second.uuid,
                        existing->second.activeWireSession,
                        existing->second.offerGeneration,
                        existing->second.transportGeneration,
                        existing->second.clientGeneration,
                        existing->second.reason);
                    return true;
                }
                existing->second.state =
                    PendingDuplicateOfferRecheck::State::Canceling;
                supersededJob = existing->second;
                ++duplicateOfferRecheckRevision_;
            } else {
                if (++duplicateOfferRecheckSerial_ == 0) {
                    ++duplicateOfferRecheckSerial_;
                }
                job.serial = duplicateOfferRecheckSerial_;
                job.schedulerEpoch = duplicateOfferRecheckEpoch_;
                job.state = PendingDuplicateOfferRecheck::State::Waiting;
                duplicateOfferRechecks_[job.ownerKey] = job;
                ++duplicateOfferRecheckRevision_;
                peer->duplicateOfferRecheckPending.store(
                    true,
                    std::memory_order_relaxed);
                peer->duplicateOfferRechecksScheduled.fetch_add(
                    1,
                    std::memory_order_relaxed);
                spdlog::info(
                    "[Signaling] Scheduled unresolved duplicate offer recheck uuid={} activeSession={} offerGeneration={} transportGeneration={} clientGeneration={} delayMs=1000 reason={} ownerSession={} serial={}",
                    job.uuid,
                    job.activeWireSession,
                    job.offerGeneration,
                    job.transportGeneration,
                    job.clientGeneration,
                    job.reason,
                    job.ownerSession,
                    job.serial);
                recordPeerEvent(
                    peer,
                    "duplicate-offer-recheck-scheduled generation=" +
                        std::to_string(job.transportGeneration));
                inserted = true;
            }
        }

        if (supersededJob) {
            cancelDuplicateOfferRecheckJob(
                *supersededJob,
                DuplicateOfferRecheckDisposition::Stale,
                "superseded-transport");
            continue;
        }
        if (!inserted) {
            return false;
        }

        {
            std::function<void(uint64_t)> hook;
            {
                std::lock_guard<std::mutex> hookLock(
                    duplicateOfferRecheckTestHookMutex_);
                hook = afterDuplicateOfferRecheckMapInsertForTesting_;
            }
            if (hook) {
                hook(job.serial);
            }
        }
        duplicateOfferRecheckCv_.notify_all();
        return true;
    }
}

void VersusApp::duplicateOfferRecheckSchedulerLoop() {
    std::unique_lock<std::mutex> lock(duplicateOfferRecheckMutex_);
    for (;;) {
        duplicateOfferRecheckCv_.wait(lock, [this]() {
            return duplicateOfferRecheckStopRequested_ ||
                !duplicateOfferRechecks_.empty();
        });
        if (duplicateOfferRecheckStopRequested_) {
            return;
        }

        auto due = duplicateOfferRechecks_.end();
        for (auto it = duplicateOfferRechecks_.begin();
             it != duplicateOfferRechecks_.end();
             ++it) {
            if (it->second.state != PendingDuplicateOfferRecheck::State::Waiting) {
                continue;
            }
            if (due == duplicateOfferRechecks_.end() ||
                it->second.deadlineMs < due->second.deadlineMs) {
                due = it;
            }
        }
        if (due == duplicateOfferRechecks_.end()) {
            const uint64_t revision = duplicateOfferRecheckRevision_;
            duplicateOfferRecheckCv_.wait(lock, [this, revision]() {
                return duplicateOfferRecheckStopRequested_ ||
                    duplicateOfferRecheckRevision_ != revision;
            });
            continue;
        }

        const int64_t nowMs = steadyNowMs();
        if (due->second.deadlineMs > nowMs) {
            const uint64_t revision = duplicateOfferRecheckRevision_;
            duplicateOfferRecheckCv_.wait_for(
                lock,
                std::chrono::milliseconds(due->second.deadlineMs - nowMs),
                [this, revision]() {
                    return duplicateOfferRecheckStopRequested_ ||
                        duplicateOfferRecheckRevision_ != revision;
                });
            continue;
        }

        due->second.state = PendingDuplicateOfferRecheck::State::Dispatched;
        const PendingDuplicateOfferRecheck job = due->second;
        if (auto peer = job.peer.lock()) {
            peer->duplicateOfferRechecksFired.fetch_add(1, std::memory_order_relaxed);
        }
        lock.unlock();
        const auto enqueueResult = peerOperationExecutor_.enqueue(
            job.serial,
            job.ownerKey,
            GenerationTaggedPeerOperationExecutor::Priority::Critical,
            "duplicate-offer-recheck",
            [this,
             ownerKey = job.ownerKey,
             serial = job.serial,
             epoch = job.schedulerEpoch](uint64_t scheduledSerial) {
                std::lock_guard<std::mutex> schedulerLock(
                    duplicateOfferRecheckMutex_);
                const auto current = duplicateOfferRechecks_.find(ownerKey);
                return duplicateOfferRecheckRunning_ &&
                    duplicateOfferRecheckAccepting_ &&
                    !duplicateOfferRecheckStopRequested_ &&
                    scheduledSerial == serial &&
                    current != duplicateOfferRechecks_.end() &&
                    current->second.serial == serial &&
                    current->second.schedulerEpoch == epoch &&
                    current->second.state ==
                        PendingDuplicateOfferRecheck::State::Dispatched;
            },
            [this, job](uint64_t) { runDuplicateOfferRecheck(job); },
            GenerationTaggedPeerOperationExecutor::Criticality::Convergent,
            [this, job](
                uint64_t,
                GenerationTaggedPeerOperationExecutor::CompletionDisposition
                    disposition) {
                handleDuplicateOfferRecheckExecutorCompletion(
                    job,
                    disposition);
            });
        if (!GenerationTaggedPeerOperationExecutor::accepted(enqueueResult)) {
            spdlog::warn(
                "[Signaling] Duplicate offer recheck enqueue rejected uuid={} activeSession={} serial={} result={}",
                job.uuid,
                job.activeWireSession,
                job.serial,
                peerOperationEnqueueResultName(enqueueResult));
        }
        lock.lock();
    }
}

void VersusApp::runDuplicateOfferRecheck(
    const PendingDuplicateOfferRecheck &job) {
    auto peer = job.peer.lock();
    if (!peer) {
        cancelDuplicateOfferRecheckJob(
            job,
            DuplicateOfferRecheckDisposition::Stale,
            "peer-expired");
        return;
    }
    {
        std::lock_guard<std::mutex> schedulerLock(
            duplicateOfferRecheckMutex_);
        const auto current = duplicateOfferRechecks_.find(job.ownerKey);
        if (!duplicateOfferRecheckRunning_ ||
            !duplicateOfferRecheckAccepting_ ||
            duplicateOfferRecheckStopRequested_ ||
            current == duplicateOfferRechecks_.end() ||
            current->second.serial != job.serial ||
            current->second.schedulerEpoch != job.schedulerEpoch ||
            current->second.state !=
                PendingDuplicateOfferRecheck::State::Dispatched) {
            return;
        }
    }
    {
        std::function<void(uint64_t)> hook;
        {
            std::lock_guard<std::mutex> hookLock(
                duplicateOfferRecheckTestHookMutex_);
            hook = beforeDuplicateOfferRecheckExecutionForTesting_;
        }
        if (hook) {
            hook(job.serial);
        }
    }

    if (!job.control) {
        completeDuplicateOfferRecheck(
            job,
            DuplicateOfferRecheckDisposition::Stale,
            "missing-control");
        return;
    }

    DuplicateOfferRecheckDisposition disposition =
        DuplicateOfferRecheckDisposition::Stale;
    {
        std::lock_guard<std::recursive_mutex> callbackLock(
            peer->callbackOperationMutex);
        std::lock_guard<std::recursive_mutex> clientLock(
            peer->clientOperationMutex);

        std::unique_lock<std::mutex> executionBarrier(
            job.control->barrierMutex);
        if (job.control->disposition !=
            DuplicateOfferRecheckDisposition::None) {
            disposition = job.control->disposition;
        } else {
            bool admitted = false;
            {
                std::lock_guard<std::mutex> schedulerLock(
                    duplicateOfferRecheckMutex_);
                const auto current = duplicateOfferRechecks_.find(job.ownerKey);
                admitted = duplicateOfferRecheckRunning_ &&
                    duplicateOfferRecheckAccepting_ &&
                    !duplicateOfferRecheckStopRequested_ &&
                    current != duplicateOfferRechecks_.end() &&
                    current->second.serial == job.serial &&
                    current->second.schedulerEpoch == job.schedulerEpoch &&
                    current->second.state ==
                        PendingDuplicateOfferRecheck::State::Dispatched;
            }
            if (!admitted) {
                job.control->canceled = true;
                disposition = DuplicateOfferRecheckDisposition::Canceled;
            } else {
                bool mappedOwner = false;
                {
                    std::lock_guard<std::mutex> mapLock(peerSessionsMutex_);
                    const auto current = peerSessions_.find(job.uuid);
                    mappedOwner = current != peerSessions_.end() &&
                        current->second && current->second.get() == peer.get();
                }
                bool exactTransport = false;
                {
                    std::lock_guard<std::mutex> negotiationLock(
                        peer->negotiationMutex);
                    // VDO.Ninja keys the grace period to PeerConnection
                    // identity, not an ordinary offer generation on that same
                    // transport.
                    exactTransport = mappedOwner && !peer->removed &&
                        peer->session == job.ownerSession &&
                        peer->activeWireSession == job.activeWireSession &&
                        peer->activeTransportGeneration ==
                            job.transportGeneration &&
                        peer->clientTransportGeneration == job.clientGeneration;
                }
                if (exactTransport && peer->client) {
                    const webrtc::ConnectionState state =
                        peer->client->connectionState();
                    if (state == webrtc::ConnectionState::Connected) {
                        disposition =
                            DuplicateOfferRecheckDisposition::Connected;
                        spdlog::info(
                            "[Signaling] Duplicate offer recheck canceled uuid={} activeSession={} offerGeneration={} transportGeneration={} clientGeneration={} reason=connected",
                            job.uuid,
                            job.activeWireSession,
                            job.offerGeneration,
                            job.transportGeneration,
                            job.clientGeneration);
                    } else {
                        std::function<void(uint64_t)> beforeSendHook;
                        {
                            std::lock_guard<std::mutex> hookLock(
                                duplicateOfferRecheckTestHookMutex_);
                            beforeSendHook =
                                beforeDuplicateOfferRecheckSendForTesting_;
                        }
                        if (beforeSendHook) {
                            beforeSendHook(job.serial);
                        }
                        spdlog::info(
                            "[Signaling] Duplicate offer recheck replacing unresolved transport uuid={} activeSession={} offerGeneration={} transportGeneration={} clientGeneration={} reason={}",
                            job.uuid,
                            job.activeWireSession,
                            job.offerGeneration,
                            job.transportGeneration,
                            job.clientGeneration,
                            job.reason);
                        (void)sendPeerOffer(
                            peer,
                            "duplicate-offer-recheck",
                            true);
                        bool transportChanged = false;
                        {
                            std::lock_guard<std::mutex> negotiationLock(
                                peer->negotiationMutex);
                            transportChanged =
                                peer->activeWireSession !=
                                    job.activeWireSession &&
                                peer->activeTransportGeneration >
                                    job.transportGeneration &&
                                peer->clientTransportGeneration !=
                                    job.clientGeneration;
                        }
                        disposition = transportChanged
                            ? DuplicateOfferRecheckDisposition::Rebuilt
                            : DuplicateOfferRecheckDisposition::RebuildFailed;
                    }
                } else {
                    disposition = DuplicateOfferRecheckDisposition::Stale;
                }
            }
            job.control->disposition = disposition;
        }
    }
    completeDuplicateOfferRecheck(job, disposition, "executed");
}

void VersusApp::completeDuplicateOfferRecheck(
    const PendingDuplicateOfferRecheck &job,
    DuplicateOfferRecheckDisposition disposition,
    const char *detail) {
    std::lock_guard<std::mutex> schedulerLock(
        duplicateOfferRecheckMutex_);
    const auto current = duplicateOfferRechecks_.find(job.ownerKey);
    if (current == duplicateOfferRechecks_.end() ||
        current->second.serial != job.serial ||
        current->second.schedulerEpoch != job.schedulerEpoch) {
        return;
    }

    auto peer = job.peer.lock();
    duplicateOfferRechecks_.erase(current);
    ++duplicateOfferRecheckRevision_;
    if (peer) {
        peer->duplicateOfferRecheckPending.store(
            false,
            std::memory_order_relaxed);
    }

    switch (disposition) {
        case DuplicateOfferRecheckDisposition::Connected:
            if (peer) {
                peer->duplicateOfferRechecksIgnoredConnected.fetch_add(
                    1,
                    std::memory_order_relaxed);
                recordPeerEvent(
                    peer,
                    "duplicate-offer-recheck-canceled reason=connected");
            }
            break;
        case DuplicateOfferRecheckDisposition::Rebuilt:
            if (peer) {
                peer->duplicateOfferRechecksRebuilt.fetch_add(
                    1,
                    std::memory_order_relaxed);
                recordPeerEvent(
                    peer,
                    "duplicate-offer-recheck-rebuilt generation=" +
                        std::to_string(job.transportGeneration));
            }
            break;
        case DuplicateOfferRecheckDisposition::RebuildFailed:
            if (peer) {
                peer->duplicateOfferRechecksCanceled.fetch_add(
                    1,
                    std::memory_order_relaxed);
            }
            spdlog::warn(
                "[Signaling] Duplicate offer recheck failed to replace transport uuid={} activeSession={} transportGeneration={} clientGeneration={}",
                job.uuid,
                job.activeWireSession,
                job.transportGeneration,
                job.clientGeneration);
            break;
        case DuplicateOfferRecheckDisposition::Stale:
            if (peer) {
                peer->duplicateOfferRechecksStale.fetch_add(
                    1,
                    std::memory_order_relaxed);
            }
            spdlog::info(
                "[Signaling] Duplicate offer recheck canceled uuid={} activeSession={} offerGeneration={} transportGeneration={} clientGeneration={} reason=stale-transport detail={}",
                job.uuid,
                job.activeWireSession,
                job.offerGeneration,
                job.transportGeneration,
                job.clientGeneration,
                detail ? detail : "unspecified");
            break;
        case DuplicateOfferRecheckDisposition::Canceled:
        case DuplicateOfferRecheckDisposition::ExecutorEvicted:
        case DuplicateOfferRecheckDisposition::ExecutorRejected:
        case DuplicateOfferRecheckDisposition::ExecutorDropped:
        case DuplicateOfferRecheckDisposition::ExecutorSuperseded:
        case DuplicateOfferRecheckDisposition::ExecutorStale:
        case DuplicateOfferRecheckDisposition::ExecutorThrew:
            if (peer) {
                peer->duplicateOfferRechecksCanceled.fetch_add(
                    1,
                    std::memory_order_relaxed);
            }
            spdlog::info(
                "[Signaling] Canceled duplicate offer recheck uuid={} ownerSession={} activeSession={} serial={} reason={}",
                job.uuid,
                job.ownerSession,
                job.activeWireSession,
                job.serial,
                detail ? detail : "unspecified");
            break;
        case DuplicateOfferRecheckDisposition::None:
        default:
            if (peer) {
                peer->duplicateOfferRechecksCanceled.fetch_add(
                    1,
                    std::memory_order_relaxed);
            }
            spdlog::warn(
                "[Signaling] Duplicate offer recheck completed without a disposition uuid={} activeSession={} serial={}",
                job.uuid,
                job.activeWireSession,
                job.serial);
            break;
    }
    duplicateOfferRecheckCv_.notify_all();
}

void VersusApp::cancelDuplicateOfferRecheckJob(
    const PendingDuplicateOfferRecheck &job,
    DuplicateOfferRecheckDisposition disposition,
    const char *detail) {
    DuplicateOfferRecheckDisposition finalDisposition = disposition;
    if (job.control) {
        std::lock_guard<std::mutex> executionBarrier(
            job.control->barrierMutex);
        if (job.control->disposition ==
            DuplicateOfferRecheckDisposition::None) {
            job.control->canceled = true;
            job.control->disposition = disposition;
        }
        finalDisposition = job.control->disposition;
    }
    completeDuplicateOfferRecheck(job, finalDisposition, detail);
}

void VersusApp::handleDuplicateOfferRecheckExecutorCompletion(
    const PendingDuplicateOfferRecheck &job,
    GenerationTaggedPeerOperationExecutor::CompletionDisposition disposition) {
    using ExecutorDisposition =
        GenerationTaggedPeerOperationExecutor::CompletionDisposition;
    if (disposition == ExecutorDisposition::Executed) {
        return;
    }

    DuplicateOfferRecheckDisposition appDisposition =
        DuplicateOfferRecheckDisposition::ExecutorRejected;
    const char *detail = "executor-rejected";
    switch (disposition) {
        case ExecutorDisposition::Evicted:
            appDisposition =
                DuplicateOfferRecheckDisposition::ExecutorEvicted;
            detail = "executor-evicted";
            break;
        case ExecutorDisposition::DroppedOnStop:
            appDisposition =
                DuplicateOfferRecheckDisposition::ExecutorDropped;
            detail = "executor-stopped";
            break;
        case ExecutorDisposition::Superseded:
            appDisposition =
                DuplicateOfferRecheckDisposition::ExecutorSuperseded;
            detail = "executor-superseded";
            break;
        case ExecutorDisposition::StaleGeneration:
            appDisposition = DuplicateOfferRecheckDisposition::ExecutorStale;
            detail = "executor-stale-generation";
            break;
        case ExecutorDisposition::OperationThrew:
            appDisposition = DuplicateOfferRecheckDisposition::ExecutorThrew;
            detail = "executor-operation-threw";
            break;
        case ExecutorDisposition::RejectedInvalid:
            detail = "executor-rejected-invalid";
            break;
        case ExecutorDisposition::RejectedStopped:
            detail = "executor-rejected-stopped";
            break;
        case ExecutorDisposition::RejectedOrdinaryCapacity:
            detail = "executor-rejected-ordinary-capacity";
            break;
        case ExecutorDisposition::RejectedCriticalCapacity:
            detail = "executor-rejected-critical-capacity";
            break;
        case ExecutorDisposition::Executed:
        default:
            return;
    }
    cancelDuplicateOfferRecheckJob(job, appDisposition, detail);
}

bool VersusApp::dispatchPeerOfferToSignaling(
    const std::shared_ptr<PeerSession> &peer,
    const signaling::SignalOffer &offer,
    uint64_t offerGeneration,
    uint64_t transportGeneration,
    const std::string &reason) {
    if (!peer || offer.session.empty() || offer.sdp.empty() ||
        offerGeneration == 0 || transportGeneration == 0) {
        return false;
    }
    {
        std::lock_guard<std::mutex> diagnosticsLock(peer->diagnosticsMutex);
        if (++peer->offerDispatchSequence == 0) {
            ++peer->offerDispatchSequence;
        }
        peer->offerDispatches.push_back({
            peer->offerDispatchSequence,
            offerGeneration,
            transportGeneration,
            offer.session,
            detail::sha256Hex(offer.sdp),
            reason});
        while (peer->offerDispatches.size() > 60) {
            peer->offerDispatches.pop_front();
        }
    }
    return signaling_.sendOffer(offer);
}

bool VersusApp::dispatchPeerCandidateToSignaling(
    const std::shared_ptr<PeerSession> &peer,
    const signaling::SignalCandidate &candidate,
    bool relayCandidate) {
    if (!peer) {
        return false;
    }

    if (!signaling_.sendCandidate(candidate)) {
        const int failureCount =
            peer->localCandidateSendFailures.fetch_add(1, std::memory_order_relaxed) + 1;
        spdlog::error(
            "[Signaling] Failed to send local ICE candidate uuid={} wireSessionBytes={} failureCount={}",
            peer->uuid,
            candidate.session.size(),
            failureCount);
        recordPeerEvent(
            peer,
            relayCandidate
                ? "local-candidate-send-failed relay"
                : "local-candidate-send-failed");
        return false;
    }

    peer->localCandidatesSent.fetch_add(1, std::memory_order_relaxed);
    recordPeerEvent(
        peer,
        relayCandidate ? "local-candidate-sent relay" : "local-candidate-sent");
    return true;
}

bool VersusApp::sendPeerOffer(const std::shared_ptr<PeerSession> &peer, const char *reason, bool rebuildPeerConnection) {
    if (!peer || !peer->client) {
        return false;
    }
    // App callbacks other than ICE own this lease after their final generation
    // check. ICE is intentionally excluded: WebRtcClient serializes its
    // candidate context under callbackDispatchMutex and App accounts its work
    // by offer generation, avoiding callbackDispatch -> callbackOperation
    // versus callbackOperation -> reset(callbackDispatch) deadlock.
    std::lock_guard<std::recursive_mutex> callbackGenerationLock(
        peer->callbackOperationMutex);
    // Serialize generation reservation with every callback that can mutate App
    // peer state. The mutex is recursive because libdatachannel may synchronously
    // re-enter a callback while an offer/answer operation is in progress.
    std::lock_guard<std::recursive_mutex> offerClientLock(peer->clientOperationMutex);

    const std::string requestedReason = reason ? reason : "unspecified";
    if (rebuildPeerConnection) {
        // The VDO.Ninja watchdog can wait more than 45 seconds before asking
        // for a restart. Refresh the bounded logical-session retention as soon
        // as the request is accepted, even if another offer must finish first.
        peer->disconnectedSinceMs.store(steadyNowMs(), std::memory_order_relaxed);
    }
    uint64_t offerGeneration = 0;
    bool rebuild = rebuildPeerConnection;
    bool coalescedTransition = false;
    uint64_t coalescedGeneration = 0;
    std::string offerWireSession;
    std::string retiredWireSession;
    {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        if (peer->removed || peer->sessionInitializing) {
            return false;
        }

        const bool unresolvedOffer = peer->offerCreationInProgress ||
            (peer->offerDispatched && !peer->answerReceived);
        const bool operationBusy = peer->answerApplicationInProgress ||
            peer->mediaPlanApplicationInProgress;
        // A requested rebuild means the existing PeerConnection is no longer
        // an acceptable answer to the request. In particular, an outstanding
        // offer cannot satisfy an ICE restart. Only an active answer/media
        // mutation may defer the replacement; its completion drains this
        // queued rebuild.
        if (operationBusy ||
            (unresolvedOffer && !peer->transportRetired && !rebuild)) {
            coalescedTransition = true;
            coalescedGeneration = peer->activeOfferGeneration;
            peer->queuedOfferTransition = true;
            peer->queuedOfferRebuild = peer->queuedOfferRebuild || rebuild;
            if (peer->queuedOfferReason.empty() || rebuild) {
                peer->queuedOfferReason = requestedReason;
            }
            peer->renegotiationQueued.store(true, std::memory_order_relaxed);
        } else {
            // A terminal transport retires the unresolved wire generation. The
            // next queued/requested transition must rebuild that transport while
            // retaining the logical VDO.Ninja session.
            rebuild = rebuild || peer->transportRetired;
            rebuild = rebuild || peer->queuedOfferRebuild;
            peer->queuedOfferTransition = false;
            peer->queuedOfferRebuild = false;
            peer->queuedMediaPlan = false;
            peer->queuedOfferReason.clear();
            peer->renegotiationQueued.store(false, std::memory_order_relaxed);

            if (peer->activeTransportGeneration == 0) {
                peer->activeTransportGeneration = 1;
            } else if (rebuild) {
                ++peer->activeTransportGeneration;
            }
            if (rebuild) {
                // Invalidate every callback from the retiring client transport
                // atomically with reserving the replacement wire generation.
                peer->clientTransportGeneration = 0;
                retiredWireSession = peer->activeWireSession;
                peer->activeWireSession = generatePeerSessionId();
            }
            offerGeneration = ++peer->activeOfferGeneration;
            offerWireSession = peer->activeWireSession;
            peer->offerCreationInProgress = true;
            peer->answerReceived = false;
            peer->offerDispatched = false;
            peer->lastLocalOfferSdp.clear();
            peer->candidateType = "local";
            peer->transportRetired = false;
            peer->offerCount.fetch_add(1, std::memory_order_relaxed);
            if (rebuild) {
                peer->recoveryOfferCount.fetch_add(1, std::memory_order_relaxed);
            }
            {
                std::lock_guard<std::mutex> diagnosticsLock(peer->diagnosticsMutex);
                peer->lastOfferReason = requestedReason;
            }
        }
    }

    if (coalescedTransition) {
        spdlog::info("[App] Coalesced offer transition {}:{} generation={} reason={} rebuild={}",
                     peer->uuid,
                     peer->session,
                     coalescedGeneration,
                     requestedReason,
                     rebuild);
        recordPeerEvent(peer,
                        std::string("offer-transition-queued") +
                            " generation=" + std::to_string(coalescedGeneration) +
                            " reason=" + requestedReason);
        return true;
    }
    if (!retiredWireSession.empty() && retiredWireSession != offerWireSession) {
        std::lock_guard<std::mutex> mapLock(peerSessionsMutex_);
        pendingRemoteCandidates_.erase(makePeerKey(peer->uuid, retiredWireSession));
    }
    recordPeerEvent(peer, std::string("offer-start generation=") + std::to_string(offerGeneration) +
                              " reason=" + requestedReason +
                              (rebuild ? " rebuild=1" : " rebuild=0"));

    bool clientOperationOk = true;
    std::string offerSdp;
    {
        std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            clientOperationOk = !peer->removed &&
                peer->offerCreationInProgress &&
                peer->activeOfferGeneration == offerGeneration &&
                peer->activeWireSession == offerWireSession;
        }
        if (rebuild) {
            // WebRtcClient owns the immutable, validated ICE snapshot from
            // initialization. Every reset reuses that exact rtc::Configuration;
            // recovery cannot substitute a later process-wide server list.
            peer->disconnectedSinceMs.store(steadyNowMs(), std::memory_order_relaxed);
            const bool wantVideo = peer->videoEnabled.load(std::memory_order_relaxed);
            const bool wantAudio = peer->audioEnabled.load(std::memory_order_relaxed) &&
                advertisesAudioSection();
            const VideoStateSnapshot videoState = videoStateSnapshot();
            // Preserve the reserved alpha transceiver on every transport
            // generation, but only activate it for an opted-in receiver.
            // WebRtcClient retains the reserved section's position before data.
            const bool wantAlpha = wantVideo && usesVp9AlphaTrack(videoState.config) &&
                peer->alphaAllowed.load(std::memory_order_relaxed);

            spdlog::info("[App] Rebuilding peer connection {}:{} reason={} media video={} audio={} alpha={}",
                         peer->uuid,
                         peer->session,
                         requestedReason,
                         wantVideo,
                         wantAudio,
                         wantAlpha);
            // Clear cached track-active hints before swapping transports so the video/audio threads'
            // try_to_lock fallback never routes a frame into the brand-new unopened transport.
            peer->lastObservedVideoTrackActive.store(false, std::memory_order_relaxed);
            peer->lastObservedAudioTrackActive.store(false, std::memory_order_relaxed);
            // Forget packed-sbs announcement state for this peer: TransportState::close() detaches
            // data-channel callbacks before closing, so handlePeerDataChannelState(open=false) will
            // not fire for the replaced transport.
            {
                std::lock_guard<std::mutex> announceLock(g_packedAlphaAnnounceMutex);
                g_packedAlphaAnnounceTracker.forget(packedAlphaAnnounceKey(peer->uuid, peer->session));
            }
            // Retire every pair completed before this reset reservation. The
            // operation mutex held by sendPeerOffer also prevents a live pair
            // from being split across the old and replacement transports.
            reservePeerAlphaAdmissionCutoff(peer);
            if (clientOperationOk &&
                !peer->client->resetPeerConnection(wantVideo, wantAudio, wantAlpha)) {
                spdlog::error("[WebRTC] Failed to rebuild peer connection for {}:{} during recovery offer",
                              peer->uuid,
                              peer->session);
                clientOperationOk = false;
            }
            if (clientOperationOk) {
                const uint64_t rebuiltClientGeneration = peer->client->transportGeneration();
                std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
                if (!peer->removed &&
                    peer->activeOfferGeneration == offerGeneration &&
                    peer->activeWireSession == offerWireSession) {
                    peer->clientTransportGeneration = rebuiltClientGeneration;
                } else {
                    clientOperationOk = false;
                }
            }
            if (clientOperationOk) {
                peer->dataChannelOpen.store(false, std::memory_order_relaxed);
                spdlog::info(
                    "[App] Rebuilt peer transport uuid={} retiredSession={} activeSession={} generation={} reason={}",
                    peer->uuid,
                    retiredWireSession,
                    offerWireSession,
                    offerGeneration,
                    requestedReason);
            }
            if (clientOperationOk && wantVideo && !peer->client->hasConfiguredVideoTrack()) {
                spdlog::error("[WebRTC] Failed to restore video track for {}:{} during recovery offer",
                              peer->uuid,
                              peer->session);
                clientOperationOk = false;
            }
            if (clientOperationOk && wantAudio && !peer->client->hasConfiguredAudioTrack()) {
                spdlog::error("[WebRTC] Failed to restore audio track for {}:{} during recovery offer",
                              peer->uuid,
                              peer->session);
                clientOperationOk = false;
            }
            if (clientOperationOk && (wantVideo || wantAudio || wantAlpha)) {
                peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
                reservePeerAlphaAdmissionCutoff(peer);
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
            }
        }

        if (clientOperationOk) {
            spdlog::info("[App] Creating offer {}:{} reason={} rebuildPeerConnection={}",
                         peer->uuid,
                         peer->session,
                         requestedReason,
                         rebuild);
            offerSdp = peer->client->createOffer();
            clientOperationOk = !offerSdp.empty();
        }
    }

    if (!clientOperationOk || offerSdp.empty()) {
        spdlog::error("[WebRTC] Failed to create offer for {}:{} (reason={})",
                      peer->uuid,
                      peer->session,
                      requestedReason);
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            if (peer->activeOfferGeneration == offerGeneration &&
                peer->activeWireSession == offerWireSession) {
                peer->offerCreationInProgress = false;
                peer->offerDispatched = false;
                peer->transportRetired = true;
            }
        }
        int64_t expected = 0;
        peer->disconnectedSinceMs.compare_exchange_strong(
            expected,
            steadyNowMs(),
            std::memory_order_relaxed,
            std::memory_order_relaxed);
        recordPeerEvent(peer, "offer-create-failed");
        return false;
    }

    signaling::SignalOffer offer;
    offer.uuid = peer->uuid;
    offer.session = offerWireSession;
    offer.streamId = peer->streamId;
    offer.sdp = offerSdp;

    bool sent = false;
    {
        std::lock_guard<std::mutex> signalingLock(signalingOpsMutex_);
        bool stillCurrent = false;
        uint64_t dispatchTransportGeneration = 0;
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            stillCurrent = !peer->removed &&
                peer->offerCreationInProgress &&
                peer->activeOfferGeneration == offerGeneration &&
                peer->activeWireSession == offerWireSession;
            if (stillCurrent) {
                peer->offerCreationInProgress = false;
                peer->offerDispatched = true;
                peer->lastLocalOfferSdp = offerSdp;
                dispatchTransportGeneration =
                    peer->activeTransportGeneration;
            }
        }
        if (!stillCurrent) {
            spdlog::warn("[App] Offer generation changed before dispatch {}:{} expected={}",
                         peer->uuid,
                         peer->session,
                         offerGeneration);
            return false;
        }
        sent = dispatchPeerOfferToSignaling(
            peer,
            offer,
            offerGeneration,
            dispatchTransportGeneration,
            requestedReason);
        if (!sent) {
            spdlog::error("[Signaling] Failed to send offer for {}:{} (reason={})",
                          peer->uuid,
                          peer->session,
                          requestedReason);
            recordPeerEvent(peer, "offer-send-failed");
        }
    }
    if (!sent) {
        // The offer never reached the wire. Revert the dispatched flag so new
        // candidates buffer for the next attempt instead of being sent against
        // an offer the receiver never saw.
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            if (peer->activeOfferGeneration == offerGeneration &&
                peer->activeWireSession == offerWireSession) {
                peer->offerDispatched = false;
            }
        }
        int64_t expected = 0;
        peer->disconnectedSinceMs.compare_exchange_strong(
            expected,
            steadyNowMs(),
            std::memory_order_relaxed,
            std::memory_order_relaxed);
        return false;
    }

    std::vector<PendingCandidate> bufferedCandidates;
    std::string candidateType = "local";
    {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        if (peer->removed ||
            peer->activeOfferGeneration != offerGeneration ||
            peer->activeWireSession != offerWireSession) {
            return false;
        }
        auto pending = peer->pendingCandidates.begin();
        while (pending != peer->pendingCandidates.end()) {
            if (pending->clientTransportGeneration ==
                peer->clientTransportGeneration) {
                bufferedCandidates.push_back(*pending);
            } else {
                recordPeerEvent(
                    peer, "local-candidate-dropped retired-transport-generation");
            }
            pending = peer->pendingCandidates.erase(pending);
        }
        candidateType = peer->candidateType;
    }

    bool allBufferedCandidatesSent = true;
    for (const auto &pending : bufferedCandidates) {
        signaling::SignalCandidate cand;
        cand.uuid = peer->uuid;
        cand.candidate = pending.candidate;
        cand.mid = pending.mid;
        cand.mlineIndex = pending.mlineIndex;
        cand.session = offerWireSession;
        cand.type = candidateType;
        {
            std::lock_guard<std::mutex> signalingLock(signalingOpsMutex_);
            bool stillCurrent = false;
            {
                std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
                stillCurrent = !peer->removed &&
                    peer->clientTransportGeneration ==
                        pending.clientTransportGeneration &&
                    peer->activeWireSession == offerWireSession &&
                    peer->offerDispatched;
            }
            if (!stillCurrent) {
                recordPeerEvent(peer, "local-candidate-dropped superseded-transport");
                continue;
            }
            if (!dispatchPeerCandidateToSignaling(
                    peer,
                    cand,
                    toLowerCopy(pending.candidate).find(" typ relay") !=
                        std::string::npos)) {
                allBufferedCandidatesSent = false;
            }
        }
    }
    recordPeerEvent(peer, std::string("offer-sent generation=") + std::to_string(offerGeneration) +
                              " reason=" + requestedReason);
    return allBufferedCandidatesSent;
}

void VersusApp::runQueuedPeerTransition(const std::shared_ptr<PeerSession> &peer, const char *trigger) {
    if (!peer || !peer->client) {
        return;
    }

    bool rebuild = false;
    bool applyMediaPlan = false;
    std::string reason;
    {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        if (peer->removed || !peer->queuedOfferTransition) {
            return;
        }
        const bool unresolvedOffer = peer->offerCreationInProgress ||
            (peer->offerDispatched && !peer->answerReceived);
        if (peer->answerApplicationInProgress ||
            peer->mediaPlanApplicationInProgress ||
            (unresolvedOffer && !peer->transportRetired &&
             !peer->queuedOfferRebuild)) {
            return;
        }

        rebuild = peer->queuedOfferRebuild || peer->transportRetired;
        applyMediaPlan = peer->queuedMediaPlan && !rebuild;
        reason = peer->queuedOfferReason.empty() ? "queued-transition" : peer->queuedOfferReason;
        peer->queuedOfferTransition = false;
        peer->queuedOfferRebuild = false;
        peer->queuedMediaPlan = false;
        peer->queuedOfferReason.clear();
        peer->renegotiationQueued.store(false, std::memory_order_relaxed);
    }

    spdlog::info("[App] Running queued peer transition {}:{} trigger={} reason={} rebuild={} mediaPlan={}",
                 peer->uuid,
                 peer->session,
                 trigger ? trigger : "unspecified",
                 reason,
                 rebuild,
                 applyMediaPlan);
    if (applyMediaPlan) {
        applyPeerMediaPlan(peer, reason.c_str());
    } else {
        sendPeerOffer(peer, reason.c_str(), rebuild);
    }
}

int VersusApp::renegotiatePeersForH264CodecFallback(const char *reason) {
    std::vector<std::shared_ptr<PeerSession>> peersToRenegotiate;
    {
        std::lock_guard<std::mutex> lock(peerSessionsMutex_);
        peersToRenegotiate.reserve(peerSessions_.size());
        for (const auto &entry : peerSessions_) {
            if (entry.second && entry.second->client) {
                peersToRenegotiate.push_back(entry.second);
            }
        }
    }

    int sentOffers = 0;
    for (const auto &peer : peersToRenegotiate) {
        if (!peer || !peer->client) {
            continue;
        }
        {
            std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
            peer->client->setVideoCodec(webrtc::PeerConfig::VideoCodec::H264, false);
        }
        if (sendPeerOffer(peer, reason ? reason : "codec-fallback-h264", true)) {
            sentOffers++;
        }
    }
    if (sentOffers > 0) {
        spdlog::info("[App] Sent {} H.264 fallback renegotiation offer(s) reason={}",
                     sentOffers,
                     reason ? reason : "codec-fallback-h264");
    }
    return sentOffers;
}

std::optional<video::VideoCodec> nextFallbackCodec(
    video::VideoCodec current,
    int packedWidth,
    int packedHeight,
    bool hevcAvailable) {
    const bool fitsH264 = packedWidth <= 4096 && packedHeight <= 4096;
    switch (current) {
        case video::VideoCodec::AV1:
            if (hevcAvailable) {
                return video::VideoCodec::H265;
            }
            return fitsH264 ? std::optional<video::VideoCodec>(video::VideoCodec::H264)
                            : std::nullopt;
        case video::VideoCodec::H265:
            return fitsH264 ? std::optional<video::VideoCodec>(video::VideoCodec::H264)
                            : std::nullopt;
        case video::VideoCodec::H264:
        case video::VideoCodec::VP9:
        case video::VideoCodec::VP8:
        default:
            return std::nullopt;
    }
}

bool VersusApp::fallbackCodecAfterRejectedVideoAnswer(const std::shared_ptr<PeerSession> &peer,
                                                      const char *source) {
    if (!peer || !peer->client) {
        return false;
    }
    if (!autoCodecFallbackEnabled_.load(std::memory_order_relaxed)) {
        const auto currentCodec = videoStateSnapshot().config.codec;
        if (peer->codecFallbackSteps.exchange(2, std::memory_order_relaxed) == 0) {
            emitRuntimeEvent(
                std::string("Viewer rejected ") + videoCodecName(currentCodec) +
                    " video; automatic codec fallback is disabled for this sender.",
                false);
            spdlog::warn("[App] Remote answer rejected {} video for {}:{} source={} with auto codec fallback disabled",
                         videoCodecName(currentCodec),
                         peer->uuid,
                         peer->session,
                         source ? source : "unknown");
        }
        return false;
    }
    const int step = peer->codecFallbackSteps.fetch_add(1, std::memory_order_relaxed);
    if (step >= 2) {
        spdlog::warn("[App] Remote answer rejected video for {}:{} source={} after codec fallback ladder was exhausted",
                     peer->uuid,
                     peer->session,
                     source ? source : "unknown");
        return false;
    }

    video::VideoCodec previousCodec = video::VideoCodec::H264;
    video::VideoCodec targetCodec = video::VideoCodec::H264;
    std::string fallbackEncoderName;
    std::string refusalNotice;
    {
        std::lock_guard<std::mutex> lock(videoSendMutex_);
        previousCodec = videoConfig_.codec;
        if (previousCodec != video::VideoCodec::AV1 &&
            previousCodec != video::VideoCodec::H265) {
            return false;
        }

        const int baseW = activeHqWidth_ > 0 ? activeHqWidth_ : std::max(2, videoConfig_.width & ~1);
        const int baseH = activeHqHeight_ > 0 ? activeHqHeight_ : std::max(2, videoConfig_.height & ~1);
        const int packedW = packedFrameWidth(videoConfig_, baseW);
        const int packedH = packedFrameHeight(videoConfig_, baseH);

        const auto firstCandidate = nextFallbackCodec(previousCodec, packedW, packedH, true);
        if (!firstCandidate.has_value()) {
            refusalNotice = std::string("Viewer rejected ") + videoCodecName(previousCodec) +
                ", and H.264 cannot encode packed frame " + std::to_string(packedW) + "x" +
                std::to_string(packedH) + " (> 4096 px); lower resolution or disable alpha packing.";
            spdlog::warn("[App] {}", refusalNotice);
        } else {
            const video::EncoderConfig previousConfig = videoConfig_;
            videoEncoder_.shutdown();
            clearAlphaEncodeQueues();
            {
                std::lock_guard<std::mutex> alphaLock(alphaEncoderMutex_);
                videoEncoderAlpha_.shutdown();
            }
            clearAlphaEncodeQueues();
            shutdownLqEncoderLocked();

            auto tryInitCodec = [&](video::VideoCodec codecCandidate) -> bool {
                video::EncoderConfig candidateConfig = previousConfig;
                candidateConfig.codec = codecCandidate;
                candidateConfig.enableAlpha = false;
                candidateConfig.forceFfmpegNvenc = false;
                if (!videoEncoder_.initialize(primaryEncoderConfigForActiveSource(candidateConfig))) {
                    return false;
                }
                videoConfig_ = candidateConfig;
                return true;
            };

            bool initialized = tryInitCodec(*firstCandidate);
            targetCodec = *firstCandidate;
            if (!initialized && previousCodec == video::VideoCodec::AV1 &&
                *firstCandidate == video::VideoCodec::H265) {
                const auto secondCandidate = nextFallbackCodec(previousCodec, packedW, packedH, false);
                if (secondCandidate.has_value()) {
                    initialized = tryInitCodec(*secondCandidate);
                    targetCodec = *secondCandidate;
                    if (initialized) {
                        // Skipped HEVC because local HEVC encoder init failed; consume second step.
                        peer->codecFallbackSteps.store(2, std::memory_order_relaxed);
                    }
                } else {
                    refusalNotice =
                        "Viewer rejected AV1, HEVC encoder failed, and H.264 cannot encode packed frame " +
                        std::to_string(packedW) + "x" + std::to_string(packedH) +
                        " (> 4096 px); lower resolution or disable alpha packing.";
                }
            }

            if (!initialized) {
                spdlog::error("[App] Remote rejected {} video but {} fallback initialization failed",
                              videoCodecName(previousCodec),
                              videoCodecName(targetCodec));
                if (videoEncoder_.initialize(primaryEncoderConfigForActiveSource(previousConfig))) {
                    videoConfig_ = previousConfig;
                    updateRoomQualityDecisionForCodecLocked();
                    activeHqWidth_ = std::max(2, previousConfig.width & ~1);
                    activeHqHeight_ = std::max(2, previousConfig.height & ~1);
                    publishVideoStateSnapshotLocked();
                } else {
                    spdlog::error("[App] Failed to restore {} encoder after rejected-video fallback failure",
                                  videoCodecName(previousCodec));
                }
            } else {
                updateRoomQualityDecisionForCodecLocked();
                activeHqWidth_ = std::max(2, videoConfig_.width & ~1);
                activeHqHeight_ = std::max(2, videoConfig_.height & ~1);
                hqAspectLocked_ = false;
                softwareExternalEncodeFailCount_ = 0;
                softwareExternalFailWindowStartMs_ = 0;
                softwareOverloadSamples_.store(0, std::memory_order_relaxed);
                pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
                lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
                fallbackEncoderName = videoEncoder_.activeEncoderName();
                publishVideoStateSnapshotLocked();
            }
        }
    }

    if (!refusalNotice.empty()) {
        emitRuntimeEvent(refusalNotice, false);
        return false;
    }
    if (fallbackEncoderName.empty() && videoStateSnapshot().config.codec != targetCodec) {
        return false;
    }
    syncRoomQualityDecision();

    emitRuntimeEvent(
        std::string("Viewer rejected ") + videoCodecName(previousCodec) +
            " video; switched to " + videoCodecName(targetCodec) + " fallback.",
        false);
    spdlog::warn("[App] Remote answer rejected {} video for {}:{} source={}; switched to {} fallback ({})",
                 videoCodecName(previousCodec),
                 peer->uuid,
                 peer->session,
                 source ? source : "unknown",
                 videoCodecName(targetCodec),
                 fallbackEncoderName);

    std::vector<std::shared_ptr<PeerSession>> peersToRenegotiate;
    {
        std::lock_guard<std::mutex> lock(peerSessionsMutex_);
        peersToRenegotiate.reserve(peerSessions_.size());
        for (const auto &entry : peerSessions_) {
            if (entry.second && entry.second->client) {
                peersToRenegotiate.push_back(entry.second);
            }
        }
    }

    const auto wireCodec = toPeerVideoCodec(targetCodec);
    const char *peerReason = targetCodec == video::VideoCodec::H265
        ? "video-codec-fallback-h265"
        : "video-codec-fallback-h264";
    const char *globalReason = targetCodec == video::VideoCodec::H265
        ? "global-video-codec-fallback-h265"
        : "global-video-codec-fallback-h264";

    bool sentTriggerPeerOffer = false;
    for (const auto &session : peersToRenegotiate) {
        if (!session || !session->client) {
            continue;
        }
        {
            std::lock_guard<std::recursive_mutex> clientLock(session->clientOperationMutex);
            session->client->setVideoCodec(wireCodec, false);
        }
        const char *reason = session.get() == peer.get() ? peerReason : globalReason;
        if (sendPeerOffer(session, reason, true) && session.get() == peer.get()) {
            sentTriggerPeerOffer = true;
        }
    }
    return sentTriggerPeerOffer;
}

void VersusApp::applyPeerAnswer(const std::shared_ptr<PeerSession> &peer,
                                const std::string &sdp,
                                const char *source,
                                const std::string &expectedWireSession) {
    if (!peer || !peer->client || sdp.empty()) {
        return;
    }

    uint64_t answerGeneration = 0;
    uint64_t answerTransportGeneration = 0;
    std::string answerWireSession;
    {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        if (peer->removed) {
            return;
        }
        if (!expectedWireSession.empty() &&
            peer->activeWireSession != expectedWireSession) {
            spdlog::warn(
                "[App] Rejecting stale-session answer before SDP apply uuid={} session={} activeSession={} source={}",
                peer->uuid,
                expectedWireSession,
                peer->activeWireSession,
                source ? source : "unknown");
            recordPeerEvent(peer, "answer-ignored stale-wire-session");
            return;
        }
        answerWireSession = peer->activeWireSession;
        if (peer->offerCreationInProgress || !peer->offerDispatched) {
            spdlog::warn("[App] Ignoring answer before offer dispatch {}:{} source={}",
                         peer->uuid,
                         peer->session,
                         source ? source : "unknown");
            recordPeerEvent(peer, "answer-ignored offer-not-dispatched");
            return;
        }

        if (peer->answerReceived || peer->answerApplicationInProgress) {
            spdlog::info("[App] Ignoring stale or replayed answer {}:{} source={} generation={}",
                         peer->uuid,
                         peer->session,
                         source ? source : "unknown",
                         peer->activeOfferGeneration);
            recordPeerEvent(peer, "answer-ignored stale-or-replayed");
            return;
        }

        answerGeneration = peer->activeOfferGeneration;
        answerTransportGeneration = peer->activeTransportGeneration;
        peer->answerApplicationInProgress = true;
    }

    spdlog::info("[App] Applying peer answer {}:{} source={}",
                 peer->uuid,
                 peer->session,
                 source ? source : "unknown");

    const auto activeCodec = videoStateSnapshot().config.codec;
    const bool codecEligibleForFallback =
        activeCodec == video::VideoCodec::AV1 || activeCodec == video::VideoCodec::H265;
    const bool codecFallbackQueued = sdpAnswerRejectsVideoMLine(sdp) &&
        codecEligibleForFallback &&
        fallbackCodecAfterRejectedVideoAnswer(peer, source);

    bool applied = codecFallbackQueued;
    if (!codecFallbackQueued) {
        std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
        bool stillCurrent = false;
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            stillCurrent = !peer->removed &&
                peer->answerApplicationInProgress &&
                peer->activeOfferGeneration == answerGeneration &&
                peer->activeTransportGeneration == answerTransportGeneration &&
                peer->activeWireSession == answerWireSession;
        }
        if (stillCurrent) {
            applied = peer->client->setRemoteDescription(sdp, "answer");
        }
    }

    bool runQueuedTransition = false;
    {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        if (peer->removed ||
            peer->activeOfferGeneration != answerGeneration ||
            peer->activeTransportGeneration != answerTransportGeneration ||
            peer->activeWireSession != answerWireSession) {
            peer->answerApplicationInProgress = false;
            return;
        }
        peer->answerApplicationInProgress = false;
        if (applied) {
            peer->answerReceived = true;
            peer->answeredOfferGeneration = answerGeneration;
            peer->answerCount.fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> diagnosticsLock(peer->diagnosticsMutex);
                peer->lastAnswerSource = source ? source : "unknown";
            }
        } else {
            // A description rejected by the transport cannot be repaired in
            // place. Retire this transport so the next offer rebuilds it.
            peer->transportRetired = true;
        }
        runQueuedTransition = peer->queuedOfferTransition;
    }

    if (!applied) {
        int64_t expected = 0;
        peer->disconnectedSinceMs.compare_exchange_strong(
            expected,
            steadyNowMs(),
            std::memory_order_relaxed,
            std::memory_order_relaxed);
        spdlog::warn("[App] Failed to apply peer answer {}:{} source={}",
                     peer->uuid,
                     peer->session,
                     source ? source : "unknown");
        recordPeerEvent(peer, std::string("answer-apply-failed source=") + (source ? source : "unknown"));
        if (runQueuedTransition) {
            runQueuedPeerTransition(peer, "answer-apply-failed");
        }
        return;
    }

    pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
    if (!codecFallbackQueued) {
        drainPendingRemoteCandidates(
            peer,
            answerGeneration,
            answerTransportGeneration,
            source ? source : "answer-applied");
    }
    recordPeerEvent(peer, std::string("answer-applied generation=") +
                              std::to_string(answerGeneration) +
                              " source=" + (source ? source : "unknown"));

    if (runQueuedTransition) {
        runQueuedPeerTransition(peer, codecFallbackQueued ? "codec-fallback-answer-consumed" : "answer-consumed");
    }
}

void VersusApp::applyPeerMediaPlan(const std::shared_ptr<PeerSession> &peer, const char *reason) {
    if (!peer || !peer->client) {
        return;
    }

    const std::string requestedReason = reason ? reason : "peer-media-plan";
    {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        const bool unresolvedOffer = peer->offerCreationInProgress ||
            (peer->offerDispatched && !peer->answerReceived);
        if (peer->removed) {
            return;
        }
        if (peer->answerApplicationInProgress || peer->mediaPlanApplicationInProgress ||
            unresolvedOffer || peer->transportRetired) {
            peer->queuedOfferTransition = true;
            peer->queuedMediaPlan = true;
            peer->queuedOfferRebuild = peer->queuedOfferRebuild || peer->transportRetired;
            if (peer->queuedOfferReason.empty()) {
                peer->queuedOfferReason = requestedReason;
            }
            peer->renegotiationQueued.store(true, std::memory_order_relaxed);
            spdlog::info("[App] Queued media-plan transition {}:{} reason={} generation={}",
                         peer->uuid,
                         peer->session,
                         requestedReason,
                         peer->activeOfferGeneration);
            return;
        }
        peer->mediaPlanApplicationInProgress = true;
    }

    const bool initReceived = peer->initReceived.load(std::memory_order_relaxed);
    const bool wantVideo = initReceived && peer->videoEnabled.load(std::memory_order_relaxed);
    const bool wantAudio = initReceived && peer->audioEnabled.load(std::memory_order_relaxed) &&
        advertisesAudioSection();
    const VideoStateSnapshot videoState = videoStateSnapshot();
    const bool wantAlpha = wantVideo &&
        usesVp9AlphaTrack(videoState.config) &&
        peer->alphaAllowed.load(std::memory_order_relaxed);

    bool dataChannelOpen = false;
    webrtc::MediaPlanChange change;
    {
        std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
        dataChannelOpen = peer->dataChannelOpen.load(std::memory_order_relaxed) ||
            peer->client->isDataChannelOpen();
        if (dataChannelOpen) {
            peer->dataChannelOpen.store(true, std::memory_order_relaxed);
            change = peer->client->ensureMediaTracks(wantVideo, wantAudio, wantAlpha);
        }
    }

    // A native receiver can reject the reserved inactive alpha section. This
    // also applies when capability arrived before init, so all media-plan
    // activation paths must install the active track on a fresh transport.
    const bool rebuildForAlpha = change.alphaAdded || change.alphaDirectionChanged;
    bool queuedTransition = false;
    {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        peer->mediaPlanApplicationInProgress = false;
        queuedTransition = peer->queuedOfferTransition;
        if (queuedTransition && rebuildForAlpha) {
            peer->queuedOfferRebuild = true;
        }
    }

    if (dataChannelOpen && change.videoAdded) {
        peer->waitingForKeyframe.store(true, std::memory_order_relaxed);
        reservePeerAlphaAdmissionCutoff(peer);
        pendingGlobalKeyframe_.store(true, std::memory_order_relaxed);
        lastKeyframeSendMs_.store(0, std::memory_order_relaxed);
    }

    if (queuedTransition) {
        runQueuedPeerTransition(peer, "media-plan-complete");
        return;
    }
    if (dataChannelOpen && change.changed) {
        sendPeerOffer(peer, requestedReason.c_str(), rebuildForAlpha);
    }
}

std::string VersusApp::makePeerKey(const std::string &uuid, const std::string &session) const {
    return uuid + "|" + session;
}

std::shared_ptr<VersusApp::PeerSession> VersusApp::findPeerSessionForSignalLocked(const std::string &uuid,
                                                                                   const std::string &session) const {
    if (uuid.empty()) {
        return nullptr;
    }

    const auto it = peerSessions_.find(uuid);
    if (it == peerSessions_.end() || !it->second) {
        return nullptr;
    }
    const auto &peer = it->second;
    if (!session.empty()) {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        if (peer->removed || peer->activeWireSession != session) {
            return nullptr;
        }
    }
    return peer;
}

bool VersusApp::isPeerTerminallyRetired(const PeerSession &peer) {
    if (peer.disconnectedSinceMs.load(std::memory_order_relaxed) <= 0) {
        return false;
    }
    std::lock_guard<std::mutex> negotiationLock(const_cast<std::mutex &>(peer.negotiationMutex));
    return peer.transportRetired &&
        !peer.sessionInitializing &&
        !peer.offerCreationInProgress &&
        !peer.queuedOfferTransition;
}

const char *VersusApp::encodeStageName(EncodeStage stage) {
    switch (stage) {
        case EncodeStage::Idle:
            return "idle";
        case EncodeStage::LockWait:
            return "lock_wait";
        case EncodeStage::Adapt:
            return "adapt";
        case EncodeStage::PrepareGpu:
            return "prepare_gpu";
        case EncodeStage::EncodeHq:
            return "encode_hq";
        case EncodeStage::EncodeLq:
            return "encode_lq";
        case EncodeStage::SendPeers:
            return "send_peers";
        default:
            return "unknown";
    }
}

bool VersusApp::hasViewerCapacityLocked(int maxViewers) const {
    if (maxViewers <= 0) {
        return true;
    }
    int activePeers = 0;
    for (const auto &entry : peerSessions_) {
        const auto &peer = entry.second;
        if (!peer || isPeerTerminallyRetired(*peer)) {
            continue;
        }
        ++activePeers;
    }
    return activePeers < maxViewers;
}

void VersusApp::handlePeerRemoteCandidate(const std::shared_ptr<PeerSession> &peer,
                                          const signaling::SignalCandidate &cand,
                                          const char *source) {
    if (!peer || !peer->client || cand.candidate.empty()) {
        return;
    }

    uint64_t candidateGeneration = 0;
    uint64_t candidateTransportGeneration = 0;
    std::string candidateWireSession;
    bool queueCandidate = false;
    {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        if (peer->removed) {
            return;
        }
        if (!cand.session.empty() && cand.session != peer->activeWireSession) {
            spdlog::warn(
                "[Signaling] Rejecting stale-session remote ICE candidate before content routing uuid={} session={} activeSession={} source={}",
                peer->uuid,
                cand.session,
                peer->activeWireSession,
                source ? source : "unknown");
            recordPeerEvent(peer, "remote-candidate-dropped stale-wire-session");
            return;
        }
        candidateGeneration = peer->activeOfferGeneration;
        candidateTransportGeneration = peer->activeTransportGeneration;
        candidateWireSession = peer->activeWireSession;
        queueCandidate = peer->sessionInitializing ||
            peer->offerCreationInProgress ||
            peer->answerApplicationInProgress ||
            !peer->offerDispatched ||
            !peer->answerReceived;
    }

    signaling::SignalCandidate routed = cand;
    routed.uuid = peer->uuid;
    routed.session = candidateWireSession;
    if (queueCandidate) {
        bool queued = false;
        {
            // Revalidate under map -> negotiation ordering so answer commit +
            // drain cannot pass between the pending-state decision and queue
            // insertion, leaving a candidate stranded until another answer.
            std::lock_guard<std::mutex> mapLock(peerSessionsMutex_);
            const auto it = peerSessions_.find(peer->uuid);
            if (it == peerSessions_.end() || !it->second || it->second.get() != peer.get()) {
                return;
            }
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            if (peer->removed) {
                return;
            }
            if (peer->activeWireSession != candidateWireSession) {
                spdlog::warn(
                    "[Signaling] Rejecting stale-session remote ICE candidate after transport rotation uuid={} session={} activeSession={} source={}",
                    peer->uuid,
                    candidateWireSession,
                    peer->activeWireSession,
                    source ? source : "unknown");
                recordPeerEvent(peer, "remote-candidate-dropped rotated-wire-session");
                return;
            }
            candidateGeneration = peer->activeOfferGeneration;
            candidateTransportGeneration = peer->activeTransportGeneration;
            queueCandidate = peer->sessionInitializing ||
                peer->offerCreationInProgress ||
                peer->answerApplicationInProgress ||
                !peer->offerDispatched ||
                !peer->answerReceived;
            if (queueCandidate) {
                queuePendingRemoteCandidateLocked(
                    routed,
                    steadyNowMs(),
                    candidateGeneration,
                    candidateTransportGeneration);
                queued = true;
            }
        }
        if (queued) {
            recordPeerEvent(peer, "remote-candidate-buffered generation=" +
                                      std::to_string(candidateGeneration));
            return;
        }
    }

    bool applied = false;
    {
        std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
        bool stillCurrent = false;
        uint64_t activeGeneration = 0;
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            activeGeneration = peer->activeOfferGeneration;
            stillCurrent = !peer->removed &&
                peer->activeTransportGeneration == candidateTransportGeneration &&
                peer->activeWireSession == candidateWireSession &&
                !peer->transportRetired;
        }
        if (!stillCurrent) {
            spdlog::warn("[Signaling] Rejecting stale-generation remote ICE candidate {}:{} source={} queuedGeneration={} activeGeneration={}",
                         peer->uuid,
                         peer->session,
                         source ? source : "unknown",
                         candidateGeneration,
                         activeGeneration);
            recordPeerEvent(peer, "remote-candidate-dropped stale-generation");
            return;
        }
        applied = peer->client->addRemoteCandidate(routed.candidate, routed.mid, routed.mlineIndex);
    }
    if (applied) {
        peer->remoteCandidatesApplied.fetch_add(1, std::memory_order_relaxed);
        recordPeerEvent(peer, std::string("remote-candidate-applied ") +
                                  (source ? source : "unknown") +
                                  " generation=" + std::to_string(candidateGeneration));
    }
}

void VersusApp::queuePendingRemoteCandidateLocked(const signaling::SignalCandidate &cand,
                                                  int64_t nowMs,
                                                  uint64_t offerGeneration,
                                                  uint64_t transportGeneration) {
    if (cand.uuid.empty() || cand.candidate.empty()) {
        spdlog::debug("[Signaling] Ignoring candidate without queueable peer identity uuid={} session={}",
                      cand.uuid,
                      cand.session);
        return;
    }

    auto &queue = pendingRemoteCandidates_[makePeerKey(cand.uuid, cand.session)];

    std::size_t expiredCount = 0;
    while (!queue.empty() && nowMs - queue.front().queuedAtMs > kPendingRemoteCandidateTtlMs) {
        queue.erase(queue.begin());
        ++expiredCount;
    }
    if (expiredCount > 0) {
        spdlog::warn("[Signaling] Dropped {} stale queued remote ICE candidates uuid={} session={}",
                     expiredCount,
                     cand.uuid,
                     cand.session);
    }

    if (queue.size() >= kPendingRemoteCandidatesMaxPerPeer) {
        queue.erase(queue.begin());
        spdlog::warn("[Signaling] Pending remote ICE queue full; dropping oldest candidate uuid={} session={}",
                     cand.uuid,
                     cand.session);
    }

    queue.push_back({
        cand.uuid,
        cand.session,
        cand.candidate,
        cand.mid,
        cand.mlineIndex,
        nowMs,
        offerGeneration,
        transportGeneration,
    });
    spdlog::info("[Signaling] Queued remote ICE candidate uuid={} session={} generation={} transportGeneration={} queued={}",
                 cand.uuid,
                 cand.session,
                 offerGeneration,
                 transportGeneration,
                 queue.size());
}

std::vector<VersusApp::PendingRemoteCandidate> VersusApp::takePendingRemoteCandidatesLocked(
    const std::string &uuid,
    const std::string &session,
    int64_t nowMs,
    uint64_t offerGeneration,
    uint64_t transportGeneration) {
    std::vector<PendingRemoteCandidate> drained;
    if (uuid.empty()) {
        return drained;
    }

    int matchingPeerCount = 0;
    for (const auto &entry : peerSessions_) {
        if (entry.second && entry.second->uuid == uuid) {
            ++matchingPeerCount;
        }
    }

    auto drainKey = [&](const std::string &key) {
        const auto it = pendingRemoteCandidates_.find(key);
        if (it == pendingRemoteCandidates_.end()) {
            return;
        }

        std::size_t expiredCount = 0;
        for (const auto &pending : it->second) {
            if (nowMs - pending.queuedAtMs > kPendingRemoteCandidateTtlMs) {
                ++expiredCount;
                continue;
            }
            const bool generationMatches = pending.transportGeneration == transportGeneration ||
                (pending.transportGeneration == 0 && transportGeneration == 1);
            if (!generationMatches) {
                spdlog::warn("[Signaling] Dropped stale-generation remote ICE candidate key={} queuedGeneration={} activeGeneration={} queuedTransportGeneration={} activeTransportGeneration={}",
                             key,
                             pending.offerGeneration,
                             offerGeneration,
                             pending.transportGeneration,
                             transportGeneration);
                continue;
            }
            drained.push_back(pending);
        }
        if (expiredCount > 0) {
            spdlog::warn("[Signaling] Dropped {} stale queued remote ICE candidates for key={}",
                         expiredCount,
                         key);
        }
        pendingRemoteCandidates_.erase(it);
    };

    const std::string exactKey = makePeerKey(uuid, session);
    drainKey(exactKey);

    const std::string emptySessionKey = makePeerKey(uuid, "");
    if (session.empty() || emptySessionKey == exactKey) {
        return drained;
    }

    if (matchingPeerCount == 1) {
        drainKey(emptySessionKey);
    } else if (pendingRemoteCandidates_.find(emptySessionKey) != pendingRemoteCandidates_.end()) {
        spdlog::warn("[Signaling] Keeping queued empty-session ICE candidates for ambiguous uuid={} peerCount={}",
                     uuid,
                     matchingPeerCount);
    }

    return drained;
}

void VersusApp::drainPendingRemoteCandidates(const std::shared_ptr<PeerSession> &peer,
                                             uint64_t offerGeneration,
                                             uint64_t transportGeneration,
                                             const char *reason) {
    if (!peer || !peer->client) {
        return;
    }

    std::vector<PendingRemoteCandidate> pendingCandidates;
    std::string activeWireSession;
    {
        std::lock_guard<std::mutex> lock(peerSessionsMutex_);
        const auto it = peerSessions_.find(peer->uuid);
        if (it == peerSessions_.end() || !it->second || it->second.get() != peer.get()) {
            return;
        }
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            if (peer->removed ||
                peer->activeOfferGeneration != offerGeneration ||
                peer->activeTransportGeneration != transportGeneration) {
                return;
            }
            activeWireSession = peer->activeWireSession;
        }
        pendingCandidates = takePendingRemoteCandidatesLocked(
            peer->uuid,
            activeWireSession,
            steadyNowMs(),
            offerGeneration,
            transportGeneration);
    }

    if (pendingCandidates.empty()) {
        return;
    }

    spdlog::info("[Signaling] Draining {} queued remote ICE candidates for {}:{} reason={}",
                 pendingCandidates.size(),
                 peer->uuid,
                 activeWireSession,
                 reason ? reason : "unspecified");
    int appliedCount = 0;
    std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
    for (const auto &pending : pendingCandidates) {
        bool stillCurrent = false;
        uint64_t activeGeneration = 0;
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            activeGeneration = peer->activeOfferGeneration;
            stillCurrent = !peer->removed &&
                peer->activeTransportGeneration == transportGeneration &&
                peer->activeWireSession == activeWireSession &&
                !peer->transportRetired;
        }
        if (!stillCurrent) {
            spdlog::warn("[Signaling] Dropped stale-generation remote ICE candidate during drain {}:{} queuedGeneration={} activeGeneration={}",
                         peer->uuid,
                         peer->session,
                         pending.offerGeneration,
                         activeGeneration);
            continue;
        }
        if (peer->client->addRemoteCandidate(pending.candidate, pending.mid, pending.mlineIndex)) {
            ++appliedCount;
        }
    }
    peer->remoteCandidatesApplied.fetch_add(appliedCount, std::memory_order_relaxed);
    recordPeerEvent(peer, "remote-candidates-drained count=" + std::to_string(appliedCount) +
                              " generation=" + std::to_string(offerGeneration));
}

void VersusApp::removePeerSession(const std::shared_ptr<PeerSession> &peer, const char *reason) {
    if (!peer) {
        return;
    }

    std::string activeWireSession;
    {
        std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
        if (peer->removed) {
            return;
        }
        peer->removed = true;
        peer->queuedOfferTransition = false;
        peer->queuedOfferRebuild = false;
        peer->queuedMediaPlan = false;
        peer->renegotiationQueued.store(false, std::memory_order_relaxed);
        activeWireSession = peer->activeWireSession;
    }
    cancelDuplicateOfferRecheck(peer, reason ? reason : "peer-removed");

    // The peer is gone, so its announcement bookkeeping is too: a later connection that reuses the
    // uuid or session must announce again instead of being suppressed by a stale entry.
    {
        std::lock_guard<std::mutex> lock(g_packedAlphaAnnounceMutex);
        g_packedAlphaAnnounceTracker.forget(packedAlphaAnnounceKey(peer->uuid, peer->session));
    }

    std::shared_ptr<PeerSession> removedPeer;
    bool hasRemainingPeers = true;
    {
        std::lock_guard<std::mutex> lock(peerSessionsMutex_);
        const auto it = peerSessions_.find(peer->uuid);
        if (it == peerSessions_.end() || !it->second || it->second.get() != peer.get()) {
            return;
        }
        removedPeer = it->second;
        peerSessions_.erase(it);
        pendingRemoteCandidates_.erase(makePeerKey(peer->uuid, peer->session));
        if (activeWireSession != peer->session) {
            pendingRemoteCandidates_.erase(makePeerKey(peer->uuid, activeWireSession));
        }
        const bool hasOtherSameUuid = std::any_of(
            peerSessions_.begin(),
            peerSessions_.end(),
            [&](const auto &entry) {
                return entry.second && entry.second->uuid == peer->uuid;
            });
        if (!hasOtherSameUuid) {
            pendingRemoteCandidates_.erase(makePeerKey(peer->uuid, ""));
        }
        hasRemainingPeers = !peerSessions_.empty();
    }

    {
        std::lock_guard<std::mutex> diagnosticsLock(removedPeer->diagnosticsMutex);
        removedPeer->lastRemovalReason = reason ? reason : "unspecified";
    }
    {
        std::lock_guard<std::mutex> healthLock(healthStateMutex_);
        lastPeerDisconnectReason_ = reason ? reason : "unspecified";
    }

    spdlog::info("[App] Removed peer session {}:{} reason={} remainingPeers={}",
                 removedPeer->uuid,
                 removedPeer->session,
                 reason ? reason : "unspecified",
                 hasRemainingPeers ? "yes" : "no");
    recordPeerEvent(removedPeer, std::string("session-removed reason=") + (reason ? reason : "unspecified"));
    shutdownPeerClientAsync(removedPeer);
    if (!hasRemainingPeers && lqEncoderInitialized_.load(std::memory_order_relaxed)) {
        std::unique_lock<std::mutex> lock(videoSendMutex_, std::try_to_lock);
        if (lock.owns_lock()) {
            shutdownLqEncoderLocked();
        }
    }
}

void VersusApp::shutdownPeerClientAsync(const std::shared_ptr<PeerSession> &peer) {
    if (!peer) {
        return;
    }

    reapCompletedPeerShutdowns();
    auto shutdownFuture = std::async(std::launch::async, [peer]() {
        try {
            // First block new callback admission and wait for callbacks already
            // using App state. Executor-dispatched handlers have already left
            // that callback gate, so wait for their separate lifetime lease
            // before taking the client operation mutex. The order must remain
            // callback gate -> handler lifetime -> client operation.
            auto *client = peer->client.get();
            if (!client) {
                return;
            }
            client->prepareForShutdown();
            std::lock_guard<std::recursive_mutex> callbackOperationLock(
                peer->callbackOperationMutex);
            std::lock_guard<std::recursive_mutex> clientLock(peer->clientOperationMutex);
            client->shutdown();
        } catch (const std::exception &e) {
            spdlog::warn("[WebRTC] Peer shutdown threw exception: {}", e.what());
        } catch (...) {
            spdlog::warn("[WebRTC] Peer shutdown threw unknown exception");
        }
    });
    std::lock_guard<std::mutex> lock(peerShutdownTasksMutex_);
    peerShutdownFutures_.push_back(std::move(shutdownFuture));
}

void VersusApp::reapCompletedPeerShutdowns() {
    std::lock_guard<std::mutex> lock(peerShutdownTasksMutex_);
    auto it = peerShutdownFutures_.begin();
    while (it != peerShutdownFutures_.end()) {
        if (!it->valid()) {
            it = peerShutdownFutures_.erase(it);
            continue;
        }
        if (it->wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        it->wait();
        it = peerShutdownFutures_.erase(it);
    }
}

void VersusApp::waitForPendingPeerShutdowns() {
    for (;;) {
        std::vector<std::future<void>> pending;
        {
            std::lock_guard<std::mutex> lock(peerShutdownTasksMutex_);
            if (peerShutdownFutures_.empty()) {
                return;
            }
            pending.swap(peerShutdownFutures_);
        }

        for (auto &future : pending) {
            if (future.valid()) {
                future.wait();
            }
        }
    }
}

void VersusApp::clearPeerSessions() {
    std::vector<std::shared_ptr<PeerSession>> peers;
    {
        std::lock_guard<std::mutex> lock(peerSessionsMutex_);
        peers.reserve(peerSessions_.size());
        for (auto &entry : peerSessions_) {
            if (entry.second) {
                peers.push_back(entry.second);
            }
        }
        peerSessions_.clear();
        pendingRemoteCandidates_.clear();
    }

    for (const auto &peer : peers) {
        {
            std::lock_guard<std::mutex> negotiationLock(peer->negotiationMutex);
            peer->removed = true;
            peer->queuedOfferTransition = false;
            peer->queuedOfferRebuild = false;
            peer->queuedMediaPlan = false;
        }
        // The peer is going away, so its announcement bookkeeping must go with it: a later session
        // that reuses the uuid would otherwise be treated as already announced and skip its
        // announcement entirely.
        {
            std::lock_guard<std::mutex> announceLock(g_packedAlphaAnnounceMutex);
            g_packedAlphaAnnounceTracker.forget(packedAlphaAnnounceKey(peer->uuid, peer->session));
        }
        shutdownPeerClientAsync(peer);
    }
    cancelDuplicateOfferRechecks(false, "clear-peer-sessions");
    if (lqEncoderInitialized_.load(std::memory_order_relaxed)) {
        std::unique_lock<std::mutex> lock(videoSendMutex_, std::try_to_lock);
        if (lock.owns_lock()) {
            shutdownLqEncoderLocked();
        }
    }
}

}  // namespace versus::app


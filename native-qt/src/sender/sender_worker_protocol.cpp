#include "versus/sender/sender_worker_protocol.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>

namespace versus::sender {

namespace {

using json = nlohmann::json;

json parseLine(std::string_view line)
{
    return json::parse(line.begin(), line.end(), nullptr, /*allow_exceptions=*/false);
}

std::string stringField(const json &object, const char *key, const std::string &fallback = {})
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) {
        return fallback;
    }
    return it->get<std::string>();
}

bool intFieldChecked(const json &object, const char *key, int &out)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) {
        return false;
    }
    if (it->is_number_unsigned()) {
        const auto wide = it->get<std::uint64_t>();
        if (wide > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
            return false;
        }
        out = static_cast<int>(wide);
        return true;
    }
    const auto wide = it->get<std::int64_t>();
    if (wide < static_cast<std::int64_t>(std::numeric_limits<int>::min()) ||
        wide > static_cast<std::int64_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    out = static_cast<int>(wide);
    return true;
}

int intField(const json &object, const char *key, int fallback)
{
    int value = fallback;
    if (object.contains(key) && intFieldChecked(object, key, value)) {
        return value;
    }
    return fallback;
}

std::int64_t int64Field(const json &object, const char *key, std::int64_t fallback)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) {
        return fallback;
    }
    if (it->is_number_unsigned()) {
        const auto wide = it->get<std::uint64_t>();
        if (wide > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return fallback;
        }
        return static_cast<std::int64_t>(wide);
    }
    return it->get<std::int64_t>();
}

std::uint64_t unsignedField(const json &object, const char *key, std::uint64_t fallback)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_unsigned()) {
        return fallback;
    }
    return it->get<std::uint64_t>();
}

double doubleField(const json &object, const char *key, double fallback)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number()) {
        return fallback;
    }
    return it->get<double>();
}

bool boolField(const json &object, const char *key, bool fallback)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_boolean()) {
        return fallback;
    }
    return it->get<bool>();
}

const char *videoSourceModeName(app::VideoSourceMode mode)
{
    switch (mode) {
        case app::VideoSourceMode::Window: return "window";
        case app::VideoSourceMode::Spout: return "spout";
        case app::VideoSourceMode::Camera: return "camera";
    }
    return "window";
}

app::VideoSourceMode parseVideoSourceMode(std::string_view value)
{
    if (value == "spout") return app::VideoSourceMode::Spout;
    if (value == "camera") return app::VideoSourceMode::Camera;
    return app::VideoSourceMode::Window;
}

const char *audioSourceModeName(app::AudioSourceMode mode)
{
    switch (mode) {
        case app::AudioSourceMode::SelectedWindow: return "selected-window";
        case app::AudioSourceMode::DefaultOutput: return "default-output";
        case app::AudioSourceMode::CommunicationsOutput: return "communications-output";
        case app::AudioSourceMode::DefaultMicrophone: return "default-microphone";
        case app::AudioSourceMode::None: return "none";
    }
    return "selected-window";
}

app::AudioSourceMode parseAudioSourceMode(std::string_view value)
{
    if (value == "default-output") return app::AudioSourceMode::DefaultOutput;
    if (value == "communications-output") return app::AudioSourceMode::CommunicationsOutput;
    if (value == "default-microphone") return app::AudioSourceMode::DefaultMicrophone;
    if (value == "none") return app::AudioSourceMode::None;
    return app::AudioSourceMode::SelectedWindow;
}

const char *outputProtocolWireName(output::Protocol protocol)
{
    switch (protocol) {
        case output::Protocol::VdoNinja: return "vdo";
        case output::Protocol::Whip: return "whip";
        case output::Protocol::Srt: return "srt";
        case output::Protocol::Rtmp: return "rtmp";
        case output::Protocol::Rtsp: return "rtsp";
        case output::Protocol::RtspUdp: return "rtsp-udp";
        case output::Protocol::Udp: return "udp";
        case output::Protocol::Rist: return "rist";
    }
    return "vdo";
}

output::Protocol parseOutputProtocolSafe(std::string_view value)
{
    if (value == "whip") return output::Protocol::Whip;
    if (value == "srt") return output::Protocol::Srt;
    if (value == "rtmp" || value == "rtmps") return output::Protocol::Rtmp;
    if (value == "rtsp" || value == "rtspt") return output::Protocol::Rtsp;
    if (value == "rtsp-udp") return output::Protocol::RtspUdp;
    if (value == "udp") return output::Protocol::Udp;
    if (value == "rist") return output::Protocol::Rist;
    return output::Protocol::VdoNinja;
}

const char *iceModeWireName(webrtc::IceMode mode)
{
    switch (mode) {
        case webrtc::IceMode::All: return "all";
        case webrtc::IceMode::HostOnly: return "host-only";
        case webrtc::IceMode::Relay: return "relay";
        case webrtc::IceMode::StunOnly: return "stun-only";
    }
    return "all";
}

webrtc::IceMode parseIceMode(std::string_view value)
{
    if (value == "host-only") return webrtc::IceMode::HostOnly;
    if (value == "relay") return webrtc::IceMode::Relay;
    if (value == "stun-only") return webrtc::IceMode::StunOnly;
    return webrtc::IceMode::All;
}

const char *outputStateWireName(output::State state)
{
    switch (state) {
        case output::State::Stopped: return "stopped";
        case output::State::Connecting: return "connecting";
        case output::State::Live: return "live";
        case output::State::Reconnecting: return "reconnecting";
        case output::State::Error: return "error";
    }
    return "stopped";
}

output::State parseOutputState(std::string_view value)
{
    if (value == "connecting") return output::State::Connecting;
    if (value == "live") return output::State::Live;
    if (value == "reconnecting") return output::State::Reconnecting;
    if (value == "error") return output::State::Error;
    return output::State::Stopped;
}

json encodeLiveState(const SenderLiveStateInfo &info)
{
    return json{
        {"is_external_output", info.isExternalOutput},
        {"encoder_name", info.encoderName},
        {"requested_encoder_mode", info.requestedEncoderMode},
        {"encoder_category", info.encoderCategory},
        {"encoder_fallback_reason", info.encoderFallbackReason},
        {"codec_name", info.codecName},
        {"hardware_encoder", info.hardwareEncoder},
        {"share_link", info.shareLink},
    };
}

SenderLiveStateInfo decodeLiveState(const json &object)
{
    SenderLiveStateInfo info;
    info.isExternalOutput = boolField(object, "is_external_output", false);
    info.encoderName = stringField(object, "encoder_name");
    info.requestedEncoderMode = stringField(object, "requested_encoder_mode");
    info.encoderCategory = stringField(object, "encoder_category");
    info.encoderFallbackReason = stringField(object, "encoder_fallback_reason");
    info.codecName = stringField(object, "codec_name");
    info.hardwareEncoder = boolField(object, "hardware_encoder", false);
    info.shareLink = stringField(object, "share_link");
    return info;
}

}  // namespace

std::string encodeSenderCommand(const SenderCommand &command)
{
    json object;
    switch (command.kind) {
        case SenderCommandKind::Start: {
            const SenderStartConfig &s = command.start;
            object["cmd"] = "start";
            object["slot"] = s.slot;
            if (!s.logPath.empty()) {
                object["log_path"] = s.logPath;
            }
            object["video_source_mode"] = videoSourceModeName(s.videoSourceMode);
            object["selected_source_id"] = s.selectedSourceId;
            object["camera_capture_width"] = s.cameraCaptureWidth;
            object["camera_capture_height"] = s.cameraCaptureHeight;
            object["camera_capture_fps"] = s.cameraCaptureFps;

            const auto &enc = s.encoderConfig;
            object["encoder"] = {
                {"codec", static_cast<int>(enc.codec)},
                {"preferred_hardware", static_cast<int>(enc.preferredHardware)},
                {"explicit_encoder_selection", enc.explicitEncoderSelection},
                {"force_ffmpeg_nvenc", enc.forceFfmpegNvenc},
                {"prefer_in_process_mf", enc.preferInProcessMf},
                {"ffmpeg_path", enc.ffmpegPath},
                {"ffmpeg_options", enc.ffmpegOptions},
                {"require_every_frame_keyframe", enc.requireEveryFrameKeyframe},
                {"enable_alpha", enc.enableAlpha},
                {"alpha_background_mode", static_cast<int>(enc.alphaBackgroundMode)},
                {"alpha_background_r", enc.alphaBackgroundRed},
                {"alpha_background_g", enc.alphaBackgroundGreen},
                {"alpha_background_b", enc.alphaBackgroundBlue},
                {"alpha_packing", static_cast<int>(enc.alphaPacking)},
                {"prefers_nv12_frames", enc.prefersNv12Frames},
                {"width", enc.width},
                {"height", enc.height},
                {"frame_rate", enc.frameRate},
                {"bitrate", enc.bitrate},
                {"min_bitrate", enc.minBitrate},
                {"max_bitrate", enc.maxBitrate},
                {"gop_size", enc.gopSize},
                {"b_frames", enc.bFrames},
                {"low_latency", enc.lowLatency},
            };

            const auto &opts = s.startOptions;
            object["start_options"] = {
                {"output",
                 {
                     {"protocol", outputProtocolWireName(opts.output.protocol)},
                     {"url", opts.output.url},
                     {"bearer_token", opts.output.bearerToken},
                     {"stream_key", opts.output.streamKey},
                     {"stream_id", opts.output.streamId},
                     {"passphrase", opts.output.passphrase},
                     {"latency_ms", opts.output.latencyMs},
                     {"aac_bitrate_kbps", opts.output.aacBitrateKbps},
                 }},
                {"room", opts.room},
                {"password", opts.password},
                {"label", opts.label},
                {"stream_id", opts.streamId},
                {"server", opts.server},
                {"salt", opts.salt},
                {"max_viewers", opts.maxViewers},
                {"room_mode_lq_enabled", opts.roomModeLqEnabled},
                {"remote_control_enabled", opts.remoteControlEnabled},
                {"remote_control_token", opts.remoteControlToken},
                {"ice_mode", iceModeWireName(opts.iceMode)},
                {"auto_codec_fallback", opts.autoCodecFallback},
            };

            object["audio_source_mode"] = audioSourceModeName(s.audioSourceMode);
            object["include_microphone"] = s.includeMicrophone;
            object["microphone_device_id"] = s.microphoneDeviceId;
            object["primary_audio_gain"] = s.primaryAudioGain;
            object["microphone_audio_gain"] = s.microphoneAudioGain;
            object["audio_limiter_enabled"] = s.audioLimiterEnabled;
            object["primary_muted"] = s.primaryMuted;
            object["microphone_muted"] = s.microphoneMuted;
            object["audio_bitrate_kbps"] = s.audioBitrateKbps;
            object["audio_channels"] = s.audioChannels;
            object["pcm_audio"] = s.pcmAudio;
            object["audio_red"] = s.audioRed;
            object["send_pacing_enabled"] = s.sendPacingEnabled;
            object["send_pacing_max_queue_ms"] = s.sendPacingMaxQueueMs;
            object["packed_alpha_shoulder_clamp"] = s.packedAlphaShoulderClamp;
            break;
        }
        case SenderCommandKind::Stop:
            object["cmd"] = "stop";
            break;
        case SenderCommandKind::SetLiveBitrate:
            object["cmd"] = "set_live_bitrate";
            object["kbps"] = command.liveBitrateKbps;
            break;
        case SenderCommandKind::SetMutes:
            object["cmd"] = "set_mutes";
            object["primary_muted"] = command.primaryMuted;
            object["microphone_muted"] = command.microphoneMuted;
            break;
        case SenderCommandKind::SetSendPacing:
            object["cmd"] = "set_send_pacing";
            object["enabled"] = command.sendPacingEnabled;
            object["max_queue_ms"] = command.sendPacingMaxQueueMs;
            break;
        case SenderCommandKind::SetShoulderClamp:
            object["cmd"] = "set_shoulder_clamp";
            object["enabled"] = command.packedAlphaShoulderClamp;
            break;
        case SenderCommandKind::RefreshPeerTransports:
            object["cmd"] = "refresh_peer_transports";
            break;
        case SenderCommandKind::GetDiagnostics:
            object["cmd"] = "get_diagnostics";
            break;
    }
    return object.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string encodeSenderEvent(const SenderEvent &event)
{
    json object;
    switch (event.kind) {
        case SenderEventKind::State:
            object["event"] = "state";
            object["state"] = event.state;
            object["detail"] = event.detail;
            object["live_info"] = encodeLiveState(event.liveInfo);
            break;
        case SenderEventKind::Stats: {
            const SenderWorkerStats &st = event.stats;
            const auto &m = st.metrics;
            const auto &h = st.health;
            const auto &sh = st.sourceHealth;
            const auto &os = st.outputStatus;
            object["event"] = "stats";
            object["metrics"] = {
                {"video_bitrate_kbps", m.videoBitrateKbps},
                {"audio_bitrate_kbps", m.audioBitrateKbps},
                {"frame_rate", m.frameRate},
                {"dropped_frame_rate", m.droppedFrameRate},
                {"width", m.width},
                {"height", m.height},
                {"codec", m.codec},
                {"encoder", m.encoder},
                {"peer_count", m.peerCount},
                {"hq_peer_count", m.hqPeerCount},
                {"lq_peer_count", m.lqPeerCount},
                {"active_video_peers", m.activeVideoPeers},
                {"active_audio_peers", m.activeAudioPeers},
                {"video_frames_captured", m.videoFramesCaptured},
                {"video_frames_sent", m.videoFramesSent},
                {"video_frames_dropped", m.videoFramesDropped},
                {"video_frames_dropped_expired_slot", m.videoFramesDroppedExpiredSlot},
                {"has_rtt", m.roundTripTimeMs.has_value()},
                {"rtt_ms", m.roundTripTimeMs.value_or(0)},
                {"audio_packets_sent", m.audioPacketsSent},
                {"audio_bytes_sent", m.audioBytesSent},
                {"video_encode_failures", m.videoEncodeFailures},
                {"video_encode_timeouts", m.videoEncodeTimeouts},
                {"video_encode_hard_failures", m.videoEncodeHardFailures},
                {"video_send_failures", m.videoSendFailures},
                {"alpha_packets_sent", m.alphaPacketsSent},
                {"alpha_encode_failures", m.alphaEncodeFailures},
                {"alpha_encode_timeouts", m.alphaEncodeTimeouts},
                {"alpha_frames_queued", m.alphaFramesQueued},
                {"alpha_frames_dropped", m.alphaFramesDropped},
                {"alpha_send_failures", m.alphaSendFailures},
                {"audio_send_failures", m.audioSendFailures},
                {"send_pacing_enabled", m.sendPacingEnabled},
                {"send_pacing_active", m.sendPacingActive},
                {"send_pacing_kbps", m.sendPacingKbps},
                {"pacer_max_queue_ms", m.pacerMaxQueueMs},
                {"pacer_queued_bytes", m.pacerQueuedBytes},
                {"pacer_overflow_packets", m.pacerOverflowPackets},
                {"pacer_send_failures", m.pacerSendFailures},
            };
            object["health"] = {
                {"ice_mode", h.iceMode},
                {"candidate_path", h.candidatePath},
                {"resolved_ice_servers", h.resolvedIceServers},
                {"peer_count", h.peerCount},
                {"hq_peer_count", h.hqPeerCount},
                {"lq_peer_count", h.lqPeerCount},
                {"active_video_peers", h.activeVideoPeers},
                {"active_audio_peers", h.activeAudioPeers},
                {"codec", h.codec},
                {"encoder", h.encoder},
                {"requested_encoder", h.requestedEncoder},
                {"encoder_category", h.encoderCategory},
                {"encoder_fallback_reason", h.encoderFallbackReason},
                {"zero_copy_active", h.zeroCopyActive},
                {"video_bitrate_kbps", h.videoBitrateKbps},
                {"audio_bitrate_kbps", h.audioBitrateKbps},
                {"frame_rate", h.frameRate},
                {"dropped_frame_rate", h.droppedFrameRate},
                {"width", h.width},
                {"height", h.height},
                {"video_frames_captured", h.videoFramesCaptured},
                {"video_frames_sent", h.videoFramesSent},
                {"video_frames_dropped", h.videoFramesDropped},
                {"video_frames_dropped_expired_slot", h.videoFramesDroppedExpiredSlot},
                {"has_rtt", h.roundTripTimeMs.has_value()},
                {"rtt_ms", h.roundTripTimeMs.value_or(0)},
                {"video_encode_failures", h.videoEncodeFailures},
                {"video_encode_timeouts", h.videoEncodeTimeouts},
                {"video_encode_hard_failures", h.videoEncodeHardFailures},
                {"video_send_failures", h.videoSendFailures},
                {"alpha_packets_sent", h.alphaPacketsSent},
                {"alpha_encode_failures", h.alphaEncodeFailures},
                {"alpha_encode_timeouts", h.alphaEncodeTimeouts},
                {"alpha_frames_queued", h.alphaFramesQueued},
                {"alpha_frames_dropped", h.alphaFramesDropped},
                {"alpha_send_failures", h.alphaSendFailures},
                {"audio_send_failures", h.audioSendFailures},
                {"send_pacing_enabled", h.sendPacingEnabled},
                {"send_pacing_active", h.sendPacingActive},
                {"send_pacing_kbps", h.sendPacingKbps},
                {"pacer_max_queue_ms", h.pacerMaxQueueMs},
                {"pacer_queued_bytes", h.pacerQueuedBytes},
                {"pacer_overflow_packets", h.pacerOverflowPackets},
                {"pacer_send_failures", h.pacerSendFailures},
                {"system_cpu_percent", h.systemCpuPercent},
                {"system_memory_percent", h.systemMemoryPercent},
                {"system_memory_used_bytes", h.systemMemoryUsedBytes},
                {"system_memory_total_bytes", h.systemMemoryTotalBytes},
                {"last_peer_disconnect_reason", h.lastPeerDisconnectReason},
            };
            object["source_health"] = {
                {"mode", videoSourceModeName(sh.mode)},
                {"source_id", sh.sourceId},
                {"has_frame", sh.hasFrame},
                {"bgra", sh.bgra},
                {"width", sh.width},
                {"height", sh.height},
                {"sampled_frames", sh.sampledFrames},
                {"resize_count", sh.resizeCount},
                {"transparent_ratio", sh.transparentRatio},
                {"translucent_ratio", sh.translucentRatio},
                {"opaque_ratio", sh.opaqueRatio},
                {"green_ratio", sh.greenRatio},
                {"color_content_ratio", sh.colorContentRatio},
                {"alpha_detected", sh.alphaDetected},
                {"green_background_likely", sh.greenBackgroundLikely},
                {"large_source", sh.largeSource},
                {"window_minimized", sh.windowMinimized},
            };
            object["output_status"] = {
                {"state", outputStateWireName(os.state)},
                {"message", os.message},
                {"reconnects", os.reconnects},
                {"video_packets", os.videoPackets},
                {"audio_packets", os.audioPackets},
                {"video_bytes", os.videoBytes},
                {"audio_bytes", os.audioBytes},
                {"queued_bytes", os.queuedBytes},
                {"process_id", os.processId},
                {"receiver_report_age_ms", os.receiverReportAgeMs},
                {"receiver_report_timeout_ms", os.receiverReportTimeoutMs},
                {"receiver_reports", os.receiverReports},
                {"ice_path", os.icePath},
                {"video_playout_ms", os.videoPlayoutMs},
                {"video_nack", os.videoNack},
                {"video_pli", os.videoPli},
                {"video_rtx", os.videoRtx},
                {"retransmitted", os.retransmitted},
                {"repair_misses", os.repairMisses},
            };
            object["live_info"] = {
                {"is_external_output", st.isExternalOutput},
                {"encoder_name", st.encoderName},
                {"requested_encoder_mode", st.requestedEncoderMode},
                {"encoder_category", st.encoderCategory},
                {"encoder_fallback_reason", st.encoderFallbackReason},
                {"codec_name", st.codecName},
                {"hardware_encoder", st.hardwareEncoder},
                {"share_link", st.shareLink},
            };
            object["audio_meters"] = {
                {"audio_rms", st.audioRms},
                {"audio_peak", st.audioPeak},
                {"primary_rms", st.primaryAudioRms},
                {"primary_peak", st.primaryAudioPeak},
                {"additional_rms", st.additionalAudioRms},
                {"additional_peak", st.additionalAudioPeak},
            };
            break;
        }
        case SenderEventKind::RuntimeEvent:
            object["event"] = "runtime_event";
            object["message"] = event.message;
            object["fatal"] = event.fatal;
            break;
        case SenderEventKind::Diagnostics:
            object["event"] = "diagnostics";
            object["json"] = event.diagnosticsJson;
            break;
    }
    return object.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::optional<SenderCommand> decodeSenderCommand(std::string_view line)
{
    const json object = parseLine(line);
    if (object.is_discarded() || !object.is_object()) {
        return std::nullopt;
    }

    const std::string cmd = stringField(object, "cmd");
    SenderCommand decoded;
    if (cmd == "start") {
        decoded.kind = SenderCommandKind::Start;
        SenderStartConfig &s = decoded.start;
        int slot = 0;
        if (object.contains("slot") && (!intFieldChecked(object, "slot", slot) || slot < 0)) {
            return std::nullopt;
        }
        s.slot = slot;
        s.logPath = stringField(object, "log_path");
        s.videoSourceMode = parseVideoSourceMode(stringField(object, "video_source_mode", "window"));
        s.selectedSourceId = stringField(object, "selected_source_id");
        s.cameraCaptureWidth = std::max(0, intField(object, "camera_capture_width", 0));
        s.cameraCaptureHeight = std::max(0, intField(object, "camera_capture_height", 0));
        s.cameraCaptureFps = std::max(0, intField(object, "camera_capture_fps", 0));

        if (const auto encIt = object.find("encoder"); encIt != object.end() && encIt->is_object()) {
            const json &e = *encIt;
            const int codecInt = intField(e, "codec", static_cast<int>(video::VideoCodec::H264));
            if (codecInt < static_cast<int>(video::VideoCodec::H264) ||
                codecInt > static_cast<int>(video::VideoCodec::AV1)) {
                return std::nullopt;
            }
            s.encoderConfig.codec = static_cast<video::VideoCodec>(codecInt);
            const int hwInt = intField(e, "preferred_hardware", static_cast<int>(video::HardwareEncoder::NVENC));
            if (hwInt < static_cast<int>(video::HardwareEncoder::None) ||
                hwInt > static_cast<int>(video::HardwareEncoder::AMF)) {
                return std::nullopt;
            }
            s.encoderConfig.preferredHardware = static_cast<video::HardwareEncoder>(hwInt);
            s.encoderConfig.explicitEncoderSelection = boolField(e, "explicit_encoder_selection", false);
            s.encoderConfig.forceFfmpegNvenc = boolField(e, "force_ffmpeg_nvenc", false);
            s.encoderConfig.preferInProcessMf = boolField(e, "prefer_in_process_mf", false);
            s.encoderConfig.ffmpegPath = stringField(e, "ffmpeg_path");
            s.encoderConfig.ffmpegOptions = stringField(e, "ffmpeg_options");
            s.encoderConfig.requireEveryFrameKeyframe = boolField(e, "require_every_frame_keyframe", false);
            s.encoderConfig.enableAlpha = boolField(e, "enable_alpha", false);
            const int bgInt = intField(e, "alpha_background_mode", 0);
            if (bgInt >= 0 && bgInt <= static_cast<int>(video::AlphaBackgroundMode::Opaque)) {
                s.encoderConfig.alphaBackgroundMode = static_cast<video::AlphaBackgroundMode>(bgInt);
            }
            s.encoderConfig.alphaBackgroundRed = static_cast<uint8_t>(std::clamp(intField(e, "alpha_background_r", 0), 0, 255));
            s.encoderConfig.alphaBackgroundGreen = static_cast<uint8_t>(std::clamp(intField(e, "alpha_background_g", 255), 0, 255));
            s.encoderConfig.alphaBackgroundBlue = static_cast<uint8_t>(std::clamp(intField(e, "alpha_background_b", 0), 0, 255));
            const int packInt = intField(e, "alpha_packing", 0);
            if (packInt >= 0 && packInt <= static_cast<int>(video::AlphaPacking::SideBySideHorizontal)) {
                s.encoderConfig.alphaPacking = static_cast<video::AlphaPacking>(packInt);
            }
            s.encoderConfig.prefersNv12Frames = boolField(e, "prefers_nv12_frames", false);
            s.encoderConfig.width = intField(e, "width", defaults::VideoWidth);
            s.encoderConfig.height = intField(e, "height", defaults::VideoHeight);
            s.encoderConfig.frameRate = intField(e, "frame_rate", defaults::VideoFps);
            s.encoderConfig.bitrate = intField(e, "bitrate", defaults::VideoBitrateKbps);
            s.encoderConfig.minBitrate = intField(e, "min_bitrate", defaults::VideoBitrateKbps / 2);
            s.encoderConfig.maxBitrate = intField(e, "max_bitrate", defaults::VideoBitrateKbps);
            s.encoderConfig.gopSize = intField(e, "gop_size", defaults::VideoFps);
            s.encoderConfig.bFrames = intField(e, "b_frames", 0);
            s.encoderConfig.lowLatency = boolField(e, "low_latency", true);
        }

        if (const auto optIt = object.find("start_options"); optIt != object.end() && optIt->is_object()) {
            const json &o = *optIt;
            if (const auto outIt = o.find("output"); outIt != o.end() && outIt->is_object()) {
                const json &out = *outIt;
                s.startOptions.output.protocol = parseOutputProtocolSafe(stringField(out, "protocol", "vdo"));
                s.startOptions.output.url = stringField(out, "url");
                s.startOptions.output.bearerToken = stringField(out, "bearer_token");
                s.startOptions.output.streamKey = stringField(out, "stream_key");
                s.startOptions.output.streamId = stringField(out, "stream_id");
                s.startOptions.output.passphrase = stringField(out, "passphrase");
                s.startOptions.output.latencyMs = intField(out, "latency_ms", 200);
                s.startOptions.output.aacBitrateKbps = intField(out, "aac_bitrate_kbps", defaults::AudioBitrateKbps);
            }
            s.startOptions.room = stringField(o, "room");
            s.startOptions.password = stringField(o, "password");
            s.startOptions.label = stringField(o, "label");
            s.startOptions.streamId = stringField(o, "stream_id");
            s.startOptions.server = stringField(o, "server", "wss://wss.vdo.ninja:443");
            s.startOptions.salt = stringField(o, "salt", "vdo.ninja");
            s.startOptions.maxViewers = intField(o, "max_viewers", 10);
            s.startOptions.roomModeLqEnabled = boolField(o, "room_mode_lq_enabled", true);
            s.startOptions.remoteControlEnabled = boolField(o, "remote_control_enabled", false);
            s.startOptions.remoteControlToken = stringField(o, "remote_control_token");
            s.startOptions.iceMode = parseIceMode(stringField(o, "ice_mode", "all"));
            s.startOptions.autoCodecFallback = boolField(o, "auto_codec_fallback", true);
        }

        s.audioSourceMode = parseAudioSourceMode(stringField(object, "audio_source_mode", "selected-window"));
        s.includeMicrophone = boolField(object, "include_microphone", false);
        s.microphoneDeviceId = stringField(object, "microphone_device_id");
        s.primaryAudioGain = static_cast<float>(doubleField(object, "primary_audio_gain", 1.0));
        s.microphoneAudioGain = static_cast<float>(doubleField(object, "microphone_audio_gain", 1.0));
        s.audioLimiterEnabled = boolField(object, "audio_limiter_enabled", true);
        s.primaryMuted = boolField(object, "primary_muted", false);
        s.microphoneMuted = boolField(object, "microphone_muted", false);
        s.audioBitrateKbps = intField(object, "audio_bitrate_kbps", defaults::AudioBitrateKbps);
        s.audioChannels = intField(object, "audio_channels", 2);
        s.pcmAudio = boolField(object, "pcm_audio", false);
        s.audioRed = boolField(object, "audio_red", true);
        s.sendPacingEnabled = boolField(object, "send_pacing_enabled", false);
        s.sendPacingMaxQueueMs = intField(object, "send_pacing_max_queue_ms", 50);
        s.packedAlphaShoulderClamp = boolField(object, "packed_alpha_shoulder_clamp", false);
        return decoded;
    }
    if (cmd == "stop") {
        decoded.kind = SenderCommandKind::Stop;
        return decoded;
    }
    if (cmd == "set_live_bitrate") {
        int kbps = 0;
        if (!intFieldChecked(object, "kbps", kbps) || kbps <= 0) {
            return std::nullopt;
        }
        decoded.kind = SenderCommandKind::SetLiveBitrate;
        decoded.liveBitrateKbps = kbps;
        return decoded;
    }
    if (cmd == "set_mutes") {
        decoded.kind = SenderCommandKind::SetMutes;
        decoded.primaryMuted = boolField(object, "primary_muted", false);
        decoded.microphoneMuted = boolField(object, "microphone_muted", false);
        return decoded;
    }
    if (cmd == "set_send_pacing") {
        int maxQueueMs = 50;
        if (object.contains("max_queue_ms") && !intFieldChecked(object, "max_queue_ms", maxQueueMs)) {
            return std::nullopt;
        }
        decoded.kind = SenderCommandKind::SetSendPacing;
        decoded.sendPacingEnabled = boolField(object, "enabled", false);
        decoded.sendPacingMaxQueueMs = maxQueueMs;
        return decoded;
    }
    if (cmd == "set_shoulder_clamp") {
        decoded.kind = SenderCommandKind::SetShoulderClamp;
        decoded.packedAlphaShoulderClamp = boolField(object, "enabled", false);
        return decoded;
    }
    if (cmd == "refresh_peer_transports") {
        decoded.kind = SenderCommandKind::RefreshPeerTransports;
        return decoded;
    }
    if (cmd == "get_diagnostics") {
        decoded.kind = SenderCommandKind::GetDiagnostics;
        return decoded;
    }
    return std::nullopt;
}

std::optional<SenderEvent> decodeSenderEvent(std::string_view line)
{
    const json object = parseLine(line);
    if (object.is_discarded() || !object.is_object()) {
        return std::nullopt;
    }

    const std::string kind = stringField(object, "event");
    SenderEvent decoded;
    if (kind == "state") {
        const std::string state = stringField(object, "state");
        if (state != "starting" && state != "live" && state != "stopped" && state != "failed") {
            return std::nullopt;
        }
        decoded.kind = SenderEventKind::State;
        decoded.state = state;
        decoded.detail = stringField(object, "detail");
        if (const auto infoIt = object.find("live_info"); infoIt != object.end() && infoIt->is_object()) {
            decoded.liveInfo = decodeLiveState(*infoIt);
        }
        return decoded;
    }
    if (kind == "stats") {
        decoded.kind = SenderEventKind::Stats;
        SenderWorkerStats &st = decoded.stats;
        if (const auto mIt = object.find("metrics"); mIt != object.end() && mIt->is_object()) {
            const json &m = *mIt;
            st.metrics.videoBitrateKbps = doubleField(m, "video_bitrate_kbps", 0.0);
            st.metrics.audioBitrateKbps = doubleField(m, "audio_bitrate_kbps", 0.0);
            st.metrics.frameRate = doubleField(m, "frame_rate", 0.0);
            st.metrics.droppedFrameRate = doubleField(m, "dropped_frame_rate", 0.0);
            st.metrics.width = intField(m, "width", 0);
            st.metrics.height = intField(m, "height", 0);
            st.metrics.codec = stringField(m, "codec");
            st.metrics.encoder = stringField(m, "encoder");
            st.metrics.peerCount = intField(m, "peer_count", 0);
            st.metrics.hqPeerCount = intField(m, "hq_peer_count", 0);
            st.metrics.lqPeerCount = intField(m, "lq_peer_count", 0);
            st.metrics.activeVideoPeers = intField(m, "active_video_peers", 0);
            st.metrics.activeAudioPeers = intField(m, "active_audio_peers", 0);
            st.metrics.videoFramesCaptured = unsignedField(m, "video_frames_captured", 0);
            st.metrics.videoFramesSent = unsignedField(m, "video_frames_sent", 0);
            st.metrics.videoFramesDropped = unsignedField(m, "video_frames_dropped", 0);
            st.metrics.videoFramesDroppedExpiredSlot = unsignedField(m, "video_frames_dropped_expired_slot", 0);
            if (boolField(m, "has_rtt", false)) {
                st.metrics.roundTripTimeMs = intField(m, "rtt_ms", 0);
            }
            st.metrics.audioPacketsSent = unsignedField(m, "audio_packets_sent", 0);
            st.metrics.audioBytesSent = unsignedField(m, "audio_bytes_sent", 0);
            st.metrics.videoEncodeFailures = unsignedField(m, "video_encode_failures", 0);
            st.metrics.videoEncodeTimeouts = unsignedField(m, "video_encode_timeouts", 0);
            st.metrics.videoEncodeHardFailures = unsignedField(m, "video_encode_hard_failures", 0);
            st.metrics.videoSendFailures = unsignedField(m, "video_send_failures", 0);
            st.metrics.alphaPacketsSent = unsignedField(m, "alpha_packets_sent", 0);
            st.metrics.alphaEncodeFailures = unsignedField(m, "alpha_encode_failures", 0);
            st.metrics.alphaEncodeTimeouts = unsignedField(m, "alpha_encode_timeouts", 0);
            st.metrics.alphaFramesQueued = unsignedField(m, "alpha_frames_queued", 0);
            st.metrics.alphaFramesDropped = unsignedField(m, "alpha_frames_dropped", 0);
            st.metrics.alphaSendFailures = unsignedField(m, "alpha_send_failures", 0);
            st.metrics.audioSendFailures = unsignedField(m, "audio_send_failures", 0);
            st.metrics.sendPacingEnabled = boolField(m, "send_pacing_enabled", false);
            st.metrics.sendPacingActive = boolField(m, "send_pacing_active", false);
            st.metrics.sendPacingKbps = intField(m, "send_pacing_kbps", 0);
            st.metrics.pacerMaxQueueMs = intField(m, "pacer_max_queue_ms", 0);
            st.metrics.pacerQueuedBytes = unsignedField(m, "pacer_queued_bytes", 0);
            st.metrics.pacerOverflowPackets = unsignedField(m, "pacer_overflow_packets", 0);
            st.metrics.pacerSendFailures = unsignedField(m, "pacer_send_failures", 0);
        }
        if (const auto hIt = object.find("health"); hIt != object.end() && hIt->is_object()) {
            const json &h = *hIt;
            st.health.iceMode = stringField(h, "ice_mode");
            st.health.candidatePath = stringField(h, "candidate_path");
            st.health.resolvedIceServers = intField(h, "resolved_ice_servers", 0);
            st.health.peerCount = intField(h, "peer_count", 0);
            st.health.hqPeerCount = intField(h, "hq_peer_count", 0);
            st.health.lqPeerCount = intField(h, "lq_peer_count", 0);
            st.health.activeVideoPeers = intField(h, "active_video_peers", 0);
            st.health.activeAudioPeers = intField(h, "active_audio_peers", 0);
            st.health.codec = stringField(h, "codec");
            st.health.encoder = stringField(h, "encoder");
            st.health.requestedEncoder = stringField(h, "requested_encoder");
            st.health.encoderCategory = stringField(h, "encoder_category");
            st.health.encoderFallbackReason = stringField(h, "encoder_fallback_reason");
            st.health.zeroCopyActive = boolField(h, "zero_copy_active", false);
            st.health.videoBitrateKbps = doubleField(h, "video_bitrate_kbps", 0.0);
            st.health.audioBitrateKbps = doubleField(h, "audio_bitrate_kbps", 0.0);
            st.health.frameRate = doubleField(h, "frame_rate", 0.0);
            st.health.droppedFrameRate = doubleField(h, "dropped_frame_rate", 0.0);
            st.health.width = intField(h, "width", 0);
            st.health.height = intField(h, "height", 0);
            st.health.videoFramesCaptured = unsignedField(h, "video_frames_captured", 0);
            st.health.videoFramesSent = unsignedField(h, "video_frames_sent", 0);
            st.health.videoFramesDropped = unsignedField(h, "video_frames_dropped", 0);
            st.health.videoFramesDroppedExpiredSlot = unsignedField(h, "video_frames_dropped_expired_slot", 0);
            if (boolField(h, "has_rtt", false)) {
                st.health.roundTripTimeMs = intField(h, "rtt_ms", 0);
            }
            st.health.videoEncodeFailures = unsignedField(h, "video_encode_failures", 0);
            st.health.videoEncodeTimeouts = unsignedField(h, "video_encode_timeouts", 0);
            st.health.videoEncodeHardFailures = unsignedField(h, "video_encode_hard_failures", 0);
            st.health.videoSendFailures = unsignedField(h, "video_send_failures", 0);
            st.health.alphaPacketsSent = unsignedField(h, "alpha_packets_sent", 0);
            st.health.alphaEncodeFailures = unsignedField(h, "alpha_encode_failures", 0);
            st.health.alphaEncodeTimeouts = unsignedField(h, "alpha_encode_timeouts", 0);
            st.health.alphaFramesQueued = unsignedField(h, "alpha_frames_queued", 0);
            st.health.alphaFramesDropped = unsignedField(h, "alpha_frames_dropped", 0);
            st.health.alphaSendFailures = unsignedField(h, "alpha_send_failures", 0);
            st.health.audioSendFailures = unsignedField(h, "audio_send_failures", 0);
            st.health.sendPacingEnabled = boolField(h, "send_pacing_enabled", false);
            st.health.sendPacingActive = boolField(h, "send_pacing_active", false);
            st.health.sendPacingKbps = intField(h, "send_pacing_kbps", 0);
            st.health.pacerMaxQueueMs = intField(h, "pacer_max_queue_ms", 0);
            st.health.pacerQueuedBytes = unsignedField(h, "pacer_queued_bytes", 0);
            st.health.pacerOverflowPackets = unsignedField(h, "pacer_overflow_packets", 0);
            st.health.pacerSendFailures = unsignedField(h, "pacer_send_failures", 0);
            st.health.systemCpuPercent = doubleField(h, "system_cpu_percent", -1.0);
            st.health.systemMemoryPercent = doubleField(h, "system_memory_percent", -1.0);
            st.health.systemMemoryUsedBytes = unsignedField(h, "system_memory_used_bytes", 0);
            st.health.systemMemoryTotalBytes = unsignedField(h, "system_memory_total_bytes", 0);
            st.health.lastPeerDisconnectReason = stringField(h, "last_peer_disconnect_reason");
        }
        if (const auto shIt = object.find("source_health"); shIt != object.end() && shIt->is_object()) {
            const json &sh = *shIt;
            st.sourceHealth.mode = parseVideoSourceMode(stringField(sh, "mode", "window"));
            st.sourceHealth.sourceId = stringField(sh, "source_id");
            st.sourceHealth.hasFrame = boolField(sh, "has_frame", false);
            st.sourceHealth.bgra = boolField(sh, "bgra", false);
            st.sourceHealth.width = intField(sh, "width", 0);
            st.sourceHealth.height = intField(sh, "height", 0);
            st.sourceHealth.sampledFrames = unsignedField(sh, "sampled_frames", 0);
            st.sourceHealth.resizeCount = unsignedField(sh, "resize_count", 0);
            st.sourceHealth.transparentRatio = doubleField(sh, "transparent_ratio", 0.0);
            st.sourceHealth.translucentRatio = doubleField(sh, "translucent_ratio", 0.0);
            st.sourceHealth.opaqueRatio = doubleField(sh, "opaque_ratio", 0.0);
            st.sourceHealth.greenRatio = doubleField(sh, "green_ratio", 0.0);
            st.sourceHealth.colorContentRatio = doubleField(sh, "color_content_ratio", 0.0);
            st.sourceHealth.alphaDetected = boolField(sh, "alpha_detected", false);
            st.sourceHealth.greenBackgroundLikely = boolField(sh, "green_background_likely", false);
            st.sourceHealth.largeSource = boolField(sh, "large_source", false);
            st.sourceHealth.windowMinimized = boolField(sh, "window_minimized", false);
        }
        if (const auto osIt = object.find("output_status"); osIt != object.end() && osIt->is_object()) {
            const json &os = *osIt;
            st.outputStatus.state = parseOutputState(stringField(os, "state", "stopped"));
            st.outputStatus.message = stringField(os, "message");
            st.outputStatus.reconnects = unsignedField(os, "reconnects", 0);
            st.outputStatus.videoPackets = unsignedField(os, "video_packets", 0);
            st.outputStatus.audioPackets = unsignedField(os, "audio_packets", 0);
            st.outputStatus.videoBytes = unsignedField(os, "video_bytes", 0);
            st.outputStatus.audioBytes = unsignedField(os, "audio_bytes", 0);
            st.outputStatus.queuedBytes = unsignedField(os, "queued_bytes", 0);
            st.outputStatus.processId = int64Field(os, "process_id", 0);
            st.outputStatus.receiverReportAgeMs = int64Field(os, "receiver_report_age_ms", -1);
            st.outputStatus.receiverReportTimeoutMs = int64Field(os, "receiver_report_timeout_ms", 0);
            st.outputStatus.receiverReports = unsignedField(os, "receiver_reports", 0);
            st.outputStatus.icePath = stringField(os, "ice_path");
            st.outputStatus.videoPlayoutMs = intField(os, "video_playout_ms", 0);
            st.outputStatus.videoNack = boolField(os, "video_nack", false);
            st.outputStatus.videoPli = boolField(os, "video_pli", false);
            st.outputStatus.videoRtx = boolField(os, "video_rtx", false);
            st.outputStatus.retransmitted = unsignedField(os, "retransmitted", 0);
            st.outputStatus.repairMisses = unsignedField(os, "repair_misses", 0);
        }
        if (const auto infoIt = object.find("live_info"); infoIt != object.end() && infoIt->is_object()) {
            const auto info = decodeLiveState(*infoIt);
            st.isExternalOutput = info.isExternalOutput;
            st.encoderName = info.encoderName;
            st.requestedEncoderMode = info.requestedEncoderMode;
            st.encoderCategory = info.encoderCategory;
            st.encoderFallbackReason = info.encoderFallbackReason;
            st.codecName = info.codecName;
            st.hardwareEncoder = info.hardwareEncoder;
            st.shareLink = info.shareLink;
        }
        if (const auto amIt = object.find("audio_meters"); amIt != object.end() && amIt->is_object()) {
            const json &am = *amIt;
            st.audioRms = static_cast<float>(doubleField(am, "audio_rms", 0.0));
            st.audioPeak = static_cast<float>(doubleField(am, "audio_peak", 0.0));
            st.primaryAudioRms = static_cast<float>(doubleField(am, "primary_rms", 0.0));
            st.primaryAudioPeak = static_cast<float>(doubleField(am, "primary_peak", 0.0));
            st.additionalAudioRms = static_cast<float>(doubleField(am, "additional_rms", 0.0));
            st.additionalAudioPeak = static_cast<float>(doubleField(am, "additional_peak", 0.0));
        }
        return decoded;
    }
    if (kind == "runtime_event") {
        decoded.kind = SenderEventKind::RuntimeEvent;
        decoded.message = stringField(object, "message");
        decoded.fatal = boolField(object, "fatal", false);
        return decoded;
    }
    if (kind == "diagnostics") {
        decoded.kind = SenderEventKind::Diagnostics;
        decoded.diagnosticsJson = stringField(object, "json");
        return decoded;
    }
    return std::nullopt;
}

}  // namespace versus::sender

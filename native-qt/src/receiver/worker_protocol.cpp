#include "versus/receiver/worker_protocol.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <limits>

namespace versus::receiver {
namespace {
// The buffer ceiling the worker clamps to; a request above it is a protocol violation, not a request.
constexpr int kMaxBufferMs = 250;
}  // namespace


namespace {

using json = nlohmann::json;

// A line the peer truncated or garbled must be dropped, not guessed at, so every decode below
// starts from a discarded result and returns nullopt instead of throwing.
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

int intField(const json &object, const char *key, int fallback)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) {
        return fallback;
    }
    // get<int>() on a 64-bit value truncates silently, so a peer sending 2^32+1 would read back as 1.
    // A value that does not fit is not a smaller value: it is a protocol violation, and the caller's
    // fallback is the honest answer.
    if (it->is_number_unsigned()) {
        const auto wide = it->get<std::uint64_t>();
        if (wide > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
            return fallback;
        }
        return static_cast<int>(wide);
    }
    const auto wide = it->get<std::int64_t>();
    if (wide < static_cast<std::int64_t>(std::numeric_limits<int>::min()) ||
        wide > static_cast<std::int64_t>(std::numeric_limits<int>::max())) {
        return fallback;
    }
    return static_cast<int>(wide);
}

// Distinguishes "absent" from "present but invalid": a caller that gets false for a key that exists is
// looking at a protocol violation, not at a missing field. intField() cannot tell those apart, and a
// truncated 2^32+1 that reads back as 0 would look exactly like a deliberate zero.
bool intFieldChecked(const json &object, const char *key, int &out)
{
    const auto it = object.find(key);
    if (it == object.end()) {
        return false;
    }
    if (!it->is_number_integer()) {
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

// The four unpack controls travel on Start and on set_unpack, and both must accept exactly the same
// values: an absent key keeps the conforming packed-sbs-v1 default, a present-but-out-of-range value is
// a protocol violation rather than a request to clamp. The split band is the card control's own
// (0.40-0.60, matching ReceiveSettings); the protocol layer keeps its own constants because it is the
// lower layer and must not include the settings header.
bool readUnpackFields(const json &object, WorkerCommand &out)
{
    const double split = doubleField(object, "split", 0.5);
    if (split < 0.40 || split > 0.60) {
        return false;
    }
    const double gain = doubleField(object, "gain", 1.0);
    if (gain < 0.0 || gain > 4.0) {
        return false;
    }
    const double lift = doubleField(object, "lift", 0.0);
    if (lift < -1.0 || lift > 1.0) {
        return false;
    }
    out.splitFraction = split;
    out.limitedRange = boolField(object, "limited_range", true);
    out.alphaGain = gain;
    out.alphaLift = lift;
    return true;
}

void writeUnpackFields(json &object, const WorkerCommand &command)
{
    object["split"] = command.splitFraction;
    object["limited_range"] = command.limitedRange;
    object["gain"] = command.alphaGain;
    object["lift"] = command.alphaLift;
}

}  // namespace

std::string encodeWorkerCommand(const WorkerCommand &command)
{
    json object;
    switch (command.kind) {
        case WorkerCommandKind::Start:
            object["cmd"] = "start";
            object["card"] = command.card;
            object["stream"] = command.streamId;
            object["room"] = command.room;
            object["password"] = command.password;
            object["password_disabled"] = command.passwordDisabled;
            object["salt"] = command.salt;
            object["sender"] = command.senderName;
            object["device"] = command.audioDeviceId;
            object["volume"] = command.volume;
            object["mute"] = command.mute;
            object["ms"] = command.bufferMs;
            if (!command.wss.empty()) {
                object["wss"] = command.wss;
            }
            if (!command.logPath.empty()) {
                object["log_path"] = command.logPath;
            }
            // Always sent: the values are the card's, not the worker's guess, and a worker that falls
            // back to defaults because a field was omitted would silently unpack at the defaults even
            // after the operator moved a control.
            writeUnpackFields(object, command);
            // The card's explicit layout declaration for a publisher that packs SBS without the
            // packed-sbs-v1 announcement (0.2.82). Always sent, so the worker's config is the card's.
            object["sender_packs_sbs"] = command.senderPacksSbs;
            if (!command.allowedVideoCodecs.empty()) {
                object["allowed_video_codecs"] = command.allowedVideoCodecs;
            }
            break;
        case WorkerCommandKind::Stop:
            object["cmd"] = "stop";
            break;
        case WorkerCommandKind::SetAudio:
            object["cmd"] = "set_audio";
            object["device"] = command.audioDeviceId;
            object["volume"] = command.volume;
            object["mute"] = command.mute;
            break;
        case WorkerCommandKind::SetBuffer:
            object["cmd"] = "set_buffer";
            object["ms"] = command.bufferMs;
            break;
        case WorkerCommandKind::SetUnpack:
            object["cmd"] = "set_unpack";
            writeUnpackFields(object, command);
            break;
    }
    return object.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string encodeWorkerEvent(const WorkerEvent &event)
{
    json object;
    switch (event.kind) {
        case WorkerEventKind::State:
            object["event"] = "state";
            object["state"] = event.state;
            object["detail"] = event.detail;
            break;
        case WorkerEventKind::Stats:
            object["event"] = "stats";
            object["fps"] = event.stats.fps;
            object["bitrate_kbps"] = event.stats.bitrateKbps;
            object["frames_decoded"] = event.stats.framesDecoded;
            object["frames_dropped"] = event.stats.framesDropped;
            object["audio_level_rms"] = event.stats.audioLevelRms;
            object["buffer_ms"] = event.stats.bufferMs;
            object["codec"] = event.stats.codec;
            object["decoder_backend"] = event.stats.decoderBackend;
            object["coded_width"] = event.stats.codedWidth;
            object["coded_height"] = event.stats.codedHeight;
            object["display_width"] = event.stats.displayWidth;
            object["display_height"] = event.stats.displayHeight;
            // Measured metrics are emitted only when they exist: an absent key is "not measured",
            // distinct from a real zero.
            if (event.stats.decodeMs.has_value()) {
                object["decode_ms"] = *event.stats.decodeMs;
            }
            if (event.stats.avOffsetMs.has_value()) {
                object["av_offset_ms"] = *event.stats.avOffsetMs;
            }
            if (event.stats.rttMs.has_value()) {
                object["rtt_ms"] = *event.stats.rttMs;
            }
            object["viewer_reconnects"] = event.stats.viewerReconnectAttempts;
            break;
        case WorkerEventKind::Error:
            object["event"] = "error";
            object["detail"] = event.detail;
            break;
    }
    // replace, not strict: a non-ASCII label arrives from a Windows ANSI argv, and a strict dump
    // of invalid UTF-8 throws - inside startProcess that is a crash, not a degraded label.
    return object.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::optional<WorkerCommand> decodeWorkerCommand(std::string_view line)
{
    const json object = parseLine(line);
    if (object.is_discarded() || !object.is_object()) {
        return std::nullopt;
    }

    const std::string command = stringField(object, "cmd");
    WorkerCommand decoded;
    if (command == "start") {
        // Room-only playback is out of scope for 0.3.0; a Start must name a stream id so the
        // protocol, CLI, and worker all agree on the same contract.
        if (stringField(object, "stream").empty()) {
            return std::nullopt;
        }
        decoded.kind = WorkerCommandKind::Start;
        int card = 0;
        if (object.contains("card") && (!intFieldChecked(object, "card", card) || card < 0)) {
            return std::nullopt;
        }
        decoded.card = card;
        decoded.streamId = stringField(object, "stream");
        decoded.room = stringField(object, "room");
        decoded.password = stringField(object, "password");
        decoded.passwordDisabled = boolField(object, "password_disabled", false);
        decoded.salt = stringField(object, "salt", "vdo.ninja");
        decoded.senderName = stringField(object, "sender");
        decoded.audioDeviceId = stringField(object, "device");
        int volume = 100;
        if (object.contains("volume")) {
            if (!intFieldChecked(object, "volume", volume) || volume < 0 || volume > 100) {
                return std::nullopt;
            }
        }
        decoded.volume = volume;
        decoded.mute = boolField(object, "mute", false);
        int bufferMs = 0;
        if (object.contains("ms")) {
            // Same 0-250 range as set_buffer: Start carries the buffer the worker stores and reports
            // in stats, so a value the decoder clamps would become a lie in diagnostics.
            if (!intFieldChecked(object, "ms", bufferMs) || bufferMs < 0 || bufferMs > kMaxBufferMs) {
                return std::nullopt;
            }
        }
        decoded.bufferMs = bufferMs;
        decoded.wss = stringField(object, "wss");
        decoded.logPath = stringField(object, "log_path");
        // Optional on both Start and set_unpack: a sender from before these fields keeps today's
        // packed-sbs-v1 behaviour, and an out-of-range value is refused rather than clamped.
        if (!readUnpackFields(object, decoded)) {
            return std::nullopt;
        }
        // The layout declaration is Start-only: it decides the initial unpack, and a later
        // packed-sbs-v1 acknowledgement still overrides it from the announcement.
        decoded.senderPacksSbs = boolField(object, "sender_packs_sbs", false);
        if (object.contains("allowed_video_codecs")) {
            const auto &codecs = object.at("allowed_video_codecs");
            if (!codecs.is_array()) {
                return std::nullopt;
            }
            for (const auto &entry : codecs) {
                if (!entry.is_string()) {
                    return std::nullopt;
                }
                const std::string val = entry.get<std::string>();
                if (!val.empty()) {
                    decoded.allowedVideoCodecs.push_back(val);
                }
            }
        }
        return decoded;
    }
    if (command == "stop") {
        decoded.kind = WorkerCommandKind::Stop;
        return decoded;
    }
    if (command == "set_audio") {
        int volume = 100;
        if (object.contains("volume") && !intFieldChecked(object, "volume", volume)) {
            return std::nullopt;
        }
        if (volume < 0 || volume > 100) {
            return std::nullopt;
        }
        decoded.kind = WorkerCommandKind::SetAudio;
        decoded.audioDeviceId = stringField(object, "device");
        decoded.volume = volume;
        decoded.mute = boolField(object, "mute", false);
        return decoded;
    }
    if (command == "set_buffer") {
        // Milliseconds, and the worker clamps at 250; a value outside that - or one too large to be an
        // int at all - is a bad request, not a request to clamp.
        int bufferMs = 0;
        if (object.contains("ms") && !intFieldChecked(object, "ms", bufferMs)) {
            return std::nullopt;
        }
        if (bufferMs < 0 || bufferMs > kMaxBufferMs) {
            return std::nullopt;
        }
        decoded.kind = WorkerCommandKind::SetBuffer;
        decoded.bufferMs = bufferMs;
        return decoded;
    }
    if (command == "set_unpack") {
        // The live path: the same four fields, validated the same way, so a running worker
        // takes a new split/gain/lift without a restart.
        decoded.kind = WorkerCommandKind::SetUnpack;
        if (!readUnpackFields(object, decoded)) {
            return std::nullopt;
        }
        return decoded;
    }
    return std::nullopt;
}

std::optional<WorkerEvent> decodeWorkerEvent(std::string_view line)
{
    const json object = parseLine(line);
    if (object.is_discarded() || !object.is_object()) {
        return std::nullopt;
    }

    const std::string kind = stringField(object, "event");
    WorkerEvent decoded;
    if (kind == "state") {
        const std::string state = stringField(object, "state");
        if (state.empty()) {
            return std::nullopt;
        }
        // Only the states the supervisor models: an unknown word would paint a card into a state nothing
        // knows how to leave.
        if (state != "starting" && state != "live" && state != "reconnecting" &&
            state != "stopped" && state != "failed") {
            return std::nullopt;
        }
        decoded.kind = WorkerEventKind::State;
        decoded.state = state;
        decoded.detail = stringField(object, "detail");
        return decoded;
    }
    if (kind == "stats") {
        // A negative here means the worker is reporting an impossible measurement. Refusing the event
        // keeps nonsense out of the diagnostics instead of publishing "-3 fps" as a fact.
        const double fps = doubleField(object, "fps", 0.0);
        int bitrateKbps = 0;
        if (object.contains("bitrate_kbps") && !intFieldChecked(object, "bitrate_kbps", bitrateKbps)) {
            return std::nullopt;
        }
        const double audioLevelRms = doubleField(object, "audio_level_rms", 0.0);
        int bufferMs = 0;
        if (object.contains("buffer_ms") && !intFieldChecked(object, "buffer_ms", bufferMs)) {
            return std::nullopt;
        }
        if (fps < 0.0 || bitrateKbps < 0 || audioLevelRms < 0.0 || bufferMs < 0 || bufferMs > kMaxBufferMs) {
            return std::nullopt;
        }
        decoded.kind = WorkerEventKind::Stats;
        decoded.stats.fps = fps;
        decoded.stats.bitrateKbps = bitrateKbps;
        decoded.stats.framesDecoded = unsignedField(object, "frames_decoded", 0);
        decoded.stats.framesDropped = unsignedField(object, "frames_dropped", 0);
        decoded.stats.audioLevelRms = audioLevelRms;
        decoded.stats.bufferMs = bufferMs;
        decoded.stats.codec = stringField(object, "codec");
        decoded.stats.decoderBackend = stringField(object, "decoder_backend");
        // Geometry is plain int fields: a negative value is nonsense, so refuse it rather than pass a
        // negative width into the diagnostics.
        if (object.contains("coded_width") &&
            !intFieldChecked(object, "coded_width", decoded.stats.codedWidth)) {
            return std::nullopt;
        }
        if (object.contains("coded_height") &&
            !intFieldChecked(object, "coded_height", decoded.stats.codedHeight)) {
            return std::nullopt;
        }
        if (object.contains("display_width") &&
            !intFieldChecked(object, "display_width", decoded.stats.displayWidth)) {
            return std::nullopt;
        }
        if (object.contains("display_height") &&
            !intFieldChecked(object, "display_height", decoded.stats.displayHeight)) {
            return std::nullopt;
        }
        if (decoded.stats.codedWidth < 0 || decoded.stats.codedHeight < 0 ||
            decoded.stats.displayWidth < 0 || decoded.stats.displayHeight < 0) {
            return std::nullopt;
        }
        // Measured metrics: absent stays unmeasured, present must be a real number. A negative
        // decode duration is impossible; a negative A/V offset is legitimate (audio ahead of media).
        if (object.contains("decode_ms")) {
            const auto &value = object.at("decode_ms");
            if (!value.is_number()) {
                return std::nullopt;
            }
            const double measured = value.get<double>();
            if (!std::isfinite(measured) || measured < 0.0) {
                return std::nullopt;
            }
            decoded.stats.decodeMs = measured;
        }
        if (object.contains("av_offset_ms")) {
            const auto &value = object.at("av_offset_ms");
            if (!value.is_number()) {
                return std::nullopt;
            }
            const double measured = value.get<double>();
            if (!std::isfinite(measured)) {
                return std::nullopt;
            }
            decoded.stats.avOffsetMs = measured;
        }
        if (object.contains("rtt_ms")) {
            int rttMs = 0;
            if (!intFieldChecked(object, "rtt_ms", rttMs) || rttMs < 0) {
                return std::nullopt;
            }
            decoded.stats.rttMs = rttMs;
        }
        if (object.contains("viewer_reconnects")) {
            const auto &value = object.at("viewer_reconnects");
            if (!value.is_number_unsigned()) {
                return std::nullopt;
            }
            decoded.stats.viewerReconnectAttempts = value.get<std::uint64_t>();
        }
        return decoded;
    }
    if (kind == "error") {
        decoded.kind = WorkerEventKind::Error;
        decoded.detail = stringField(object, "detail");
        return decoded;
    }
    return std::nullopt;
}

}  // namespace versus::receiver

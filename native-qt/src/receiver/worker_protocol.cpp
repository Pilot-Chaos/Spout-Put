#include "versus/receiver/worker_protocol.h"

#include <nlohmann/json.hpp>

namespace versus::receiver {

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
    return it->get<int>();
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

}  // namespace

std::string encodeWorkerCommand(const WorkerCommand &command)
{
    json object;
    switch (command.kind) {
        case WorkerCommandKind::Start:
            object["cmd"] = "start";
            object["stream"] = command.streamId;
            object["room"] = command.room;
            object["password"] = command.password;
            object["password_disabled"] = command.passwordDisabled;
            object["salt"] = command.salt;
            object["sender"] = command.senderName;
            if (!command.wss.empty()) {
                object["wss"] = command.wss;
            }
            if (!command.logPath.empty()) {
                object["log_path"] = command.logPath;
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
    }
    return object.dump();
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
            break;
        case WorkerEventKind::Error:
            object["event"] = "error";
            object["detail"] = event.detail;
            break;
    }
    return object.dump();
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
        decoded.kind = WorkerCommandKind::Start;
        decoded.streamId = stringField(object, "stream");
        decoded.room = stringField(object, "room");
        decoded.password = stringField(object, "password");
        decoded.passwordDisabled = boolField(object, "password_disabled", false);
        decoded.salt = stringField(object, "salt", "vdo.ninja");
        decoded.senderName = stringField(object, "sender");
        decoded.wss = stringField(object, "wss");
        decoded.logPath = stringField(object, "log_path");
        return decoded;
    }
    if (command == "stop") {
        decoded.kind = WorkerCommandKind::Stop;
        return decoded;
    }
    if (command == "set_audio") {
        decoded.kind = WorkerCommandKind::SetAudio;
        decoded.audioDeviceId = stringField(object, "device");
        decoded.volume = intField(object, "volume", 100);
        decoded.mute = boolField(object, "mute", false);
        return decoded;
    }
    if (command == "set_buffer") {
        decoded.kind = WorkerCommandKind::SetBuffer;
        decoded.bufferMs = intField(object, "ms", 0);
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
        decoded.kind = WorkerEventKind::State;
        decoded.state = state;
        decoded.detail = stringField(object, "detail");
        return decoded;
    }
    if (kind == "stats") {
        decoded.kind = WorkerEventKind::Stats;
        decoded.stats.fps = doubleField(object, "fps", 0.0);
        decoded.stats.bitrateKbps = intField(object, "bitrate_kbps", 0);
        decoded.stats.framesDecoded = unsignedField(object, "frames_decoded", 0);
        decoded.stats.framesDropped = unsignedField(object, "frames_dropped", 0);
        decoded.stats.audioLevelRms = doubleField(object, "audio_level_rms", 0.0);
        decoded.stats.bufferMs = intField(object, "buffer_ms", 0);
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

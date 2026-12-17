#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// Worker protocol for the receiver process: JSON lines over the child's stdin and stdout.
//
// The parent (ReceiverSupervisor) writes commands, the worker answers with events. The codec is
// Qt-free because the worker executable is Qt-free and this header is compiled into both sides.
// One JSON object per line, no pretty printing: the supervisor reads the child's stdout line by
// line, so a stray newline inside an object would split one message into two malformed halves.

namespace versus::receiver {

enum class WorkerCommandKind {
    Start,
    Stop,
    SetAudio,
    SetBuffer,
};

struct WorkerCommand {
    WorkerCommandKind kind = WorkerCommandKind::Stop;

    // Start: the stream to join, the room credentials used to derive the salted ids, and the
    // Spout sender name the worker must register on its first frame.
    std::string streamId;
    std::string room;
    std::string password;
    // A link can say its password is disabled; the worker must then send the plain stream id and
    // share the room id without hashing, which it cannot infer from an empty password.
    bool passwordDisabled = false;
    std::string salt = "vdo.ninja";
    std::string senderName;
    // The handshake host, so a loopback or self-hosted server can use ws:// instead of wss://.
    std::string wss;
    // The card log this worker owns and rotates; the parent only names it so a bundle can find it.
    std::string logPath;

    // SetAudio: the render endpoint, its gain in percent, and whether the card is muted. Mute is
    // applied in-child as gain, because an OS or session mute silences Streamlabs' capture too.
    std::string audioDeviceId;
    int volume = 100;
    bool mute = false;

    // SetBuffer: the effective jitter buffer in milliseconds.
    int bufferMs = 0;
};

struct WorkerStats {
    double fps = 0.0;
    int bitrateKbps = 0;
    std::uint64_t framesDecoded = 0;
    std::uint64_t framesDropped = 0;
    double audioLevelRms = 0.0;
    int bufferMs = 0;
};

enum class WorkerEventKind {
    State,
    Stats,
    Error,
};

struct WorkerEvent {
    WorkerEventKind kind = WorkerEventKind::State;

    // State: one of "starting", "live", "stopped", "failed"; detail carries the failure reason the
    // card shows, for example "salt/password mismatch".
    std::string state;
    std::string detail;

    WorkerStats stats;
};

// One line, no trailing newline. The caller writes the newline.
std::string encodeWorkerCommand(const WorkerCommand &command);
std::string encodeWorkerEvent(const WorkerEvent &event);

// Returns nullopt for anything that is not a single well-formed message of a known kind, so a
// malformed or unknown line is ignored rather than guessed at.
std::optional<WorkerCommand> decodeWorkerCommand(std::string_view line);
std::optional<WorkerEvent> decodeWorkerEvent(std::string_view line);

}  // namespace versus::receiver

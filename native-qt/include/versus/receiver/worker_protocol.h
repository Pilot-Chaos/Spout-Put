#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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
    // A live unpack-control change: same four fields as Start, no restart.
    SetUnpack,
};

struct WorkerCommand {
    WorkerCommandKind kind = WorkerCommandKind::Stop;

    // Start: the card index (0..N-1) so each worker registers its own audio window class.
    int card = 0;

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

    // Start: the unpack shader controls, optional on the wire so a supervisor from before this
    // field set keeps producing today's picture. Defaults are the conforming packed-sbs-v1
    // values: split at the centre, BT.601 limited range, unit gain, no lift.
    double splitFraction = 0.5;
    bool limitedRange = true;
    double alphaGain = 1.0;
    double alphaLift = 0.0;

    // Start: the card's explicit layout declaration. The shipped 0.2.82 publisher packs SBS (2W x H)
    // but never sends the packed-sbs-v1 announcement, so an unannounced packed stream has no signal
    // at all; this flag is the operator saying so. Absent decodes false, which keeps today's opaque
    // behaviour for a supervisor that does not send it.
    bool senderPacksSbs = false;

    // Start: optional hardware-decode allowlist (e.g. {"H264", "H265", "AV1"}). Empty keeps live
    // hardware decoder probing in the worker.
    std::vector<std::string> allowedVideoCodecs;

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
    // What the decoder was built for, and the geometry the worker actually has. Empty/zero until the
    // video path has opened and decoded a frame; diagnostics should show "unknown", not a guess.
    std::string codec;
    std::string decoderBackend;
    int codedWidth = 0;
    int codedHeight = 0;
    int displayWidth = 0;
    int displayHeight = 0;
    // Actual time spent inside the decoder's decode()/take() calls for the most recently processed
    // access unit, in milliseconds. Empty until a unit has been decoded; a diagnostics reader must
    // see "not measured", never a fabricated zero.
    std::optional<double> decodeMs;
    // The audio renderer's current A/V offset in milliseconds: media position minus the endpoint's
    // played position plus stream latency. Positive means audio is behind the stream (late), negative
    // means ahead. Empty when no renderer clock has measured an offset (no audio path, or an endpoint
    // without IAudioClock).
    std::optional<double> avOffsetMs;
    // Measured SCTP/ICE round-trip time in milliseconds. Empty until measured.
    std::optional<int> rttMs;
    // Cumulative in-process viewer-session reconnect attempts since this worker process started. The
    // supervisor adds worker-process restarts and this count into the diagnostics "reconnects" total.
    std::uint64_t viewerReconnectAttempts = 0;
};

enum class WorkerEventKind {
    State,
    Stats,
    Error,
};

struct WorkerEvent {
    WorkerEventKind kind = WorkerEventKind::State;

    // State: one of "starting", "live", "reconnecting", "stopped", "failed"; detail carries the
    // failure reason the card shows, for example "salt/password mismatch", or the reconnect attempt.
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

// Test double for spout-put-receiver.exe.
//
// Speaks the worker JSON-lines protocol over stdin/stdout so the supervisor tests can drive a real
// child process. Modes:
//   --mode=live              announce starting, live and stats, then serve commands
//   --mode=crash             announce starting and exit(3) immediately
//   --mode=crash-after-live  announce starting, live, then exit(3)
//   --mode=error-alive       announce live, then an error event, then stay alive ignoring stop
//   --mode=failed-exit       announce live, then state "failed", then exit(0)
//   --mode=ignore-stop       announce live and never act on a stop command
//   --mode=stderr-flood      write two pipe buffers of stderr, then behave like live
//   --mode=stderr-overlong   write 128 KiB of stderr with no newline, then a complete line
//   --mode=stdout-flood      write 1 MiB with no newline, then a newline, then behave like live
//
// The worker echoes the audio and buffer values it applied in each stats event, so the supervisor
// tests can prove a command reached the child without inspecting the child's internals.
//
// Qt-free on purpose: the production worker is Qt-free, so the protocol codec must be too.

#include <chrono>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <thread>

#include "versus/receiver/worker_protocol.h"

namespace {

using versus::receiver::WorkerCommandKind;
using versus::receiver::WorkerEvent;
using versus::receiver::WorkerEventKind;
using versus::receiver::decodeWorkerCommand;
using versus::receiver::encodeWorkerEvent;

constexpr int kCrashExitCode = 3;
constexpr std::size_t kStderrFloodBytes = 128 * 1024;
constexpr std::size_t kStderrOverlongBytes = 128 * 1024;
// Past the supervisor's 64 KiB stderr cap, delivered as one complete line.
constexpr std::size_t kStderrHugeLineBytes = 96 * 1024;
constexpr std::size_t kStdoutFloodBytes = 1024 * 1024;

void writeEvent(const WorkerEvent &event)
{
    std::cout << encodeWorkerEvent(event) << '\n' << std::flush;
}

void announce(const std::string &state, const std::string &detail = {})
{
    WorkerEvent event;
    event.kind = WorkerEventKind::State;
    event.state = state;
    event.detail = detail;
    writeEvent(event);
}

void announceError(const std::string &detail)
{
    WorkerEvent event;
    event.kind = WorkerEventKind::Error;
    event.detail = detail;
    writeEvent(event);
}

int volume = 100;
int bufferMs = 0;
// Set by --frames-dropped; the stats event reports it so diagnostics can be proved end to end.
int gFramesDropped = 0;
// Measured metrics are opt-in so the default fake worker reports "not measured" and the supervisor
// tests can prove both the measured and the unmeasured paths.
std::optional<double> gDecodeMs;
std::optional<double> gAvOffsetMs;
std::uint64_t gViewerReconnects = 0;

// Echoes the settings this worker currently applies; the supervisor tests read them back.
void announceStats()
{
    WorkerEvent event;
    event.kind = WorkerEventKind::Stats;
    event.stats.fps = 30.0;
    event.stats.bitrateKbps = 4000;
    event.stats.framesDecoded = 42;
    // --frames-dropped lets a test read late_drops back out of the diagnostics; the default keeps
    // every existing slot on a lossless worker.
    event.stats.framesDropped = static_cast<std::uint64_t>(gFramesDropped);
    event.stats.audioLevelRms = static_cast<double>(volume) / 100.0;
    event.stats.bufferMs = bufferMs;
    // The decoder facts a live worker reports; fixed here so the supervisor's diagnostics can be
    // proved to carry them end to end.
    event.stats.codec = "H.264";
    event.stats.decoderBackend = "Media Foundation";
    event.stats.codedWidth = 1920;
    event.stats.codedHeight = 1088;
    event.stats.displayWidth = 1920;
    event.stats.displayHeight = 1080;
    event.stats.decodeMs = gDecodeMs;
    event.stats.avOffsetMs = gAvOffsetMs;
    event.stats.viewerReconnectAttempts = gViewerReconnects;
    writeEvent(event);
}

void floodStderr()
{
    std::string line(200, 'e');
    std::size_t written = 0;
    while (written < kStderrFloodBytes) {
        std::cerr << line << '\n';
        written += line.size() + 1;
    }
    std::cerr << std::flush;
}

void floodStdout()
{
    const std::string blob(kStdoutFloodBytes, 'x');
    std::cout << blob << '\n' << std::flush;
}

// Keeps the process alive without ever exiting: used to prove the supervisor kills when it must.
[[noreturn]] void stayAliveForever()
{
    std::string line;
    while (std::getline(std::cin, line)) {
        // Deliberately ignores stop: the supervisor has to enforce it.
    }
    // stdin closed: keep the process up anyway.
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

}  // namespace

int main(int argc, char *argv[])
{
    std::string mode = "live";
    std::string crashMarkerPath;
    bool echoCommands = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strncmp(argv[i], "--mode=", 7) == 0) {
            mode = argv[i] + 7;
        }
        if (std::strcmp(argv[i], "--echo-commands") == 0) {
            echoCommands = true;
        }
        if (std::strncmp(argv[i], "--marker=", 9) == 0) {
            crashMarkerPath = argv[i] + 9;
        }
        if (std::strncmp(argv[i], "--frames-dropped=", 17) == 0) {
            gFramesDropped = std::atoi(argv[i] + 17);
        }
        if (std::strncmp(argv[i], "--decode-ms=", 12) == 0) {
            gDecodeMs = std::strtod(argv[i] + 12, nullptr);
        }
        if (std::strncmp(argv[i], "--av-offset-ms=", 15) == 0) {
            gAvOffsetMs = std::strtod(argv[i] + 15, nullptr);
        }
        if (std::strncmp(argv[i], "--viewer-reconnects=", 20) == 0) {
            gViewerReconnects = std::strtoull(argv[i] + 20, nullptr, 10);
        }
    }

    if (mode == "crash") {
        announce("starting");
        return kCrashExitCode;
    }

    announce("starting");

    if (mode == "stderr-flood") {
        floodStderr();
    }

    if (mode == "stderr-split") {
        // One line, delivered in two chunks across a pause, so the supervisor must carry the
        // partial line rather than emitting "partial-" and "rest" as two.
        std::cerr << "partial-";
        std::cerr.flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::cerr << "rest\n";
        std::cerr.flush();
    }

    if (mode == "stderr-huge-line") {
        // The whole flood and its terminating newline land in one write, so the supervisor sees a
        // complete - and enormous - line in a single read. The cap has to cover that case too, not
        // only a delimiter-free run.
        std::string huge(kStderrHugeLineBytes, 'h');
        huge += '\n';
        std::cerr << huge;
        std::cerr.flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        std::cerr << "after-huge\n";
        std::cerr.flush();
    }

    if (mode == "stderr-huge-with-tail") {
        // One write: an overlong complete line, then an ordinary line, then a partial line with no
        // delimiter. Only the overlong line may be dropped; the line after it has to survive intact
        // and the partial tail has to be kept for the rest of the read.
        std::string payload(kStderrHugeLineBytes, 'h');
        payload += "\nafter-huge\npartial";
        std::cerr << payload;
        std::cerr.flush();
    }

    if (mode == "stderr-huge-tail-after-line") {
        // The same shape with one ordinary line in front. That line disarms the supervisor's
        // pre-loop "no newline in sight" guard, so the overlong line and its tail reach the loop
        // together - the only arrangement where a stale newline index can swallow them.
        std::string payload = "start\n";
        payload += std::string(kStderrHugeLineBytes, 'h');
        payload += "\nafter-huge\npartial";
        std::cerr << payload;
        std::cerr.flush();
    }
    if (mode == "stderr-overlong") {
        // One delimiter-free run past the supervisor's buffer cap, then the delimiter that ends it
        // and a complete line: the supervisor must discard the run instead of gluing it onto the
        // next line, and must still deliver that line.
        const std::string blob(kStderrOverlongBytes, 'o');
        std::cerr << blob;
        std::cerr.flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::cerr << "\nafter-flood\n";
        std::cerr.flush();
    }

    bool live = false;
    std::string line;
    while (std::getline(std::cin, line)) {
        const auto command = decodeWorkerCommand(line);
        if (!command.has_value()) {
            continue;
        }
        if (echoCommands) {
            // A test-visible record of what actually reached the child, without changing the
            // protocol: one stderr line per command, forwarded as workerStderr.
            const char *name = command->kind == WorkerCommandKind::Start    ? "start"
                               : command->kind == WorkerCommandKind::Stop   ? "stop"
                               : command->kind == WorkerCommandKind::SetAudio ? "set_audio"
                                                                              : "set_buffer";
            std::cerr << "CMD:" << name << "\n";
            std::cerr.flush();
        }
        if (command->kind == WorkerCommandKind::Stop) {
            if (mode == "stop-then-live") {
                // Claims to be live again on the way out: the supervisor must not resurrect a card
                // that is already stopping.
                announce("live");
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                announce("stopped");
                return 0;
            }
            if (mode == "slow-stop") {
        // Stop arrives, but the worker keeps working for a while: the parent already has to kill
        // and reap it. This is the shape that used to trigger a restart on top of a live process.
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        announce("stopped");
        return 0;
    }
    if (mode == "ignore-stop") {
                continue;
            }
            if (mode == "error-after-stop") {
                // The card was stopped, then the worker reports an error on the way out. The stop
                // path owns the outcome, so this must not resurrect a failure.
                announceError("error after stop");
            }
            announce("stopped");
            return 0;
        }
        if (command->kind == WorkerCommandKind::SetBuffer && mode == "crash-on-command" &&
            (command->bufferMs == 999 || command->bufferMs == 250)) {
            // A worker that dies when asked to change its buffer, so a test can trigger the restart
            // path after the card is already Live. 250 is the protocol ceiling: the supervisor clamps
            // to it, so a caller asking for 999 arrives here as 250 and must still trip the crash -
            // otherwise the reap-path slot would depend on an out-of-range value being forwarded.
            return kCrashExitCode;
        }
        if (command->kind == WorkerCommandKind::Start && !live) {
            live = true;
            announce("live");
            announceStats();
            if (mode == "crash-after-live") {
                return kCrashExitCode;
            }
            if (mode == "crash-once") {
                // Dies on the first Start only. The marker file outlives the process, so the
                // restarted child knows this is its second run and stays live.
                if (crashMarkerPath.empty() || !std::filesystem::exists(crashMarkerPath)) {
                    if (!crashMarkerPath.empty()) {
                        std::ofstream marker(crashMarkerPath);
                        marker << "crashed\n";
                    }
                    return kCrashExitCode;
                }
            }
            if (mode == "error-alive") {
                announceError("salt/password mismatch");
                stayAliveForever();
            }
            if (mode == "failed-exit") {
                announce("failed", "decoder unavailable");
                return 0;
            }
            if (mode == "failed-then-live") {
                // A worker that reports failure and then contradicts itself on the same connection.
                // The card must stay Failed: the terminal state is not up for renegotiation.
                announce("failed", "decoder unavailable");
                announce("live");
                continue;
            }
            if (mode == "stdout-flood") {
                floodStdout();
                announce("live");
            }
            continue;
        }
        if (command->kind == WorkerCommandKind::SetAudio) {
            volume = command->volume;
            announceStats();
            continue;
        }
        if (command->kind == WorkerCommandKind::SetBuffer) {
            bufferMs = command->bufferMs;
            announceStats();
        }
    }

    announce("stopped");
    return 0;
}

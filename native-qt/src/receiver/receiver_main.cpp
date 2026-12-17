// spout-put-receiver: the per-stream worker process.
//
// Task 10a: the process speaks the JSON-lines protocol over stdin/stdout and drives a ReceiverWorker
// that owns the D3D11 device and the BGRA ring. Signalling, decode, the SBS unpack, the Spout sender
// and audio rendering are Tasks 10b/10c - until they land, a Start reaches the worker, the worker
// waits for a first frame from a source that does not exist yet, and names that timeout honestly
// instead of claiming Live.
//
// stdout carries protocol JSON and nothing else: the supervisor parses every line, so a stray printf
// would be read as a corrupt event. Diagnostics go to stderr.
//
// Qt-free on purpose: the worker links only the protocol library and D3D11, so it needs nothing on
// PATH and a crash here cannot take the sending pipeline with it.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

#include "versus/receiver/receiver_worker.h"
#include "versus/receiver/worker_protocol.h"

namespace {

using versus::receiver::ReceiverWorker;
using versus::receiver::WorkerCommand;
using versus::receiver::WorkerCommandKind;
using versus::receiver::WorkerConfig;
using versus::receiver::WorkerEvent;
using versus::receiver::WorkerEventKind;
using versus::receiver::WorkerState;
using versus::receiver::decodeWorkerCommand;
using versus::receiver::encodeWorkerEvent;

// stdout is shared by the command loop and the pump thread; every event goes through here.
std::mutex g_stdoutMutex;

void writeEvent(const WorkerEvent &event)
{
    std::lock_guard<std::mutex> lock(g_stdoutMutex);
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

std::int64_t monotonicMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

int main(int argc, char **argv)
{
    bool testTone = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--test-tone") {
            testTone = true;
        }
    }

    ReceiverWorker worker;
    std::string error;
    if (!worker.initialize(&error)) {
        // A worker without a device cannot publish anything; say why and exit, so the supervisor
        // reports "decoder init failed" rather than a card that waits forever.
        announce("failed", "worker device: " + error);
        return 1;
    }

    std::atomic<bool> running{true};
    std::mutex workerMutex;

    // The pump runs the worker's tick without blocking the command loop: a Stop must be honoured even
    // while the first-frame timeout is counting down.
    std::thread pump([&worker, &workerMutex, &running]() {
        std::int64_t nextStatsAt = monotonicMs() + 1000;
        while (running.load(std::memory_order_relaxed)) {
            std::string detail;
            versus::receiver::WorkerState state = WorkerState::Idle;
            versus::receiver::WorkerStats stats;
            {
                std::lock_guard<std::mutex> lock(workerMutex);
                worker.pump(monotonicMs());
                state = worker.state();
                detail = worker.stateDetail();
                stats = worker.stats();
            }
            if (state == WorkerState::Live || state == WorkerState::Failed) {
                // The state is reported by the command loop when it changes; stats once a second.
            }
            const std::int64_t now = monotonicMs();
            if (now >= nextStatsAt) {
                nextStatsAt = now + 1000;
                WorkerEvent event;
                event.kind = WorkerEventKind::Stats;
                event.stats = stats;
                writeEvent(event);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });

    announce("starting", testTone ? "worker up (test tone requested)" : "worker up");

    std::string line;
    while (std::getline(std::cin, line)) {
        const auto command = decodeWorkerCommand(line);
        if (!command.has_value()) {
            std::cerr << "worker: ignoring an unparsable command line\n";
            continue;
        }
        switch (command->kind) {
            case WorkerCommandKind::Start: {
                WorkerConfig config;
                config.streamId = command->streamId;
                config.senderName = command->senderName;
                config.audioDeviceId = command->audioDeviceId;
                config.volume = command->volume;
                config.mute = command->mute;
                config.bufferMs = command->bufferMs;
                config.testTone = testTone;
                bool started = false;
                {
                    std::lock_guard<std::mutex> lock(workerMutex);
                    started = worker.start(config, &error);
                }
                if (!started) {
                    announce("failed", "worker start: " + error);
                    break;
                }
                // The pump reports Live or the named timeout; nothing is claimed here.
                break;
            }
            case WorkerCommandKind::Stop: {
                {
                    std::lock_guard<std::mutex> lock(workerMutex);
                    worker.stop();
                }
                announce("stopped");
                running.store(false, std::memory_order_relaxed);
                if (pump.joinable()) {
                    pump.join();
                }
                return 0;
            }
            case WorkerCommandKind::SetAudio: {
                std::lock_guard<std::mutex> lock(workerMutex);
                worker.setAudio(command->audioDeviceId, command->volume, command->mute);
                break;
            }
            case WorkerCommandKind::SetBuffer: {
                std::lock_guard<std::mutex> lock(workerMutex);
                worker.setBuffer(command->bufferMs);
                break;
            }
        }
    }

    running.store(false, std::memory_order_relaxed);
    if (pump.joinable()) {
        pump.join();
    }
    announce("stopped");
    return 0;
}

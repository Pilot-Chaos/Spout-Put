// spout-put-receiver: the per-stream worker process.
//
// The process speaks the JSON-lines protocol over stdin/stdout and drives one ReceiverWorker: the
// D3D11 device, the viewer session, the decode pipeline, the SBS unpack, the Spout sender and the
// audio renderer all live behind that object. This file is the process boundary - it owns logging,
// the command loop, the pump thread and the state announcements - and nothing else.
//
// stdout carries protocol JSON and NOTHING else: the supervisor parses every line, so one spdlog line
// on the default (stdout) sink would be read as a corrupt event. Everything that logs goes to the
// card's rotating file through makeReceiverLogger(); stderr is reserved for the one diagnostic a
// human reads on a console (an unparsable command).
//
// Qt-free on purpose: the worker links only the protocol and receiver libraries, so it needs nothing
// on PATH and a crash here cannot take the sending pipeline with it.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <timeapi.h>
#endif

#include <spdlog/sinks/null_sink.h>
#include <spdlog/spdlog.h>

#include "versus/receiver/receiver_log.h"
#include "versus/receiver/receiver_worker.h"
#include "versus/receiver/stop_sequence.h"
#include "versus/receiver/viewer_session.h"
#include "versus/receiver/worker_protocol.h"

namespace {

using versus::receiver::ReceiverWorker;
using versus::receiver::ViewerSignalingPort;
using versus::receiver::WorkerCommand;
using versus::receiver::WorkerCommandKind;
using versus::receiver::WorkerConfig;
using versus::receiver::WorkerEvent;
using versus::receiver::WorkerEventKind;
using versus::receiver::decodeWorkerCommand;
using versus::receiver::encodeWorkerEvent;
using versus::receiver::makeReceiverLogger;
using versus::receiver::makeVdoSignalingPort;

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

// One logger per card, named after the log file so a bundle can tell the cards apart. Installed as
// spdlog's default BEFORE anything can log, because the default logger writes to stdout and one line
// there corrupts the protocol stream.
void installLogger(const std::string &logPath)
{
    const std::string name = [&logPath]() {
        const std::size_t slash = logPath.find_last_of("/\\");
        const std::string base = slash == std::string::npos ? logPath : logPath.substr(slash + 1);
        const std::size_t dot = base.find_last_of('.');
        return dot == std::string::npos ? base : base.substr(0, dot);
    }();
    // makeReceiverLogger never returns null: a file it cannot open gives a sink-less logger that
    // discards its lines, and the reason comes back in openError so it can still be said on stderr
    // once. Installing a null logger here is what crashed the worker in t196 (logger::log_ with
    // this == nullptr, called from the signalling thread), so there is no null path left to guard.
    std::string openError;
    auto logger = makeReceiverLogger(logPath, name, &openError);
    if (!openError.empty()) {
        std::cerr << "worker: cannot open log " << logPath << ": " << openError << '\n';
    }
    spdlog::set_default_logger(std::move(logger));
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

    // Before Start provides a per-card log path, install a sink-less logger so stdout stays pure
    // JSON without concurrent workers racing on a shared rotating startup file.
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("worker-startup"));

    ReceiverWorker worker;
    std::string error;
    if (!worker.initialize(&error)) {
        // A worker without a device cannot publish anything; say why and exit, so the supervisor
        // reports "worker device: ..." rather than a card that waits forever.
        announce("failed", "worker device: " + error);
        return 1;
    }

    std::atomic<bool> running{true};
    std::mutex workerMutex;
    // The last state announced, so the pump reports transitions and not a line per tick.
    std::string lastAnnouncedState = "starting";
    std::string lastAnnouncedDetail;
    // One Start per worker process: the supervisor spawns a fresh process for every activation, so a
    // second Start is a caller error and would re-enter a session that already exists (review 01#7).
    bool startAccepted = false;

    // Declared here, started by Start - see the note there. A thread that logs must not exist while the
    // default logger is being swapped: spdlog's set_default_logger() replaces the registry's
    // shared_ptr in place, so a concurrent default_logger() read can see the moved-from pointer and
    // hand a null logger to log_(), which is a hard access violation inside the logger, not our code
    // (t196's crash dump: spdlog::logger::log_ with this == nullptr).
    std::thread pump;
    auto startPump = [&]() {
#ifdef _WIN32
        struct ScopedTimerResolution {
            bool active = false;
            ScopedTimerResolution() { active = (timeBeginPeriod(1) == TIMERR_NOERROR); }
            ~ScopedTimerResolution()
            {
                if (active) {
                    timeEndPeriod(1);
                }
            }
        } timerResolution;
#endif
        std::int64_t nextStatsAt = monotonicMs() + 1000;
        while (running.load(std::memory_order_relaxed)) {
            const std::int64_t tickNow = monotonicMs();
            const bool needStats = (tickNow >= nextStatsAt);
            // One snapshot per tick, all of it taken under the same lock the command loop uses, so the
            // announced state, its detail, the stats and the stats gate cannot disagree (review 03#12).
            versus::receiver::PumpTick<ReceiverWorker> firstTick = versus::receiver::pumpTick(
                worker, workerMutex, tickNow, lastAnnouncedState, &lastAnnouncedDetail, needStats);
            if (!firstTick.announce.empty()) {
                announce(firstTick.announce, firstTick.detail);
            }
            // Drain up to 3 additional queued frames per wake so ~15.6 ms Windows timer resolution
            // does not cap 60 fps streams.
            bool published = firstTick.published;
            for (int extra = 0; extra < 3 && published && running.load(std::memory_order_relaxed);
                 ++extra) {
                versus::receiver::PumpTick<ReceiverWorker> tick = versus::receiver::pumpTick(
                    worker, workerMutex, monotonicMs(), lastAnnouncedState, &lastAnnouncedDetail,
                    false);
                if (!tick.announce.empty()) {
                    announce(tick.announce, tick.detail);
                }
                published = tick.published;
            }

            // Stats describe a running stream. Before Start and after Failed they described zeros, which
            // read as "the card is fine and doing nothing" (review 03#12).
            if (needStats) {
                nextStatsAt = tickNow + 1000;
                if (firstTick.statsWorthReporting) {
                    WorkerEvent event;
                    event.kind = WorkerEventKind::Stats;
                    event.stats = firstTick.stats;
                    writeEvent(event);
                }
            }
            int waitMs = 10;
            {
                std::lock_guard<std::mutex> lock(workerMutex);
                waitMs = worker.recommendedPumpWaitMs(monotonicMs());
            }
            if (waitMs > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
            }
        }
    };

    // The pump logs through the worker, so it may only start once the card logger is installed and no
    // further swap can happen (see the declaration above).
    auto startPumpThread = [&]() {
        if (!pump.joinable()) {
            pump = std::thread(startPump);
        }
    };

    announce("starting", testTone ? "worker up (test tone requested)" : "worker up");

    // The four steps of the stop order, bound to this process's pump and worker, so the order itself
    // lives in stop_sequence.h where a test can pin it (review 03#2).
    struct StopTarget {
        std::atomic<bool> &running;
        std::thread &pump;
        ReceiverWorker &worker;
        std::mutex &mutex;

        void stopPump()
        {
            // Stop and join the pump thread first so no further frames race the clear hold.
            running.store(false, std::memory_order_relaxed);
            if (pump.joinable()) {
                pump.join();
            }
        }
        void stopWorker()
        {
            std::lock_guard<std::mutex> lock(mutex);
            worker.stop();
        }
        void closeVideoPath()
        {
            std::lock_guard<std::mutex> lock(mutex);
            worker.closeVideoPath();
        }
        void closeAudioPath()
        {
            std::lock_guard<std::mutex> lock(mutex);
            worker.closeAudioPath();
        }
    };

    auto stopWorker = [&]() {
        // worker.stop() BEFORE closeVideoPath(), so SpoutVideoSink::clear() publishes the 1-second
        // transparent clear frame while the Spout sender is still open.
        StopTarget target{running, pump, worker, workerMutex};
        versus::receiver::stopWorkerProcess(target);
    };

    std::string line;
    while (std::getline(std::cin, line)) {
        const auto command = decodeWorkerCommand(line);
        if (!command.has_value()) {
            std::cerr << "worker: ignoring an unparsable command line\n";
            continue;
        }
        switch (command->kind) {
            case WorkerCommandKind::Start: {
                // One Start per worker process (review 01#7): a second one would swap the card logger
                // and re-enter worker.start()/openVideoPath() on a session that already exists.
                // Neither the supervisor nor a hand-driven stdin sends one - the supervisor spawns a
                // fresh process for every activation - so it is a caller error, refused by name.
                if (startAccepted) {
                    announce("failed", "start: this worker already received a Start (one Start per "
                                       "worker process; use set_audio/set_buffer/set_unpack to change it)");
                    break;
                }
                // All thirteen fields the protocol carries: a dropped room/password/salt joins the
                // wrong id, and a dropped logPath puts the log somewhere nobody looks.
                if (command->logPath.empty()) {
                    announce("failed", "start: the supervisor named no card log path");
                    break;
                }
                startAccepted = true;
                // No pump thread is running yet, so swapping the default logger cannot race it; the
                // log path is this instance's own, never a shared startup file.
                installLogger(command->logPath);

                WorkerConfig config;
                config.card = command->card;
                config.streamId = command->streamId;
                config.room = command->room;
                config.password = command->password;
                config.passwordDisabled = command->passwordDisabled;
                config.salt = command->salt;
                config.wss = command->wss;
                config.senderName = command->senderName;
                config.audioDeviceId = command->audioDeviceId;
                config.volume = command->volume;
                config.mute = command->mute;
                config.bufferMs = command->bufferMs;
                config.splitFraction = command->splitFraction;
                config.limitedRange = command->limitedRange;
                config.alphaGain = command->alphaGain;
                config.alphaLift = command->alphaLift;
                // The card's explicit declaration, not a guess: a 0.2.82 publisher packs SBS without
                // the packed-sbs-v1 announcement, and an unannounced stream otherwise stays opaque.
                config.packedAlpha = command->senderPacksSbs;
                config.allowedVideoCodecs = command->allowedVideoCodecs;
                config.testTone = testTone;

                // decodeWorkerCommand already refuses a Start with no stream, so config.streamId
                // cannot be empty here.

                // The port stays with this process: the worker never links the app's signalling
                // library, which is what keeps this binary Qt-free.
                worker.setSignalingPort(makeVdoSignalingPort());

                bool started = false;
                {
                    std::lock_guard<std::mutex> lock(workerMutex);
                    started = worker.start(config, &error);
                }
                if (!started) {
                    announce("failed", "worker start: " + error);
                    break;
                }

                {
                    std::lock_guard<std::mutex> lock(workerMutex);
                    if (!worker.openVideoPath(config, &error)) {
                        announce("failed", "video path: " + error);
                        worker.stop();
                        break;
                    }
                    // Audio is opened after video: a render endpoint can be absent on a machine with
                    // no sound card, and the failure has to name the device, not the stream.
                    if (!worker.openAudioPath(config, &error)) {
                        announce("failed", "audio path: " + error);
                        worker.closeVideoPath();
                        worker.stop();
                        break;
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(workerMutex);
                    lastAnnouncedState = "starting";
                    lastAnnouncedDetail.clear();
                }
                // Only now: installLogger() above already swapped the default logger, and the session
                // this Start created is the first thing the pump can log about.
                startPumpThread();
                break;
            }
            case WorkerCommandKind::Stop: {
                stopWorker();
                announce("stopped");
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
            case WorkerCommandKind::SetUnpack: {
                // Live: no restart, no pipeline rebuild. The pump thread reads the new values on its
                // next frame, so a moved split/gain/lift shows up within one frame interval.
                std::lock_guard<std::mutex> lock(workerMutex);
                worker.setUnpackParams(command->splitFraction, command->limitedRange,
                                      command->alphaGain, command->alphaLift);
                break;
            }
        }
    }

    stopWorker();
    announce("stopped");
    return 0;
}

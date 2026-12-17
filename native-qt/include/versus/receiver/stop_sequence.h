#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

namespace versus::receiver {

// The worker process's (receiver_main.cpp) two main()-embedded sequencing rules, in one place so a
// unit test can pin them. main() itself cannot be reached from a test: it owns stdin, the command
// loop and the process boundary.

// The stop order, in the order review 03#2 requires: the pump thread stops first so no frame can
// race the clear hold, then the worker stops - ReceiverWorker::stop() publishes the 1 s transparent
// clear frame through the Spout sender and only then closes it - and only after that do the paths
// close. `worker` is the four-step adapter receiver_main.cpp builds around the real ReceiverWorker;
// a test passes a recording stub.
template <typename WorkerProcess>
void stopWorkerProcess(WorkerProcess &worker)
{
    worker.stopPump();
    worker.stopWorker();
    worker.closeVideoPath();
    worker.closeAudioPath();
}

// The pump's per-tick snapshot. `locked` is the mutex the caller uses to serialize the worker with
// the command loop (receiver_main.cpp's workerMutex); every worker accessor below is read while it is
// held, so the announcement, the detail it carries, the stats and the stats gate all describe the
// same tick (review 03#12). `announce` is empty when the state did not change; "stopped" is never the
// pump's word, because the stop path announces it.
template <typename Worker>
struct PumpTick {
    std::string name;
    std::string detail;
    decltype(std::declval<Worker &>().stats()) stats{};
    std::string announce;
    bool statsWorthReporting = false;
    bool published = false;
};

template <typename Worker, typename Mutex>
PumpTick<Worker> pumpTick(Worker &worker, Mutex &locked, std::int64_t nowMs,
                          std::string &lastAnnouncedState,
                          std::string *lastAnnouncedDetail = nullptr,
                          bool includeStats = true)
{
    std::lock_guard<Mutex> lock(locked);
    const bool published = worker.pump(nowMs);
    PumpTick<Worker> tick;
    tick.published = published;
    tick.name = worker.stateName();
    tick.detail = worker.stateDetail();
    if (includeStats) {
        tick.stats = worker.stats();
    }
    const bool detailChanged = lastAnnouncedDetail != nullptr && tick.name == "reconnecting" &&
                               tick.detail != *lastAnnouncedDetail;
    if ((tick.name != lastAnnouncedState || detailChanged) && tick.name != "stopped") {
        lastAnnouncedState = tick.name;
        if (lastAnnouncedDetail != nullptr) {
            *lastAnnouncedDetail = tick.detail;
        }
        tick.announce = tick.name;
    }
    // Stats describe a running stream. Before Start and after Failed they described zeros, which read
    // as "the card is fine and doing nothing" (review 03#12), so the gate is taken from the same
    // snapshot the announcement came from.
    tick.statsWorthReporting =
        tick.name == "starting" || tick.name == "live" || tick.name == "reconnecting";
    return tick;
}

}  // namespace versus::receiver

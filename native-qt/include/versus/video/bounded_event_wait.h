#pragma once

#include "versus/video/frame_waiter.h"

#include <algorithm>
#include <chrono>

namespace versus::video::detail {

// The Media Foundation event queue has no timeout: IMFMediaEventGenerator::GetEvent
// takes a flag word (mfobjects.h: MF_EVENT_FLAG_NO_WAIT == 0x1), not milliseconds, so
// any other value - 0, 50, 100 - blocks until an event arrives. A bounded wait is
// therefore a deadline this side owns: poll the queue with MF_EVENT_FLAG_NO_WAIT and
// stop at the deadline.
inline constexpr int kBoundedEventPollMs = 1;

// Runs `tryDrain` - a non-blocking pump that returns true once the event being waited
// for has been accounted for - until it reports that event or `budgetMs` elapses.
// Returns whether the event arrived. The deadline is checked before every sleep, so
// the call cannot outlast `budgetMs` by more than one poll slice, and a zero budget
// stays a single non-blocking drain (the pump's original behaviour).
template <typename TryDrain>
bool waitForBoundedEvent(TryDrain &&tryDrain, unsigned long budgetMs) {
    if (tryDrain()) {
        return true;
    }
    if (budgetMs == 0) {
        return false;
    }

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);
    FrameWaiter waiter;
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return false;
        }
        waiter.waitUntil((std::min)(
            deadline, now + std::chrono::milliseconds(kBoundedEventPollMs)));
        if (tryDrain()) {
            return true;
        }
    }
}

} // namespace versus::video::detail

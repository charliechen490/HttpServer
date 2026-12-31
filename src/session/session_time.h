#pragma once

#include "httpserver/session/session.h"

namespace httpserver::detail {

inline Session::Clock::time_point addSessionDuration(Session::Clock::time_point time,
                                                    std::chrono::milliseconds delay) noexcept {
    using Clock = Session::Clock;
    using Milliseconds = std::chrono::milliseconds;
    constexpr auto maxDelay = std::chrono::duration_cast<Milliseconds>(Clock::duration::max());
    constexpr auto minDelay = std::chrono::duration_cast<Milliseconds>(Clock::duration::min());

    // A delay that exceeds the native clock duration can still fit if it moves
    // a timestamp across the epoch. Apply representable chunks before converting.
    while (delay > maxDelay && time < Clock::time_point{}) {
        time += maxDelay;
        delay -= maxDelay;
    }
    while (delay < minDelay && time > Clock::time_point{}) {
        time += minDelay;
        delay -= minDelay;
    }
    if (delay > maxDelay) {
        return Clock::time_point::max();
    }
    if (delay < minDelay) {
        return Clock::time_point::min();
    }

    const auto step = std::chrono::duration_cast<Clock::duration>(delay);
    if (step > Clock::duration::zero() && time > Clock::time_point::max() - step) {
        return Clock::time_point::max();
    }
    if (step < Clock::duration::zero() && time < Clock::time_point::min() - step) {
        return Clock::time_point::min();
    }
    return time + step;
}

inline std::chrono::milliseconds sessionTimeRemaining(
    Session::Clock::time_point now, Session::Clock::time_point deadline) noexcept {
    using Milliseconds = std::chrono::milliseconds;
    // Subtract whole milliseconds first so a difference spanning the epoch
    // cannot overflow the native clock duration.
    const auto startMs = std::chrono::time_point_cast<Milliseconds>(now);
    const auto endMs = std::chrono::time_point_cast<Milliseconds>(deadline);
    const auto fraction = (deadline - endMs) - (now - startMs);
    return endMs - startMs + std::chrono::floor<Milliseconds>(fraction);
}

} // namespace httpserver::detail

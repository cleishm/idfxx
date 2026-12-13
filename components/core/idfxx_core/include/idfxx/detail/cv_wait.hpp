// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/// @cond INTERNAL

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace idfxx::detail {

// Waits on cv until pred() returns true or the deadline has passed, and returns the last value of
// pred(), as std::condition_variable::wait_until() with a predicate does. A deadline of
// time_point::max() waits without a limit.
//
// The condition variable of ESP-IDF converts each wait to milliseconds in a 32-bit long, which
// overflows for a wait of about 24 days. Each wait is therefore at most one day. After each wait,
// pred() and the deadline are checked again.
template<typename Pred>
[[nodiscard]] bool cv_wait_until(
    std::condition_variable& cv,
    std::unique_lock<std::mutex>& lock,
    std::chrono::steady_clock::time_point deadline,
    Pred pred
) {
    using clock = std::chrono::steady_clock;
    constexpr std::chrono::hours max_wait{24};
    while (!pred()) {
        const auto now = clock::now();
        if (now >= deadline) {
            return false;
        }
        cv.wait_until(lock, std::min(deadline, now + max_wait));
    }
    return true;
}

} // namespace idfxx::detail

/// @endcond

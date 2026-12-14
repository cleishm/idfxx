// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/// @cond INTERNAL

#include <idfxx/chrono>

#include <algorithm>
#include <chrono>
#include <limits>
#include <optional>

namespace idfxx::net::detail {

// The longest wait that one lwIP select() call takes. lwIP reads the timeout as milliseconds in a
// long.
inline constexpr std::chrono::milliseconds max_select_wait{std::numeric_limits<int>::max()};

// Gives the wait for a select() call, for a timeout from chrono::detail::timeout_milliseconds().
// A timeout of chrono::detail::max_timeout or longer gives std::nullopt, which means no limit. A
// zero or negative timeout gives 0, which polls. A longer timeout gives at most max_select_wait,
// and the caller waits again until the timeout has passed.
[[nodiscard]] constexpr std::optional<std::chrono::milliseconds>
select_wait(std::chrono::milliseconds timeout) noexcept {
    if (timeout >= idfxx::chrono::detail::max_timeout) {
        return std::nullopt;
    }
    return std::clamp(timeout, std::chrono::milliseconds::zero(), max_select_wait);
}

} // namespace idfxx::net::detail

/// @endcond

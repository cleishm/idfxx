// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/// @cond INTERNAL

// Internal-only header. Converts the linger timeout of the HTTP server configs to the value of the
// driver's linger field.

#include <idfxx/chrono>

#include <chrono>
#include <cstdint>

namespace idfxx::http::detail {

// Returns the linger field for a timeout that is not negative. lwIP holds the linger timeout as a
// signed 16-bit count of seconds. A longer timeout becomes negative there, and a negative timeout
// turns lingering off. As a result, a timeout longer than INT16_MAX seconds is shortened to
// INT16_MAX seconds.
constexpr int linger_field(std::chrono::seconds timeout) noexcept {
    return idfxx::chrono::detail::saturating_ceil<std::chrono::duration<int16_t>>(timeout).count();
}

} // namespace idfxx::http::detail

/// @endcond

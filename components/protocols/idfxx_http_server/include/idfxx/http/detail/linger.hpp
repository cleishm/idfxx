// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/// @cond INTERNAL

// Internal-only header. Converts the linger timeout of the HTTP server configs to the values of the
// driver's linger fields.

#include <idfxx/chrono>

#include <chrono>
#include <cstdint>
#include <optional>

namespace idfxx::http::detail {

struct linger_fields {
    bool enable;
    int timeout;
};

// Returns the linger fields for a timeout that is not negative. lwIP holds the linger timeout as a
// signed 16-bit count of seconds. A longer timeout becomes negative there, and a negative timeout
// turns lingering off. As a result, a timeout longer than INT16_MAX seconds is shortened to
// INT16_MAX seconds.
constexpr linger_fields make_linger_fields(std::optional<std::chrono::seconds> timeout) noexcept {
    using idfxx::chrono::detail::saturating_ceil;
    if (!timeout) {
        return {.enable = false, .timeout = 0};
    }
    return {
        .enable = true,
        .timeout = saturating_ceil<std::chrono::duration<int16_t>>(*timeout).count(),
    };
}

} // namespace idfxx::http::detail

/// @endcond

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/// @cond INTERNAL

// Internal-only header. Converts the keep-alive settings of the HTTP client and server configs to
// the values of the drivers' keep-alive fields.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>

namespace idfxx::http::detail {

// lwIP aborts a keep-alive connection when it has been idle for longer than
// idle + count * interval. It computes this time in milliseconds in a u32_t, so a longer time
// wraps. This is the longest time in whole seconds.
inline constexpr int64_t max_keep_alive_seconds = std::numeric_limits<uint32_t>::max() / 1000;

// The values that esp_http_client and esp_http_server use for a keep-alive field of 0. Both
// drivers use the same values in ESP-IDF 5.5 and 6.1.
inline constexpr int64_t driver_keep_alive_idle = 5;     // seconds
inline constexpr int64_t driver_keep_alive_interval = 5; // seconds
inline constexpr int64_t driver_keep_alive_count = 3;

// The keep-alive fields of esp_http_client_config_t and httpd_config_t. A field of 0 tells the
// driver to use its own value.
struct keep_alive_fields {
    int idle;     // seconds
    int interval; // seconds
    int count;
};

// Returns the driver's keep-alive fields for the settings of a config. A setting that is not set
// takes the driver's value. A set time must be at least 1 second and a set count at least 1.
//
// The function limits idle + count * interval to max_keep_alive_seconds. The idle time sets how
// often an idle but healthy connection is probed, because an answered probe restarts it. The count
// and the interval matter only after the peer stops answering. As a result, they are reduced
// instead of the idle time:
// - The idle time and the interval are each limited to max_keep_alive_seconds.
// - The idle time is limited so that one probe with an interval of 1 second fits. It is not
//   shortened further.
// - The count is reduced first, to the largest count that fits, but not below 1.
// - If one probe does not fit, the interval is shortened so that it fits.
//
// A field is 0 only if the setting is not set and the driver's value fits without a change.
// Otherwise the field holds the value, so that the driver does not replace a reduced value with
// its own.
[[nodiscard]] constexpr keep_alive_fields make_keep_alive_fields(
    std::optional<std::chrono::seconds> idle,
    std::optional<std::chrono::seconds> interval,
    std::optional<uint32_t> count
) noexcept {
    constexpr int64_t limit = max_keep_alive_seconds;
    int64_t i = idle ? std::clamp<int64_t>(idle->count(), 1, limit) : driver_keep_alive_idle;
    int64_t v =
        interval ? std::clamp<int64_t>(interval->count(), 1, limit) : driver_keep_alive_interval;
    int64_t c = count ? std::max<int64_t>(*count, 1) : driver_keep_alive_count;

    i = std::min(i, limit - 1);
    v = std::min(v, limit - i);
    c = std::min(c, (limit - i) / v);

    return {
        .idle = static_cast<int>(!idle && i == driver_keep_alive_idle ? 0 : i),
        .interval = static_cast<int>(!interval && v == driver_keep_alive_interval ? 0 : v),
        .count = static_cast<int>(!count && c == driver_keep_alive_count ? 0 : c),
    };
}

} // namespace idfxx::http::detail

/// @endcond

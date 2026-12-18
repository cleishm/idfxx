// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Compile-time tests for the keep-alive fields that the HTTP client and server pass to the drivers

#include "idfxx/http/detail/keepalive.hpp"

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>

namespace {

using idfxx::http::detail::keep_alive_fields;
using idfxx::http::detail::make_keep_alive_fields;
using idfxx::http::detail::max_keep_alive_seconds;
using std::chrono::seconds;

constexpr int limit = static_cast<int>(max_keep_alive_seconds);
constexpr uint32_t huge_count = std::numeric_limits<uint32_t>::max();

constexpr bool fields_equal(keep_alive_fields k, int idle, int interval, int count) {
    return k.idle == idle && k.interval == interval && k.count == count;
}

static_assert(max_keep_alive_seconds == 4294967);

// Settings that are not set pass 0, so that the driver uses its own values
static_assert(fields_equal(make_keep_alive_fields(std::nullopt, std::nullopt, std::nullopt), 0, 0, 0));

// Settings that fit pass through
static_assert(fields_equal(make_keep_alive_fields(seconds{10}, seconds{2}, 4), 10, 2, 4));

// The count is reduced first
static_assert(fields_equal(make_keep_alive_fields(seconds{1}, seconds{2}, huge_count), 1, 2, 2147483));
static_assert(fields_equal(make_keep_alive_fields(std::nullopt, std::nullopt, huge_count), 0, 0, 858992));

// The idle time is kept, except that one probe with an interval of 1 second must fit. If one probe
// does not fit, the interval is shortened.
static_assert(fields_equal(make_keep_alive_fields(seconds{10}, seconds{20}, 1), 10, 20, 1));
static_assert(fields_equal(make_keep_alive_fields(seconds::max(), seconds{75}, 9), limit - 1, 1, 1));
static_assert(fields_equal(make_keep_alive_fields(seconds{10}, seconds::max(), 5), 10, limit - 10, 1));
static_assert(fields_equal(make_keep_alive_fields(seconds::max(), seconds::max(), huge_count), limit - 1, 1, 1));
static_assert(fields_equal(make_keep_alive_fields(seconds::max(), seconds{limit - 1}, 1), limit - 1, 1, 1));

// A driver value that is reduced is passed, so that the driver does not replace it with its own.
// A driver value that is not changed passes 0.
static_assert(fields_equal(make_keep_alive_fields(seconds::max(), std::nullopt, std::nullopt), limit - 1, 1, 1));
static_assert(fields_equal(make_keep_alive_fields(std::nullopt, seconds::max(), std::nullopt), 0, limit - 5, 1));

} // namespace

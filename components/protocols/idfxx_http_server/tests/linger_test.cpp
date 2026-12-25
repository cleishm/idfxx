// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Compile-time tests for the linger fields that the HTTP servers pass to the driver

#include "idfxx/http/detail/linger.hpp"

#include <chrono>
#include <cstdint>
#include <optional>

namespace {

using idfxx::http::detail::make_linger_fields;
using std::chrono::seconds;

// Lingering is off without a timeout. A timeout of zero resets the connection.
static_assert(!make_linger_fields(std::nullopt).enable);
static_assert(make_linger_fields(seconds{0}).enable);
static_assert(make_linger_fields(seconds{30}).enable);

static_assert(make_linger_fields(seconds{0}).timeout == 0);
static_assert(make_linger_fields(seconds{30}).timeout == 30);
static_assert(make_linger_fields(seconds{INT16_MAX}).timeout == INT16_MAX);

// lwIP turns lingering off for a timeout that does not fit its signed 16-bit field
static_assert(make_linger_fields(seconds{INT16_MAX + 1}).timeout == INT16_MAX);
static_assert(make_linger_fields(std::chrono::hours{10}).timeout == INT16_MAX);
static_assert(make_linger_fields(seconds::max()).timeout == INT16_MAX);

} // namespace

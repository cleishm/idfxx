// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Compile-time tests for the linger field that the HTTP servers pass to the driver

#include "idfxx/http/detail/linger.hpp"

#include <chrono>
#include <cstdint>

namespace {

using idfxx::http::detail::linger_field;
using std::chrono::seconds;

static_assert(linger_field(seconds{0}) == 0);
static_assert(linger_field(seconds{30}) == 30);
static_assert(linger_field(seconds{INT16_MAX}) == INT16_MAX);

// lwIP turns lingering off for a timeout that does not fit its signed 16-bit field
static_assert(linger_field(seconds{INT16_MAX + 1}) == INT16_MAX);
static_assert(linger_field(std::chrono::hours{10}) == INT16_MAX);
static_assert(linger_field(seconds::max()) == INT16_MAX);

} // namespace

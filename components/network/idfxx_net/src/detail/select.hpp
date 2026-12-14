// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

// Internal helpers for waiting on a socket using lwip_select.

#include <idfxx/error>
#include <idfxx/flags>
#include <idfxx/net/error>

#include <chrono>

namespace idfxx::net::detail {

enum class wait_for : unsigned {
    read = 1u << 0,
    write = 1u << 1,
    except = 1u << 2,
};

} // namespace idfxx::net::detail

/// @cond INTERNAL
template<>
inline constexpr bool idfxx::enable_flags_operators<idfxx::net::detail::wait_for> = true;
/// @endcond

namespace idfxx::net::detail {

/// Wait for any of the given events on @p fd. Returns:
///   - {} when an event occurs
///   - errc::timed_out if the timeout expires
///   - some other error otherwise
///
/// A zero or negative timeout does not wait. A timeout of chrono::detail::max_timeout or longer,
/// which chrono::detail::timeout_milliseconds() gives for portMAX_DELAY - 1 ticks or longer, has
/// no limit.
[[nodiscard]] idfxx::result<void>
wait(int fd, idfxx::flags<wait_for> what, std::chrono::milliseconds timeout) noexcept;

} // namespace idfxx::net::detail

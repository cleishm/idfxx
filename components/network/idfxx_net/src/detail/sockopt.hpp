// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

// Internal-only header. Shared socket-option and errno-translation helpers used
// by the socket types and `listener` to avoid duplicating the same setsockopt +
// errno-translate code.

#include "sdkconfig.h"

#include <idfxx/net/error>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

namespace idfxx::net::detail {

[[nodiscard]] result<void> set_non_blocking(int fd, bool on) noexcept;
[[nodiscard]] result<void> set_int_option(int fd, int level, int name, int value) noexcept;
[[nodiscard]] result<int> get_int_option(int fd, int level, int name) noexcept;
#ifdef CONFIG_LWIP_IPV6
[[nodiscard]] result<void> set_ipv6_only(int fd, bool on) noexcept;
#endif
[[nodiscard]] result<void> set_bind_to_device(int fd, std::string_view ifname) noexcept;
// Sets SO_RCVTIMEO or SO_SNDTIMEO. lwIP reads the timeout as milliseconds in a long, so a timeout
// outside the range of int is clamped to that range. lwIP rejects a negative timeout.
[[nodiscard]] result<void> set_timeout(int fd, int optname, std::chrono::milliseconds t) noexcept;

// Keep-alive settings. lwIP aborts a keep-alive connection when it has been idle for longer than
// idle + count * interval. It computes this time in milliseconds in a u32_t, so a longer time
// wraps. The functions below limit the time to UINT32_MAX / 1000 seconds. A negative time is set
// as 0. A count is also limited to INT_MAX, because TCP_KEEPCNT takes an int.

// Sets the TCP_KEEPIDLE, TCP_KEEPINTVL and TCP_KEEPCNT values that are given. A value that is not
// given keeps the socket's current value. The function keeps the idle time and reduces the count
// first, then the interval. This can also reduce a value that is not given. The values that become
// shorter are set first, so that the combination fits after each setsockopt.
[[nodiscard]] result<void> set_keep_alive(
    int fd,
    std::optional<std::chrono::seconds> idle,
    std::optional<std::chrono::seconds> interval,
    std::optional<uint32_t> count
) noexcept;

// Sets TCP_KEEPIDLE, shortened so that it fits with the socket's current interval and count.
[[nodiscard]] result<void> set_keep_idle(int fd, std::chrono::seconds idle) noexcept;

// Sets TCP_KEEPINTVL, shortened so that it fits with the socket's current idle time and count.
[[nodiscard]] result<void> set_keep_interval(int fd, std::chrono::seconds interval) noexcept;

// Sets TCP_KEEPCNT, reduced so that it fits with the socket's current idle time and interval. A
// count of 1 or more is not reduced below 1.
[[nodiscard]] result<void> set_keep_count(int fd, uint32_t count) noexcept;

// Translates the errno from a failed recv / send / accept on @p fd. lwIP reports
// an expired SO_RCVTIMEO / SO_SNDTIMEO as EWOULDBLOCK. This errno is the same as
// the one for a non-blocking socket that cannot complete the call immediately.
// On a blocking descriptor, EWOULDBLOCK can only mean the timeout, so it maps to
// `errc::timed_out`. Everything else (including EWOULDBLOCK on a non-blocking
// descriptor, or a descriptor whose flags cannot be read) uses
// `errno_to_error_code`.
//
// Pass the errno captured immediately after the failing call: this function
// itself calls lwip_fcntl, which overwrites errno.
[[nodiscard]] std::error_code io_error_code(int fd, int errno_value) noexcept;

} // namespace idfxx::net::detail

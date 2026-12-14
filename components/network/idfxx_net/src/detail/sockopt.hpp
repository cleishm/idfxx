// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

// Internal-only header. Shared socket-option and errno-translation helpers used
// by the socket types and `listener` to avoid duplicating the same setsockopt +
// errno-translate code.

#include "sdkconfig.h"

#include <idfxx/net/error>

#include <chrono>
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

// Sets TCP_KEEPIDLE or TCP_KEEPINTVL. lwIP stores the time as milliseconds in a u32_t, so a time
// longer than UINT32_MAX milliseconds is clamped to that time.
[[nodiscard]] result<void> set_keepalive_time(int fd, int optname, std::chrono::seconds t) noexcept;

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

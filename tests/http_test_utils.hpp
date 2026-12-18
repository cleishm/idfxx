// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Shared test utilities for HTTP server and HTTPS server tests.

#pragma once

#include "idfxx/http/client"
#include "unity.h"

#include <array>
#include <cstdint>
#include <esp_event.h>
#include <limits>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>

namespace idfxx::http::test {

/// Ensures the default event loop exists (idempotent).
inline void ensure_event_loop() {
    static bool created = false;
    if (!created) {
        esp_event_loop_create_default();
        created = true;
    }
}

/// Read the entire response body via the streaming API.
inline std::string read_response_body(client& c) {
    auto r1 = c.try_open();
    TEST_ASSERT_TRUE(r1.has_value());
    auto r2 = c.try_fetch_headers();
    TEST_ASSERT_TRUE(r2.has_value());
    std::string body;
    std::array<char, 256> buf;
    while (true) {
        auto n = c.try_read(buf);
        TEST_ASSERT_TRUE(n.has_value());
        if (*n == 0) break;
        body.append(buf.data(), *n);
    }
    auto r3 = c.try_close();
    TEST_ASSERT_TRUE(r3.has_value());
    return body;
}

/// The longest keep-alive idle time plus count times interval, in seconds. lwIP computes this time
/// as milliseconds in 32 bits.
inline constexpr int max_keep_alive_seconds =
    static_cast<int>(std::numeric_limits<uint32_t>::max() / 1000);

/// Reads an int TCP option of a socket. Returns -1 if the option cannot be read.
inline int tcp_int_option(int fd, int optname) {
    int value = -1;
    socklen_t len = sizeof(value);
    if (getsockopt(fd, IPPROTO_TCP, optname, &value, &len) != 0) {
        return -1;
    }
    return value;
}

/// The keep-alive values of a socket: the idle time and the interval in seconds, and the count.
struct keep_alive_values {
    int idle = -1;
    int interval = -1;
    int count = -1;
};

/// Reads the keep-alive values of a socket.
inline keep_alive_values read_keep_alive(int fd) {
    return {tcp_int_option(fd, TCP_KEEPIDLE), tcp_int_option(fd, TCP_KEEPINTVL), tcp_int_option(fd, TCP_KEEPCNT)};
}

/// Checks that keep-alive values were read, that the count is at least 1, and that idle + count *
/// interval fits lwIP's limit.
inline void assert_keep_alive_fits(const keep_alive_values& k) {
    TEST_ASSERT_TRUE(k.idle >= 0 && k.interval >= 0);
    TEST_ASSERT_TRUE(k.count >= 1);
    TEST_ASSERT_TRUE(k.idle + int64_t{k.count} * k.interval <= max_keep_alive_seconds);
}

/// Reads a socket timeout option (SO_RCVTIMEO or SO_SNDTIMEO) in milliseconds. Returns -1 if the
/// option cannot be read.
inline int socket_timeout_ms(int fd, int optname) {
    timeval tv{};
    socklen_t len = sizeof(tv);
    if (getsockopt(fd, SOL_SOCKET, optname, &tv, &len) != 0) {
        return -1;
    }
    return static_cast<int>(tv.tv_sec * 1000 + tv.tv_usec / 1000);
}

} // namespace idfxx::http::test

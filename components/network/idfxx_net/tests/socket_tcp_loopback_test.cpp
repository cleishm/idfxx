// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/chrono>
#include <idfxx/net/detail/select_wait.hpp>
#include <idfxx/net/listener>
#include <idfxx/net/stream_socket>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <array>
#include <chrono>
#include <climits>
#include <cstdint>
#include <limits>
#include <lwip/sockets.h>
#include <string_view>
#include <type_traits>
#include <unity.h>

using namespace idfxx::net;

static_assert(!std::is_copy_constructible_v<stream_socket>);
static_assert(!std::is_copy_assignable_v<stream_socket>);
static_assert(std::is_move_constructible_v<stream_socket>);
static_assert(std::is_move_assignable_v<stream_socket>);

static_assert(!std::is_copy_constructible_v<listener>);
static_assert(std::is_move_constructible_v<listener>);

// The backlog takes the same type as netconn::listener's
static_assert(std::is_same_v<decltype(listener::config::backlog), uint8_t>);
static_assert(std::is_same_v<decltype(listener::default_backlog), const uint8_t>);

// A socket wait has no limit only for the timeout that a timeout of portMAX_DELAY - 1 ticks or
// longer converts to. A shorter timeout that is longer than one select() call waits in slices.
namespace {
using idfxx::chrono::detail::max_timeout;
using idfxx::chrono::detail::timeout_milliseconds;
using idfxx::net::detail::max_select_wait;
using idfxx::net::detail::select_wait;
constexpr std::chrono::milliseconds int_max_ms{std::numeric_limits<int>::max()};
} // namespace
static_assert(max_select_wait == int_max_ms);
static_assert(select_wait(std::chrono::milliseconds{-5}) == std::chrono::milliseconds::zero());
static_assert(select_wait(std::chrono::milliseconds::zero()) == std::chrono::milliseconds::zero());
static_assert(select_wait(std::chrono::milliseconds{1500}) == std::chrono::milliseconds{1500});
static_assert(select_wait(int_max_ms - std::chrono::milliseconds{1}) == int_max_ms - std::chrono::milliseconds{1});
static_assert(select_wait(int_max_ms) == int_max_ms);
static_assert(select_wait(int_max_ms + std::chrono::milliseconds{1}) == int_max_ms);
static_assert(select_wait(max_timeout - std::chrono::milliseconds{1}) == int_max_ms);
static_assert(!select_wait(max_timeout));
static_assert(!select_wait(std::chrono::milliseconds::max()));
static_assert(select_wait(timeout_milliseconds(idfxx::chrono::tick_clock::duration{portMAX_DELAY - 2})) == int_max_ms);
static_assert(!select_wait(timeout_milliseconds(idfxx::chrono::tick_clock::duration{portMAX_DELAY - 1})));

TEST_CASE("tcp loopback: bind, accept, send, recv, close", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();
    TEST_ASSERT_NOT_EQUAL(0, local.port());

    auto client = stream_socket::connect_to(local);
    TEST_ASSERT_TRUE(client.has_value());

    auto server_side = srv->try_accept();
    TEST_ASSERT_TRUE(server_side.has_value());

    constexpr std::string_view payload = "hello";
    auto sent = client->try_send(payload);
    TEST_ASSERT_TRUE(sent.has_value());
    TEST_ASSERT_EQUAL_size_t(payload.size(), *sent);

    std::array<std::byte, 16> buf{};
    auto received = server_side->try_recv(buf);
    TEST_ASSERT_TRUE(received.has_value());
    TEST_ASSERT_EQUAL_size_t(payload.size(), received->size());
    TEST_ASSERT_EQUAL_PTR(buf.data(), received->data());
    TEST_ASSERT_EQUAL_MEMORY(payload.data(), received->data(), payload.size());

    auto sd = client->try_shutdown(direction::send);
    TEST_ASSERT_TRUE(sd.has_value());

    auto eof = server_side->try_recv(buf);
    TEST_ASSERT_TRUE(eof.has_value());
    TEST_ASSERT_TRUE(eof->empty());
}

TEST_CASE("tcp loopback: connect_for to unbound port returns connection_refused", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();
    srv.value().close();

    auto cli = stream_socket::make(address_family::ipv4);
    TEST_ASSERT_TRUE(cli.has_value());
    auto r = cli->try_connect_for(local, std::chrono::seconds(2));
    TEST_ASSERT_FALSE(r.has_value());
    // lwIP responds with RST when no listener is bound, which SO_ERROR reports
    // as ECONNRESET rather than ECONNREFUSED. Accept either, plus
    // io_error as a fallback for unmapped errno values.
    TEST_ASSERT_TRUE(r.error() == idfxx::net::errc::connection_refused ||
                     r.error() == idfxx::net::errc::connection_reset ||
                     r.error() == idfxx::net::errc::io_error);
}

TEST_CASE("tcp loopback: try_accept_for times out", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto r = srv->try_accept_for(std::chrono::milliseconds(100));
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::net::errc::timed_out);
}

TEST_CASE("tcp loopback: connect_to (resolving, bare) resolves and connects", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();

    // Bare overload, with no cfg and no opts. The string_view host selects the
    // resolving overload. "127.0.0.1" is a numeric address so resolution
    // succeeds without DNS even with default (non-numeric_host) opts.
    auto client = stream_socket::connect_to("127.0.0.1", local.port());
    TEST_ASSERT_TRUE(client.has_value());

    auto server_side = srv->try_accept();
    TEST_ASSERT_TRUE(server_side.has_value());

    constexpr std::string_view payload = "hi";
    TEST_ASSERT_TRUE(client->try_send(payload).has_value());

    std::array<std::byte, 4> buf{};
    auto received = server_side->try_recv(buf);
    TEST_ASSERT_TRUE(received.has_value());
    TEST_ASSERT_EQUAL_size_t(payload.size(), received->size());
    TEST_ASSERT_EQUAL_MEMORY(payload.data(), received->data(), payload.size());
}

TEST_CASE("tcp loopback: connect_to (resolving) returns last connect error when all candidates fail", "[net]") {
    // Bind, capture the port, then close. Connect attempts will then be refused (or reset).
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();
    srv.value().close();

    auto r = stream_socket::connect_to("127.0.0.1", local.port());
    TEST_ASSERT_FALSE(r.has_value());
    // The error is the last connect error, not a synthetic name_not_found.
    // Resolution succeeded, and exactly one candidate was tried.
    TEST_ASSERT_TRUE(
        r.error() == idfxx::net::errc::connection_refused || r.error() == idfxx::net::errc::connection_reset ||
        r.error() == idfxx::net::errc::io_error
    );
}

TEST_CASE("tcp loopback: connect_to_for honors per-attempt timeout", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();

    auto client = stream_socket::connect_to_for("127.0.0.1", local.port(), std::chrono::seconds(2));
    TEST_ASSERT_TRUE(client.has_value());

    auto server_side = srv->try_accept();
    TEST_ASSERT_TRUE(server_side.has_value());
}

TEST_CASE("tcp loopback: recv on a blocking socket with a recv timeout returns timed_out", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();

    auto client = stream_socket::connect_to(local, {.recv_timeout = std::chrono::milliseconds(50)});
    TEST_ASSERT_TRUE(client.has_value());
    auto server_side = srv->try_accept();
    TEST_ASSERT_TRUE(server_side.has_value());

    // Nothing is sent, so the receive timeout expires.
    std::array<std::byte, 16> buf{};
    auto r = client->try_recv(buf);
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::net::errc::timed_out);
    TEST_ASSERT_TRUE(r.error() == std::errc::timed_out);
}

TEST_CASE("tcp loopback: recv on a non-blocking socket with no data returns operation_would_block", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();

    auto client = stream_socket::connect_to(local);
    TEST_ASSERT_TRUE(client.has_value());
    auto server_side = srv->try_accept();
    TEST_ASSERT_TRUE(server_side.has_value());

    // A recv timeout must not turn a non-blocking would-block into timed_out.
    server_side->set_recv_timeout(std::chrono::milliseconds(50));
    server_side->set_non_blocking(true);
    std::array<std::byte, 16> buf{};
    auto r = server_side->try_recv(buf);
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::net::errc::operation_would_block);
}

TEST_CASE("tcp loopback: accept on a blocking listener with a recv timeout returns timed_out", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    srv->set_recv_timeout(std::chrono::milliseconds(50));

    auto r = srv->try_accept();
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::net::errc::timed_out);

    auto rp = srv->try_accept_with_peer();
    TEST_ASSERT_FALSE(rp.has_value());
    TEST_ASSERT_TRUE(rp.error() == idfxx::net::errc::timed_out);
}

TEST_CASE("tcp loopback: accept on a non-blocking listener with no client returns operation_would_block", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true, .non_blocking = true});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_accept();
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::net::errc::operation_would_block);
}

TEST_CASE("tcp loopback: recv into an empty buffer returns at once without consuming data", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();

    auto client = stream_socket::connect_to(local);
    TEST_ASSERT_TRUE(client.has_value());
    auto server_side = srv->try_accept();
    TEST_ASSERT_TRUE(server_side.has_value());

    // With no data pending, an empty receive must not wait for data (which
    // would end in timed_out here) and must not report end-of-stream.
    server_side->set_recv_timeout(std::chrono::milliseconds(200));
    auto idle = server_side->try_recv(idfxx::byte_span{});
    TEST_ASSERT_TRUE(idle.has_value());
    TEST_ASSERT_TRUE(idle->empty());

    constexpr std::string_view payload = "abc";
    TEST_ASSERT_TRUE(client->try_send_all(payload).has_value());
    TEST_ASSERT_TRUE(server_side->try_wait_readable(std::chrono::seconds(1)).has_value());

    // With data pending, an empty receive still returns an empty view and
    // leaves the data in place.
    auto pending = server_side->try_recv(idfxx::byte_span{});
    TEST_ASSERT_TRUE(pending.has_value());
    TEST_ASSERT_TRUE(pending->empty());

    std::array<std::byte, 3> buf{};
    TEST_ASSERT_TRUE(server_side->try_recv_exact(buf).has_value());
    TEST_ASSERT_EQUAL_MEMORY(payload.data(), buf.data(), payload.size());
}

TEST_CASE("tcp loopback: send and recv take uint8_t buffers and pointer-length views", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();

    auto client = stream_socket::connect_to(local);
    TEST_ASSERT_TRUE(client.has_value());
    auto server_side = srv->try_accept();
    TEST_ASSERT_TRUE(server_side.has_value());
    server_side->set_recv_timeout(std::chrono::seconds(1));

    const std::array<uint8_t, 6> out{0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    auto sent = client->try_send(out);
    TEST_ASSERT_TRUE(sent.has_value());
    TEST_ASSERT_EQUAL_size_t(out.size(), *sent);

    std::array<uint8_t, 16> in{};
    auto received = server_side->try_recv(in);
    TEST_ASSERT_TRUE(received.has_value());
    TEST_ASSERT_EQUAL_size_t(out.size(), received->size());
    TEST_ASSERT_EQUAL_PTR(in.data(), received->data());
    TEST_ASSERT_EQUAL_MEMORY(out.data(), in.data(), out.size());

    // A pointer and a length select part of a buffer on both sides.
    TEST_ASSERT_TRUE(client->try_send_all({out.data() + 2, 3}).has_value());
    in.fill(0);
    TEST_ASSERT_TRUE(server_side->try_recv_exact({in.data() + 1, 3}).has_value());
    TEST_ASSERT_EQUAL_UINT8(0x00, in[0]);
    TEST_ASSERT_EQUAL_MEMORY(out.data() + 2, in.data() + 1, 3);
    TEST_ASSERT_EQUAL_UINT8(0x00, in[4]);
}

TEST_CASE("tcp loopback: waits with huge timeouts return at once when they can complete", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();

    auto client = stream_socket::connect_to_for("127.0.0.1", local.port(), std::chrono::hours::max());
    TEST_ASSERT_TRUE(client.has_value());
    auto server_side = srv->try_accept_for(std::chrono::duration<double>(1e300));
    TEST_ASSERT_TRUE(server_side.has_value());

    auto second = stream_socket::make();
    TEST_ASSERT_TRUE(second.has_value());
    TEST_ASSERT_TRUE(second->try_connect_for(local, std::chrono::duration<double>(std::numeric_limits<double>::infinity())).has_value());
    TEST_ASSERT_TRUE(srv->try_accept_for(std::chrono::nanoseconds::max()).has_value());

    TEST_ASSERT_TRUE(client->try_wait_writable(std::chrono::hours::max()).has_value());
    constexpr std::string_view payload = "x";
    TEST_ASSERT_TRUE(client->try_send(payload).has_value());
    TEST_ASSERT_TRUE(server_side->try_wait_readable(std::chrono::milliseconds::max()).has_value());
}

TEST_CASE("tcp loopback: waits with a zero or negative timeout do not wait", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();
    auto client = stream_socket::connect_to(local);
    TEST_ASSERT_TRUE(client.has_value());
    auto server_side = srv->try_accept();
    TEST_ASSERT_TRUE(server_side.has_value());

    // lwIP waits at least one millisecond, rounded up to whole ticks, for a negative timeval. A call
    // that does not wait ends well within one tick.
    const auto start = std::chrono::steady_clock::now();
    auto accept_r = srv->try_accept_for(std::chrono::milliseconds(-5));
    auto read_zero_r = server_side->try_wait_readable(std::chrono::milliseconds(0));
    auto read_negative_r = server_side->try_wait_readable(std::chrono::hours::min());
    auto read_nan_r = server_side->try_wait_readable(std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN()));
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);

    TEST_ASSERT_TRUE(!accept_r && accept_r.error() == idfxx::net::errc::timed_out);
    TEST_ASSERT_TRUE(!read_zero_r && read_zero_r.error() == idfxx::net::errc::timed_out);
    TEST_ASSERT_TRUE(!read_negative_r && read_negative_r.error() == idfxx::net::errc::timed_out);
    TEST_ASSERT_TRUE(!read_nan_r && read_nan_r.error() == idfxx::net::errc::timed_out);
    TEST_ASSERT_LESS_THAN_INT32(1000000 / configTICK_RATE_HZ, static_cast<int32_t>(elapsed.count()));
}

TEST_CASE("tcp loopback: huge socket timeouts are clamped", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();
    auto client = stream_socket::connect_to(
        local, {.recv_timeout = std::chrono::milliseconds::max(), .send_timeout = std::chrono::milliseconds::max()}
    );
    TEST_ASSERT_TRUE(client.has_value());

    // Returns the timeout that lwIP holds for the option, in milliseconds.
    auto timeout_ms = [](int fd, int optname) -> int64_t {
        timeval tv{};
        socklen_t len = sizeof(tv);
        if (lwip_getsockopt(fd, SOL_SOCKET, optname, &tv, &len) != 0) {
            return -1;
        }
        return static_cast<int64_t>(tv.tv_sec) * 1000 + tv.tv_usec / 1000;
    };
    TEST_ASSERT_TRUE(timeout_ms(client->idf_handle(), SO_RCVTIMEO) == INT32_MAX);
    TEST_ASSERT_TRUE(timeout_ms(client->idf_handle(), SO_SNDTIMEO) == INT32_MAX);

    client->set_recv_timeout(std::chrono::duration<double>(1e300));
    client->set_send_timeout(std::chrono::hours::max());
    TEST_ASSERT_TRUE(timeout_ms(client->idf_handle(), SO_RCVTIMEO) == INT32_MAX);
    TEST_ASSERT_TRUE(timeout_ms(client->idf_handle(), SO_SNDTIMEO) == INT32_MAX);
}

namespace {

// lwIP aborts a keep-alive connection after idle + count * interval milliseconds, computed in
// 32 bits. This is the longest such time in whole seconds.
constexpr int64_t max_keep_alive_seconds = UINT32_MAX / 1000;

struct keep_alive_values {
    int idle;
    int interval;
    int count;
};

int tcp_option(int fd, int optname) {
    int value = -1;
    socklen_t len = sizeof(value);
    if (lwip_getsockopt(fd, IPPROTO_TCP, optname, &value, &len) != 0) {
        return -1;
    }
    return value;
}

// Reads the keep-alive values of a socket and checks that their combination fits lwIP's limit.
keep_alive_values fitting_keep_alive(int fd) {
    keep_alive_values k{tcp_option(fd, TCP_KEEPIDLE), tcp_option(fd, TCP_KEEPINTVL), tcp_option(fd, TCP_KEEPCNT)};
    TEST_ASSERT_TRUE(k.idle >= 0 && k.interval >= 0 && k.count >= 0);
    TEST_ASSERT_TRUE(k.idle + int64_t{k.count} * k.interval <= max_keep_alive_seconds);
    return k;
}

} // namespace

TEST_CASE("tcp loopback: keep-alive setters fit lwIP's limit", "[net]") {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto client = stream_socket::connect_to(srv->local_endpoint().value());
    TEST_ASSERT_TRUE(client.has_value());
    const int fd = client->idf_handle();

    // A negative time is set as 0
    client->set_keep_idle(std::chrono::seconds{-5});
    client->set_keep_interval(std::chrono::seconds{-5});
    auto k = fitting_keep_alive(fd);
    TEST_ASSERT_EQUAL_INT(0, k.idle);
    TEST_ASSERT_EQUAL_INT(0, k.interval);

    // A huge count set after a small idle time and interval is reduced to fit
    client->set_keep_idle(std::chrono::seconds{1});
    client->set_keep_interval(std::chrono::seconds{2});
    client->set_keep_count(UINT32_MAX);
    k = fitting_keep_alive(fd);
    TEST_ASSERT_EQUAL_INT(1, k.idle);
    TEST_ASSERT_EQUAL_INT(2, k.interval);
    TEST_ASSERT_EQUAL_INT(2147483, k.count);

    // A huge idle time set after a large count is reduced to fit, and so is a huge interval
    client->set_keep_count(1000);
    client->set_keep_idle(std::chrono::hours::max());
    client->set_keep_interval(std::chrono::duration<double>(1e300));
    k = fitting_keep_alive(fd);
    TEST_ASSERT_EQUAL_INT(max_keep_alive_seconds - 2000, k.idle);
    TEST_ASSERT_EQUAL_INT(2, k.interval);
    TEST_ASSERT_EQUAL_INT(1000, k.count);

    // A count of 0 leaves room for one probe, so that a later count is not reduced below 1
    client->set_keep_count(0);
    TEST_ASSERT_EQUAL_INT(0, fitting_keep_alive(fd).count);
    client->set_keep_idle(std::chrono::hours::max());
    TEST_ASSERT_EQUAL_INT(max_keep_alive_seconds - 2, fitting_keep_alive(fd).idle);
    client->set_keep_count(3);
    k = fitting_keep_alive(fd);
    TEST_ASSERT_EQUAL_INT(max_keep_alive_seconds - 2, k.idle);
    TEST_ASSERT_EQUAL_INT(2, k.interval);
    TEST_ASSERT_EQUAL_INT(1, k.count);
}

TEST_CASE("tcp loopback: keep-alive config fits lwIP's limit", "[net]") {
    // The test does not accept its connections, so the backlog holds all of them
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.backlog = 10, .reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto local = srv->local_endpoint().value();

    // A negative time is set as 0
    auto negative = stream_socket::connect_to(
        local, {.keep_idle = std::chrono::seconds{-5}, .keep_interval = std::chrono::seconds{-5}}
    );
    TEST_ASSERT_TRUE(negative.has_value());
    auto k = fitting_keep_alive(negative->idf_handle());
    TEST_ASSERT_EQUAL_INT(0, k.idle);
    TEST_ASSERT_EQUAL_INT(0, k.interval);

    // The socket's values before any change
    auto fresh = stream_socket::make();
    TEST_ASSERT_TRUE(fresh.has_value());
    const auto defaults = fitting_keep_alive(fresh->idf_handle());
    TEST_ASSERT_TRUE(defaults.interval > 0);

    // A huge idle time is kept. The count and the interval that are not given are reduced.
    auto huge_idle = stream_socket::connect_to(local, {.keep_alive = true, .keep_idle = std::chrono::seconds::max()});
    TEST_ASSERT_TRUE(huge_idle.has_value());
    k = fitting_keep_alive(huge_idle->idf_handle());
    TEST_ASSERT_EQUAL_INT(max_keep_alive_seconds - 1, k.idle);
    TEST_ASSERT_EQUAL_INT(1, k.interval);
    TEST_ASSERT_EQUAL_INT(1, k.count);

    // With a huge idle time and a huge interval, the idle time is kept
    auto huge = stream_socket::connect_to(
        local, {.keep_alive = true, .keep_idle = std::chrono::seconds::max(), .keep_interval = std::chrono::seconds::max()}
    );
    TEST_ASSERT_TRUE(huge.has_value());
    k = fitting_keep_alive(huge->idf_handle());
    TEST_ASSERT_EQUAL_INT(max_keep_alive_seconds - 1, k.idle);
    TEST_ASSERT_EQUAL_INT(1, k.interval);
    TEST_ASSERT_EQUAL_INT(1, k.count);

    // A huge interval is shortened to fit the idle time
    auto huge_interval = stream_socket::connect_to(
        local,
        {.keep_alive = true,
         .keep_idle = std::chrono::seconds{10},
         .keep_interval = std::chrono::seconds::max(),
         .keep_count = 5}
    );
    TEST_ASSERT_TRUE(huge_interval.has_value());
    k = fitting_keep_alive(huge_interval->idf_handle());
    TEST_ASSERT_EQUAL_INT(10, k.idle);
    TEST_ASSERT_EQUAL_INT(max_keep_alive_seconds - 10, k.interval);
    TEST_ASSERT_EQUAL_INT(1, k.count);

    // A huge count is reduced to fit the given idle time and interval
    auto count = stream_socket::connect_to(
        local,
        {.keep_alive = true,
         .keep_idle = std::chrono::seconds{1},
         .keep_interval = std::chrono::seconds{2},
         .keep_count = UINT32_MAX}
    );
    TEST_ASSERT_TRUE(count.has_value());
    k = fitting_keep_alive(count->idf_handle());
    TEST_ASSERT_EQUAL_INT(1, k.idle);
    TEST_ASSERT_EQUAL_INT(2, k.interval);
    TEST_ASSERT_EQUAL_INT(2147483, k.count);

    // A huge count alone is reduced to fit the socket's current idle time and interval
    auto count_only = stream_socket::connect_to(local, {.keep_alive = true, .keep_count = UINT32_MAX});
    TEST_ASSERT_TRUE(count_only.has_value());
    k = fitting_keep_alive(count_only->idf_handle());
    TEST_ASSERT_EQUAL_INT(defaults.idle, k.idle);
    TEST_ASSERT_EQUAL_INT(defaults.interval, k.interval);
    TEST_ASSERT_EQUAL_INT(static_cast<int>((max_keep_alive_seconds - defaults.idle) / defaults.interval), k.count);
}

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx http server
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "http_test_utils.hpp"
#include "idfxx/http/client"
#include "idfxx/http/server"
#include "unity.h"

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <esp_http_server.h>
#include <esp_idf_version.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <map>
#include <memory>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <sdkconfig.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <system_error>
#include <type_traits>
#include <unistd.h>
#include <utility>

#include <vector>

#if defined(CONFIG_HTTPD_WS_SUPPORT) && ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#include <algorithm>
#endif

using namespace idfxx;
using namespace idfxx::http;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// Note: Enum values are verified against ESP-IDF constants in server.cpp
// =============================================================================

// server is not default constructible (must use make() factory or explicit config)
static_assert(!std::is_default_constructible_v<server>);

// server is not copyable (unique ownership of handle)
static_assert(!std::is_copy_constructible_v<server>);
static_assert(!std::is_copy_assignable_v<server>);

// server is move-only
static_assert(std::is_move_constructible_v<server>);
static_assert(std::is_move_assignable_v<server>);

// request is not default constructible
static_assert(!std::is_default_constructible_v<request>);

// request is not copyable
static_assert(!std::is_copy_constructible_v<request>);
static_assert(!std::is_copy_assignable_v<request>);

// request is not movable
static_assert(!std::is_move_constructible_v<request>);
static_assert(!std::is_move_assignable_v<request>);

// server::errc is an error_code_enum
static_assert(std::is_error_code_enum_v<server::errc>);

// status_code values are the HTTP status numbers
static_assert(std::to_underlying(status_code::continue_) == 100);
static_assert(std::to_underlying(status_code::ok) == 200);
static_assert(std::to_underlying(status_code::permanent_redirect) == 308);
static_assert(std::to_underlying(status_code::not_found) == 404);
static_assert(std::to_underlying(status_code::request_header_fields_too_large) == 431);
static_assert(std::to_underlying(status_code::internal_server_error) == 500);
static_assert(std::to_underlying(status_code::network_authentication_required) == 511);

// error_status accepts only the codes that the server can pass to an error handler
static_assert(error_status{status_code::not_found}.code() == status_code::not_found);
static_assert(error_status::from(status_code::not_found)->code() == status_code::not_found);
static_assert(error_status::from(status_code::http_version_not_supported).has_value());
static_assert(error_status::from(status_code::ok) == std::nullopt);
static_assert(error_status::from(status_code::service_unavailable) == std::nullopt);
static_assert(error_status::from(static_cast<status_code>(418)) == std::nullopt);
static_assert(error_status{status_code::forbidden} == error_status{status_code::forbidden});
static_assert(error_status{status_code::forbidden} != error_status{status_code::not_found});
static_assert(std::is_convertible_v<status_code, error_status>);

// error handlers receive the request and the status code
static_assert(std::is_same_v<server::error_handler_type,
                             std::move_only_function<result<void>(request&, status_code) const>>);
static_assert(std::is_same_v<decltype(std::declval<request&>().try_handle_error(status_code::not_found)), result<void>>);

// =============================================================================
// WebSocket compile-time tests
// =============================================================================

#ifdef CONFIG_HTTPD_WS_SUPPORT
// ws_frame_type enum values verified in server.cpp
static_assert(std::to_underlying(request::ws_frame_type::continuation) == 0x0);
static_assert(std::to_underlying(request::ws_frame_type::text) == 0x1);
static_assert(std::to_underlying(request::ws_frame_type::binary) == 0x2);
static_assert(std::to_underlying(request::ws_frame_type::close) == 0x8);
static_assert(std::to_underlying(request::ws_frame_type::ping) == 0x9);
static_assert(std::to_underlying(request::ws_frame_type::pong) == 0xA);

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
// ws_frame_reader is move-only and only obtained from a request
static_assert(!std::is_default_constructible_v<request::ws_frame_reader>);
static_assert(!std::is_copy_constructible_v<request::ws_frame_reader>);
static_assert(!std::is_copy_assignable_v<request::ws_frame_reader>);
static_assert(std::is_nothrow_move_constructible_v<request::ws_frame_reader>);
static_assert(std::is_nothrow_move_assignable_v<request::ws_frame_reader>);
static_assert(std::is_same_v<decltype(std::declval<request&>().try_ws_recv_begin()), result<request::ws_frame_reader>>);
static_assert(std::is_same_v<
              decltype(std::declval<request::ws_frame_reader&>().try_read(std::declval<idfxx::byte_span>())),
              result<idfxx::byte_span>>);
static_assert(std::is_same_v<decltype(std::declval<request::ws_frame_reader&>().try_skip()), result<void>>);
#endif
#endif


#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
static_assert(std::is_same_v<decltype(server::config::bind_to_device), std::optional<std::string_view>>);
#endif

// Keep-alive tuning is optional: with std::nullopt, the driver chooses
static_assert(std::is_same_v<decltype(server::config::keep_alive_idle), std::optional<std::chrono::seconds>>);
static_assert(std::is_same_v<decltype(server::config::keep_alive_interval), std::optional<std::chrono::seconds>>);
static_assert(std::is_same_v<decltype(server::config::keep_alive_count), std::optional<int>>);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

// -- status_code to_string tests ---------------------------------------------

TEST_CASE("http status_code to_string and formatter", "[idfxx][http]") {
    TEST_ASSERT_EQUAL_STRING("200 OK", idfxx::to_string(status_code::ok).c_str());
    TEST_ASSERT_EQUAL_STRING("404 Not Found", idfxx::to_string(status_code::not_found).c_str());
    TEST_ASSERT_EQUAL_STRING("599", idfxx::to_string(static_cast<status_code>(599)).c_str());
#ifdef CONFIG_IDFXX_STD_FORMAT
    auto s = std::format("{}", status_code::not_found);
    TEST_ASSERT_EQUAL_STRING("404 Not Found", s.c_str());
#endif
}

// -- Error category tests ----------------------------------------------------

TEST_CASE("http server error_category has correct name", "[idfxx][http]") {
    TEST_ASSERT_EQUAL_STRING("http::server::Error", http_server_category().name());
}

TEST_CASE("http server error_category produces messages", "[idfxx][http]") {
    std::error_code ec = server::errc::handlers_full;
    TEST_ASSERT_TRUE(ec.message().length() > 0);

    ec = server::errc::handler_exists;
    TEST_ASSERT_TRUE(ec.message().length() > 0);

    ec = server::errc::resp_send;
    TEST_ASSERT_TRUE(ec.message().length() > 0);

    ec = server::errc::task;
    TEST_ASSERT_TRUE(ec.message().length() > 0);
}

TEST_CASE("make_error_code creates correct error codes", "[idfxx][http]") {
    std::error_code ec = make_error_code(server::errc::handlers_full);
    TEST_ASSERT_EQUAL(std::to_underlying(server::errc::handlers_full), ec.value());
    TEST_ASSERT_EQUAL_STRING("http::server::Error", ec.category().name());

    ec = make_error_code(server::errc::task);
    TEST_ASSERT_EQUAL(std::to_underlying(server::errc::task), ec.value());
}

// =============================================================================
// Integration tests (server + client over loopback)
// =============================================================================

static uint16_t next_test_port = 18080;
static uint16_t next_ctrl_port = 42768;

/// Returns a unique port pair for each test to avoid EADDRINUSE.
static uint16_t alloc_test_port() {
    return next_test_port++;
}

static uint16_t alloc_ctrl_port() {
    return next_ctrl_port++;
}

static void ensure_event_loop() { test::ensure_event_loop(); }
static std::string read_response_body(client& c) { return test::read_response_body(c); }

// The status and headers of the response to GET http://127.0.0.1:<port><path>.
struct fetched_response {
    int status = 0;
    std::map<std::string, std::string, std::less<>> headers;
};

static fetched_response fetch(uint16_t port, std::string_view path) {
    fetched_response resp;
    auto c = client::make({
        .url = "http://127.0.0.1:" + std::to_string(port) + std::string(path),
        .on_event =
            [&resp](const event_data& ev) {
                if (ev.id == event_id::on_header) {
                    resp.headers.insert_or_assign(
                        std::string(ev.header_key), std::string(ev.header_value)
                    );
                }
            },
    });
    TEST_ASSERT_TRUE(c.has_value());
    auto body = read_response_body(*c);
    resp.status = c->status_code();
    return resp;
}

// A response header's value, or an empty string if the response has none.
static std::string header_value(const fetched_response& resp, std::string_view field) {
    auto it = resp.headers.find(field);
    return it == resp.headers.end() ? std::string{} : it->second;
}

// The error a result holds, or no error.
static std::error_code error_of(const result<void>& r) { return r ? std::error_code{} : r.error(); }

TEST_CASE("http server handles GET request", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/hello", [](request& req) -> result<void> {
        if (auto hr = req.try_set_content_type("text/plain"); !hr) return hr;
        return req.try_send("Hello, World!");
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto url = "http://127.0.0.1:" + std::to_string(port) + "/hello";
    auto c = client::make({.url = url});
    TEST_ASSERT_TRUE(c.has_value());
    auto body = read_response_body(*c);

    TEST_ASSERT_EQUAL(200, c->status_code());
    TEST_ASSERT_EQUAL_STRING("Hello, World!", body.c_str());
}

TEST_CASE("request try_send_error sends a code without a default response and an empty message", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/conflict", [](request& req) -> result<void> { return req.try_send_error(409); });
    TEST_ASSERT_TRUE(r.has_value());

    auto url = "http://127.0.0.1:" + std::to_string(port) + "/conflict";
    auto c = client::make({.url = url});
    TEST_ASSERT_TRUE(c.has_value());
    auto body = read_response_body(*c);

    TEST_ASSERT_EQUAL(409, c->status_code());
    TEST_ASSERT_EQUAL_STRING("", body.c_str());
}

TEST_CASE("http server handles POST with body", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_post("/echo", [](request& req) -> result<void> {
        auto body = req.try_read_body();
        if (!body) return idfxx::error(body.error());
        if (auto hr = req.try_set_content_type("text/plain"); !hr) return hr;
        return req.try_send(*body);
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto url = "http://127.0.0.1:" + std::to_string(port) + "/echo";
    auto c = client::make({.url = url, .method = method::post});
    TEST_ASSERT_TRUE(c.has_value());

    std::string_view payload = "test payload";
    auto r2 = c->try_open(payload.size());
    TEST_ASSERT_TRUE(r2.has_value());
    TEST_ASSERT_TRUE(c->try_write(payload).has_value());
    auto r3 = c->try_fetch_headers();
    TEST_ASSERT_TRUE(r3.has_value());
    std::string body;
    std::array<char, 256> buf;
    while (true) {
        auto n = c->try_read(buf);
        TEST_ASSERT_TRUE(n.has_value());
        if (*n == 0) break;
        body.append(buf.data(), *n);
    }
    auto r4 = c->try_close();
    TEST_ASSERT_TRUE(r4.has_value());

    TEST_ASSERT_EQUAL(200, c->status_code());
    TEST_ASSERT_EQUAL_STRING("test payload", body.c_str());
}

// The request body is a byte source
static_assert(idfxx::byte_source<request>);

#ifdef CONFIG_HTTPD_WS_SUPPORT
// A WebSocket frame's payload defaults to empty
static_assert(request::ws_frame{.type = request::ws_frame_type::text}.data.empty());
#endif

/// Reads everything left in a byte source, in parts of at most 5 bytes.
static result<std::vector<std::byte>> drain(idfxx::byte_source auto& src) {
    std::vector<std::byte> out;
    std::array<std::byte, 5> buf;
    while (true) {
        auto n = src.try_read(idfxx::byte_span{buf});
        if (!n) return idfxx::error(n.error());
        if (*n == 0) return out;
        out.insert(out.end(), buf.begin(), buf.begin() + *n);
    }
}

TEST_CASE("http server reads a request body in parts and streams a chunked response", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    // Replies "<empty read>:<first 4 bytes>:<rest>:end<read at end>", the rest sent as a byte chunk
    auto r = srv->try_on_post("/parts", [](request& req) -> result<void> {
        // An empty buffer reads nothing
        auto none = req.try_read(idfxx::byte_span{});
        if (!none) return idfxx::error(none.error());
        // The first 4 bytes through the text form
        std::array<char, 4> head;
        size_t got = 0;
        while (got < head.size()) {
            auto n = req.try_read(std::span<char>{head}.subspan(got));
            if (!n) return idfxx::error(n.error());
            if (*n == 0) break;
            got += *n;
        }
        // The rest through the generic byte source interface
        auto rest = drain(req);
        if (!rest) return idfxx::error(rest.error());
        std::array<std::byte, 4> more;
        auto end = req.try_read(more);
        if (!end) return idfxx::error(end.error());

        std::string prefix = std::to_string(*none) + ":" + std::string(head.data(), got) + ":";
        if (auto sr = req.try_send_chunk(prefix); !sr) return sr;
        if (auto sr = req.try_send_chunk(*rest); !sr) return sr;
        // Empty chunks send nothing, so they don't end the response
        if (auto sr = req.try_send_chunk(std::string_view{}); !sr) return sr;
        if (auto sr = req.try_send_chunk(idfxx::byte_view{}); !sr) return sr;
        if (auto sr = req.try_send_chunk(":end" + std::to_string(*end)); !sr) return sr;
        return req.try_end_chunked();
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto url = "http://127.0.0.1:" + std::to_string(port) + "/parts";
    auto c = client::make({.url = url, .method = method::post});
    TEST_ASSERT_TRUE(c.has_value());
    std::string_view payload = "abcdefghijklmnopqrstuvwxyz";
    TEST_ASSERT_TRUE(c->try_open(payload.size()).has_value());
    TEST_ASSERT_TRUE(c->try_write(std::as_bytes(std::span{payload})).has_value());
    TEST_ASSERT_TRUE(c->try_fetch_headers().has_value());
    std::string body;
    std::array<std::byte, 16> buf;
    while (true) {
        auto n = c->try_read(buf);
        TEST_ASSERT_TRUE(n.has_value());
        if (*n == 0) break;
        body.append(reinterpret_cast<const char*>(buf.data()), *n);
    }
    TEST_ASSERT_TRUE(c->try_close().has_value());

    TEST_ASSERT_EQUAL(200, c->status_code());
    TEST_ASSERT_EQUAL_STRING("0:abcd:efghijklmnopqrstuvwxyz:end0", body.c_str());
}

TEST_CASE("http server echoes a binary POST body sent with set_post_field", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_post("/bin", [](request& req) -> result<void> {
        auto body = drain(req);
        if (!body) return idfxx::error(body.error());
        if (auto hr = req.try_set_content_type("application/octet-stream"); !hr) return hr;
        return req.try_send(*body);
    });
    TEST_ASSERT_TRUE(r.has_value());

    // Binary data, including a null byte, collected from on_data events
    const std::array<uint8_t, 6> bytes = {0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff};
    std::vector<std::byte> received;
    auto url = "http://127.0.0.1:" + std::to_string(port) + "/bin";
    auto c = client::make({
        .url = url,
        .method = method::post,
        .on_event =
            [&received](const event_data& ev) {
                if (ev.id == event_id::on_data) {
                    received.insert(received.end(), ev.data.begin(), ev.data.end());
                }
            },
    });
    TEST_ASSERT_TRUE(c.has_value());
    c->set_header("Content-Type", "application/octet-stream");
    c->set_post_field(bytes);
    TEST_ASSERT_TRUE(c->try_perform().has_value());

    TEST_ASSERT_EQUAL(200, c->status_code());
    TEST_ASSERT_EQUAL(bytes.size(), received.size());
    TEST_ASSERT_EQUAL_MEMORY(bytes.data(), received.data(), bytes.size());
}

TEST_CASE("http server sets custom status code", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/created", [](request& req) -> result<void> {
        req.set_status(201);
        return req.try_send("created");
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto url = "http://127.0.0.1:" + std::to_string(port) + "/created";
    auto c = client::make({.url = url});
    TEST_ASSERT_TRUE(c.has_value());
    auto body = read_response_body(*c);

    TEST_ASSERT_EQUAL(201, c->status_code());
}

TEST_CASE("http server sets custom response headers", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/headers", [](request& req) -> result<void> {
        if (auto hr = req.try_set_header("X-Custom", "test-value"); !hr) return hr;
        return req.try_send("ok");
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto resp = fetch(port, "/headers");
    TEST_ASSERT_EQUAL(200, resp.status);
    TEST_ASSERT_EQUAL_STRING("test-value", header_value(resp, "X-Custom").c_str());
}

TEST_CASE("http server sends every response header set", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    // Short fields and values, which std::string holds inline. If the storage moved them as
    // headers are added, earlier headers would point at stale memory.
    static constexpr std::array<std::pair<const char*, const char*>, 6> headers{{
        {"X-A", "1"},
        {"X-B", "22"},
        {"X-C", "333"},
        {"X-D", "4444"},
        {"X-E", "55555"},
        {"X-F", "666666"},
    }};
    auto r = srv->try_on_get("/many-headers", [](request& req) -> result<void> {
        for (auto [field, value] : headers) {
            if (auto hr = req.try_set_header(field, value); !hr) return hr;
        }
        return req.try_send("ok");
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto resp = fetch(port, "/many-headers");
    TEST_ASSERT_EQUAL(200, resp.status);
    for (auto [field, value] : headers) {
        TEST_ASSERT_EQUAL_STRING_MESSAGE(value, header_value(resp, field).c_str(), field);
    }
}

TEST_CASE("http server rejects invalid response text", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    std::array<std::error_code, 10> rejected;
    auto r = srv->try_on_get("/invalid-text", [&rejected](request& req) -> result<void> {
        rejected = {
            error_of(req.try_set_header("", "1")),
            error_of(req.try_set_header("X Bad", "1")),
            error_of(req.try_set_header("X-Bad:", "1")),
            error_of(req.try_set_header("X-Bad\r\nX-Injected", "1")),
            error_of(req.try_set_header("X-Bad", "1\nX-Injected: 2")),
            error_of(req.try_set_header("X-Bad", std::string_view{"1\0X", 3})),
            error_of(req.try_set_status("200 OK\r\nX-Injected: 1")),
            error_of(req.try_set_status(std::string_view{"200 OK\0", 7})),
            error_of(req.try_set_content_type("text/plain\r\nX-Injected: 1")),
            error_of(req.try_set_content_type(std::string_view{"text/plain\0", 11})),
        };
        return req.try_send("ok");
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto resp = fetch(port, "/invalid-text");
    TEST_ASSERT_EQUAL(200, resp.status);
    for (const auto& ec : rejected) {
        TEST_ASSERT_TRUE(ec == idfxx::errc::invalid_arg);
    }
    TEST_ASSERT_FALSE(resp.headers.contains("X-Bad"));
    TEST_ASSERT_FALSE(resp.headers.contains("X-Injected"));
}

TEST_CASE("http server rejects response headers past max_resp_headers", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({
        .server_port = port,
        .ctrl_port = alloc_ctrl_port(),
        .max_resp_headers = 2,
    });
    TEST_ASSERT_TRUE(srv.has_value());

    std::error_code third;
    auto r = srv->try_on_get("/header-limit", [&third](request& req) -> result<void> {
        if (auto hr = req.try_set_header("X-One", "1"); !hr) return hr;
        if (auto hr = req.try_set_header("X-Two", "2"); !hr) return hr;
        third = error_of(req.try_set_header("X-Three", "3"));
        return req.try_send("ok");
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto resp = fetch(port, "/header-limit");
    TEST_ASSERT_EQUAL(200, resp.status);
    TEST_ASSERT_TRUE(third == server::errc::resp_header);
    TEST_ASSERT_EQUAL_STRING("1", header_value(resp, "X-One").c_str());
    TEST_ASSERT_EQUAL_STRING("2", header_value(resp, "X-Two").c_str());
    TEST_ASSERT_FALSE(resp.headers.contains("X-Three"));
}

TEST_CASE("http server reads request headers", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/read-hdr", [](request& req) -> result<void> {
        auto val = req.header("X-Test-Input");
        if (val) {
            return req.try_send(*val);
        }
        return req.try_send("missing");
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto url = "http://127.0.0.1:" + std::to_string(port) + "/read-hdr";
    auto c = client::make({.url = url});
    TEST_ASSERT_TRUE(c.has_value());
    c->set_header("X-Test-Input", "from-client");
    auto body = read_response_body(*c);

    TEST_ASSERT_EQUAL(200, c->status_code());
    TEST_ASSERT_EQUAL_STRING("from-client", body.c_str());
}

TEST_CASE("http server reads query parameters", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/query", [](request& req) -> result<void> {
        auto val = req.query_param("key");
        if (val) {
            return req.try_send(*val);
        }
        return req.try_send("missing");
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto url = "http://127.0.0.1:" + std::to_string(port) + "/query?key=hello";
    auto c = client::make({.url = url});
    TEST_ASSERT_TRUE(c.has_value());
    auto body = read_response_body(*c);

    TEST_ASSERT_EQUAL(200, c->status_code());
    TEST_ASSERT_EQUAL_STRING("hello", body.c_str());
}

TEST_CASE("http server unregisters handler", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/temp", [](request& req) -> result<void> { return req.try_send("ok"); });
    TEST_ASSERT_TRUE(r.has_value());

    auto r2 = srv->try_unregister_handler(method::get, "/temp");
    TEST_ASSERT_TRUE(r2.has_value());

    // After unregistration, should get 404
    auto url = "http://127.0.0.1:" + std::to_string(port) + "/temp";
    auto c = client::make({.url = url});
    TEST_ASSERT_TRUE(c.has_value());
    auto r3 = c->try_open();
    TEST_ASSERT_TRUE(r3.has_value());
    auto r4 = c->try_fetch_headers();
    TEST_ASSERT_TRUE(r4.has_value());
    auto r5 = c->try_close();
    TEST_ASSERT_TRUE(r5.has_value());

    TEST_ASSERT_EQUAL(404, c->status_code());
}

TEST_CASE("http server handler_exists error on duplicate registration", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto handler = [](request& req) -> result<void> { return req.try_send("ok"); };

    auto r = srv->try_on_get("/dup", handler);
    TEST_ASSERT_TRUE(r.has_value());

    auto r2 = srv->try_on_get("/dup", handler);
    TEST_ASSERT_FALSE(r2.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(server::errc::handler_exists), r2.error().value());
}

TEST_CASE("http server config defaults", "[idfxx][http]") {
    server::config cfg{};
    TEST_ASSERT_EQUAL(CONFIG_HTTPD_MAX_REQ_HDR_LEN, cfg.max_req_hdr_len);
    TEST_ASSERT_EQUAL(CONFIG_HTTPD_MAX_URI_LEN, cfg.max_uri_len);
    TEST_ASSERT_FALSE(cfg.keep_alive_idle.has_value());
    TEST_ASSERT_FALSE(cfg.keep_alive_interval.has_value());
    TEST_ASSERT_FALSE(cfg.keep_alive_count.has_value());
}

TEST_CASE("http server starts with explicit limits and keep-alive settings", "[idfxx][http]") {
    ensure_event_loop();
    auto srv = server::make({
        .server_port = alloc_test_port(),
        .ctrl_port = alloc_ctrl_port(),
        .max_req_hdr_len = 2048,
        .max_uri_len = 256,
        .keep_alive_enable = true,
        .keep_alive_idle = std::chrono::seconds{10},
        .keep_alive_interval = std::chrono::seconds{2},
        .keep_alive_count = 4,
    });
    TEST_ASSERT_TRUE(srv.has_value());
}

TEST_CASE("http server rejects a zero max_req_hdr_len", "[idfxx][http]") {
    ensure_event_loop();
    auto srv = server::make({.server_port = alloc_test_port(), .ctrl_port = alloc_ctrl_port(), .max_req_hdr_len = 0});
    TEST_ASSERT_FALSE(srv.has_value());
    TEST_ASSERT_TRUE(srv.error() == idfxx::errc::invalid_arg);
}

TEST_CASE("http server rejects a zero max_uri_len", "[idfxx][http]") {
    ensure_event_loop();
    auto srv = server::make({.server_port = alloc_test_port(), .ctrl_port = alloc_ctrl_port(), .max_uri_len = 0});
    TEST_ASSERT_FALSE(srv.has_value());
    TEST_ASSERT_TRUE(srv.error() == idfxx::errc::invalid_arg);
}

TEST_CASE("http server rejects zero keep-alive settings", "[idfxx][http]") {
    ensure_event_loop();
    auto idle = server::make({
        .server_port = alloc_test_port(),
        .ctrl_port = alloc_ctrl_port(),
        .keep_alive_enable = true,
        .keep_alive_idle = std::chrono::seconds{0},
    });
    TEST_ASSERT_FALSE(idle.has_value());
    TEST_ASSERT_TRUE(idle.error() == idfxx::errc::invalid_arg);

    auto interval = server::make({
        .server_port = alloc_test_port(),
        .ctrl_port = alloc_ctrl_port(),
        .keep_alive_enable = true,
        .keep_alive_interval = std::chrono::seconds{0},
    });
    TEST_ASSERT_FALSE(interval.has_value());
    TEST_ASSERT_TRUE(interval.error() == idfxx::errc::invalid_arg);

    auto count = server::make({
        .server_port = alloc_test_port(),
        .ctrl_port = alloc_ctrl_port(),
        .keep_alive_enable = true,
        .keep_alive_count = 0,
    });
    TEST_ASSERT_FALSE(count.has_value());
    TEST_ASSERT_TRUE(count.error() == idfxx::errc::invalid_arg);
}

// =============================================================================
// Interface binding (ESP-IDF 6.1+)
// =============================================================================

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
TEST_CASE("http server bound to the loopback interface serves loopback requests", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port(), .bind_to_device = "lo0"});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/bound", [](request& req) -> result<void> { return req.try_send("bound"); });
    TEST_ASSERT_TRUE(r.has_value());

    auto url = "http://127.0.0.1:" + std::to_string(port) + "/bound";
    auto c = client::make({.url = url});
    TEST_ASSERT_TRUE(c.has_value());
    auto body = read_response_body(*c);

    TEST_ASSERT_EQUAL(200, c->status_code());
    TEST_ASSERT_EQUAL_STRING("bound", body.c_str());
}

TEST_CASE("http server fails to start on an unknown interface", "[idfxx][http]") {
    ensure_event_loop();
    auto srv = server::make({.server_port = alloc_test_port(), .ctrl_port = alloc_ctrl_port(), .bind_to_device = "zz9"});
    TEST_ASSERT_FALSE(srv.has_value());
}

TEST_CASE("http server rejects an over-long interface name", "[idfxx][http]") {
    ensure_event_loop();
    auto srv =
        server::make({.server_port = alloc_test_port(), .ctrl_port = alloc_ctrl_port(), .bind_to_device = "toolong"});
    TEST_ASSERT_FALSE(srv.has_value());
    TEST_ASSERT_TRUE(srv.error() == idfxx::errc::invalid_arg);
}
#endif

TEST_CASE("http server closes session sockets when on_session_close is set", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto closed = std::make_shared<std::atomic<int>>(0);
    auto srv = server::make({
        .server_port = port,
        .ctrl_port = alloc_ctrl_port(),
        .on_session_close = [closed](int) { closed->fetch_add(1); },
    });
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/hello", [](request& req) -> result<void> {
        if (auto hr = req.try_set_content_type("text/plain"); !hr) return hr;
        return req.try_send("Hello, World!");
    });
    TEST_ASSERT_TRUE(r.has_value());

    // More sequential connections than the system has sockets: this only
    // succeeds if the server releases each session's socket.
    constexpr int requests = CONFIG_LWIP_MAX_SOCKETS + 5;
    auto url = "http://127.0.0.1:" + std::to_string(port) + "/hello";
    for (int i = 0; i < requests; ++i) {
        auto c = client::make({.url = url});
        TEST_ASSERT_TRUE(c.has_value());
        auto body = read_response_body(*c);
        TEST_ASSERT_EQUAL(200, c->status_code());
        TEST_ASSERT_EQUAL_STRING("Hello, World!", body.c_str());
    }

    // Session teardown is asynchronous; wait for the close callbacks.
    for (int i = 0; i < 50 && closed->load() < requests; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    TEST_ASSERT_TRUE(closed->load() >= requests);
}

// =============================================================================
// Teardown when stopping the server fails
// =============================================================================

namespace {

// Calls made to flaky_stop, and how many of the next calls fail before it stops the server.
int flaky_stop_calls = 0;
int flaky_stop_failures = 0;

esp_err_t flaky_stop(httpd_handle_t handle) {
    ++flaky_stop_calls;
    if (flaky_stop_failures > 0) {
        --flaky_stop_failures;
        return ESP_FAIL;
    }
    return httpd_stop(handle);
}

// A server whose stop fails flaky_stop_failures times before it stops. Each failed stop leaves the
// server running, as httpd_stop does when it cannot deliver the stop request to the server task.
class flaky_stop_server : public server {
public:
    static flaky_stop_server start(uint16_t port, uint16_t ctrl_port) {
        auto ctx = std::make_unique<server_ctx>();
        auto handle = _start_server(config{.server_port = port, .ctrl_port = ctrl_port}, ctx.get());
        TEST_ASSERT_TRUE(handle.has_value());
        return flaky_stop_server{*handle, std::move(ctx)};
    }

private:
    flaky_stop_server(httpd_handle_t handle, std::unique_ptr<server_ctx> ctx)
        : server(handle, std::move(ctx), flaky_stop) {}
};

// Whether a new server can start on port and ctrl_port, i.e. no running server holds them.
bool can_start_on(uint16_t port, uint16_t ctrl_port) {
    return server::make({.server_port = port, .ctrl_port = ctrl_port}).has_value();
}

result<void> send_hello(request& req) { return req.try_send("hello"); }

} // namespace

TEST_CASE("http server destructor retries a failed stop until the server stops", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto ctrl_port = alloc_ctrl_port();
    flaky_stop_calls = 0;
    flaky_stop_failures = 2;
    {
        auto srv = flaky_stop_server::start(port, ctrl_port);
        TEST_ASSERT_TRUE(srv.try_on_get("/hello", send_hello).has_value());
        TEST_ASSERT_EQUAL(200, fetch(port, "/hello").status);
        TEST_ASSERT_FALSE(can_start_on(port, ctrl_port));
    }
    TEST_ASSERT_EQUAL(3, flaky_stop_calls);
    TEST_ASSERT_TRUE(can_start_on(port, ctrl_port));
}

TEST_CASE("http server move assignment retries a failed stop until the replaced server stops", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto ctrl_port = alloc_ctrl_port();
    auto other_port = alloc_test_port();
    auto other_ctrl_port = alloc_ctrl_port();
    flaky_stop_calls = 0;
    flaky_stop_failures = 0;

    auto srv = flaky_stop_server::start(port, ctrl_port);
    TEST_ASSERT_TRUE(srv.try_on_get("/hello", send_hello).has_value());
    auto other = flaky_stop_server::start(other_port, other_ctrl_port);
    TEST_ASSERT_TRUE(other.try_on_get("/hello", send_hello).has_value());
    TEST_ASSERT_EQUAL(200, fetch(port, "/hello").status);
    TEST_ASSERT_FALSE(can_start_on(port, ctrl_port));

    flaky_stop_failures = 2;
    srv = std::move(other);
    TEST_ASSERT_EQUAL(3, flaky_stop_calls);
    TEST_ASSERT_TRUE(can_start_on(port, ctrl_port));

    // The assigned server keeps running under its new owner.
    TEST_ASSERT_EQUAL(200, fetch(other_port, "/hello").status);
}

// =============================================================================
// Error handlers
// =============================================================================

namespace {

/// Minimal HTTP/1.1 client over a loopback TCP socket, for checking whether the
/// server keeps a connection open after a response.
class http_test_conn {
public:
    struct response {
        int status = 0;
        std::string status_line; // after "HTTP/1.1 ", e.g. "404 Not Found"
        std::string body;
    };

    explicit http_test_conn(uint16_t port) {
        _fd = socket(AF_INET, SOCK_STREAM, 0);
        TEST_ASSERT_TRUE(_fd >= 0);

        timeval tv{.tv_sec = 5, .tv_usec = 0};
        setsockopt(_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        TEST_ASSERT_EQUAL(0, connect(_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)));
    }

    ~http_test_conn() {
        if (_fd >= 0) {
            close(_fd);
        }
    }

    http_test_conn(const http_test_conn&) = delete;
    http_test_conn& operator=(const http_test_conn&) = delete;

    /// Sends raw bytes. Returns false if the send fails, as it can once the
    /// server has closed the connection.
    bool send_raw(std::string_view data) {
        size_t sent = 0;
        while (sent < data.size()) {
            int n = send(_fd, data.data() + sent, data.size() - sent, 0);
            if (n <= 0) {
                return false;
            }
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    /// Ends the sending side of the connection, so the server receives the end of the stream.
    void shutdown_send() { TEST_ASSERT_EQUAL(0, shutdown(_fd, SHUT_WR)); }

    /// Sends a GET request without waiting for the response. Returns false if
    /// the send fails, as it can once the server has closed the connection.
    bool send_get(std::string_view uri) {
        return send_raw("GET " + std::string(uri) + " HTTP/1.1\r\n"
                        "Host: 127.0.0.1\r\n"
                        "\r\n");
    }

    /// Sends a GET request and receives the response, failing the test if
    /// no complete response arrives.
    response get(std::string_view uri) {
        TEST_ASSERT_TRUE(send_get(uri));
        return get_response();
    }

    /// Sends a request with an empty body and receives the response, failing the test if no
    /// complete response arrives.
    response exchange(std::string_view method, std::string_view uri) {
        TEST_ASSERT_TRUE(send_raw(std::string(method) + " " + std::string(uri) + " HTTP/1.1\r\n"
                                  "Host: 127.0.0.1\r\n"
                                  "Content-Length: 0\r\n"
                                  "\r\n"));
        return get_response();
    }

    /// Receives a response, failing the test if no complete response arrives.
    response get_response() {
        // Read the head one byte at a time so nothing past it is consumed
        std::string head;
        while (head.size() < 4 || head.compare(head.size() - 4, 4, "\r\n\r\n") != 0) {
            char ch;
            int n = recv(_fd, &ch, 1, 0);
            TEST_ASSERT_EQUAL(1, n);
            head.push_back(ch);
        }
        TEST_ASSERT_TRUE(head.starts_with("HTTP/1.1 "));

        response resp;
        resp.status = std::atoi(head.c_str() + 9);
        resp.status_line = head.substr(9, head.find("\r\n") - 9);
        size_t len = 0;
        auto pos = head.find("Content-Length: ");
        if (pos != std::string::npos) {
            len = static_cast<size_t>(std::atoi(head.c_str() + pos + 16));
        }
        resp.body.resize(len);
        size_t got = 0;
        while (got < len) {
            int n = recv(_fd, resp.body.data() + got, len - got, 0);
            TEST_ASSERT_TRUE(n > 0);
            got += static_cast<size_t>(n);
        }
        return resp;
    }

    /// Returns whether the server has closed the connection, waiting for it
    /// up to the receive timeout.
    bool closed() {
        char ch;
        int n = recv(_fd, &ch, 1, 0);
        return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
    }

private:
    int _fd = -1;
};

} // namespace

// =============================================================================
// Truncated request bodies
// =============================================================================

namespace {

/// The outcome of a handler's body read, recorded on the server task for the test to check.
struct body_read_outcome {
    std::atomic<bool> done{false};
    std::error_code error;
};

/// Sends a POST to @p path whose body is 90 bytes shorter than its Content-Length, then ends the
/// stream. Checks that the handler's read failed and that the server closed the connection.
void check_truncated_post(uint16_t port, std::string_view path, const body_read_outcome& outcome) {
    http_test_conn conn{port};
    TEST_ASSERT_TRUE(conn.send_raw("POST " + std::string(path) + " HTTP/1.1\r\n"
                                   "Host: 127.0.0.1\r\n"
                                   "Content-Length: 100\r\n"
                                   "\r\n"
                                   "only ten b"));
    conn.shutdown_send();
    for (int i = 0; i < 50 && !outcome.done.load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    TEST_ASSERT_TRUE(outcome.done.load());
    TEST_ASSERT_TRUE(outcome.error == server::errc::invalid_request);
    TEST_ASSERT_TRUE(conn.closed());
}

} // namespace

TEST_CASE("http server reports a request body cut short by the connection closing", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    // Read in parts through the byte source interface
    auto by_parts = std::make_shared<body_read_outcome>();
    auto r = srv->try_on_post("/parts", [by_parts](request& req) -> result<void> {
        auto body = drain(req);
        by_parts->error = body ? std::error_code{} : body.error();
        by_parts->done = true;
        if (!body) return idfxx::error(body.error());
        return req.try_send(*body);
    });
    TEST_ASSERT_TRUE(r.has_value());

    // Read whole as a string
    auto whole = std::make_shared<body_read_outcome>();
    r = srv->try_on_post("/whole", [whole](request& req) -> result<void> {
        auto body = req.try_read_body();
        whole->error = body ? std::error_code{} : body.error();
        whole->done = true;
        if (!body) return idfxx::error(body.error());
        return req.try_send(*body);
    });
    TEST_ASSERT_TRUE(r.has_value());

    check_truncated_post(port, "/parts", *by_parts);
    check_truncated_post(port, "/whole", *whole);
}

TEST_CASE("http server read_body returns the body left after a partial read", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    // Replies "<first part>|<rest>|<size of a read_body at the end>"
    auto r = srv->try_on_post("/rest", [](request& req) -> result<void> {
        std::array<char, 4> head;
        size_t got = 0;
        while (got < head.size()) {
            auto n = req.try_read(std::span<char>{head}.subspan(got));
            if (!n) return idfxx::error(n.error());
            if (*n == 0) break;
            got += *n;
        }
        auto rest = req.try_read_body();
        if (!rest) return idfxx::error(rest.error());
        auto after = req.try_read_body();
        if (!after) return idfxx::error(after.error());
        return req.try_send(
            std::string(head.data(), got) + "|" + *rest + "|" + std::to_string(after->size())
        );
    });
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    TEST_ASSERT_TRUE(conn.send_raw("POST /rest HTTP/1.1\r\n"
                                   "Host: 127.0.0.1\r\n"
                                   "Content-Length: 10\r\n"
                                   "\r\n"
                                   "0123456789"));
    auto resp = conn.get_response();
    TEST_ASSERT_EQUAL(200, resp.status);
    TEST_ASSERT_EQUAL_STRING("0123|456789|0", resp.body.c_str());
}

TEST_CASE("http server error handler serves a custom not-found response", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_error(status_code::not_found, [](request& req, status_code code) -> result<void> {
        req.set_status(404);
        if (auto hr = req.try_set_content_type("text/plain"); !hr) return hr;
        return req.try_send("custom 404 for " + std::to_string(std::to_underlying(code)));
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto url = "http://127.0.0.1:" + std::to_string(port) + "/missing";
    auto c = client::make({.url = url});
    TEST_ASSERT_TRUE(c.has_value());
    auto body = read_response_body(*c);

    TEST_ASSERT_EQUAL(404, c->status_code());
    TEST_ASSERT_EQUAL_STRING("custom 404 for 404", body.c_str());
}

TEST_CASE("http server error handler returning success keeps the connection open", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_error(status_code::not_found, [](request& req, status_code) -> result<void> {
        req.set_status(404);
        return req.try_send("gone");
    });
    TEST_ASSERT_TRUE(r.has_value());
    auto r2 = srv->try_on_get("/ok", [](request& req) -> result<void> { return req.try_send("ok"); });
    TEST_ASSERT_TRUE(r2.has_value());

    http_test_conn conn{port};
    auto first = conn.get("/missing");
    TEST_ASSERT_EQUAL(404, first.status);
    TEST_ASSERT_EQUAL_STRING("gone", first.body.c_str());

    // The server handles further requests on the same connection
    auto second = conn.get("/missing");
    TEST_ASSERT_EQUAL(404, second.status);
    TEST_ASSERT_EQUAL_STRING("gone", second.body.c_str());
    auto third = conn.get("/ok");
    TEST_ASSERT_EQUAL(200, third.status);
    TEST_ASSERT_EQUAL_STRING("ok", third.body.c_str());
}

TEST_CASE("http server error handler returning an error closes the connection", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_error(status_code::not_found, [](request& req, status_code) -> result<void> {
        req.set_status(404);
        auto s = req.try_send("gone");
        if (!s) return s;
        return idfxx::error(idfxx::errc::fail);
    });
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    auto resp = conn.get("/missing");
    TEST_ASSERT_EQUAL(404, resp.status);
    TEST_ASSERT_EQUAL_STRING("gone", resp.body.c_str());
    TEST_ASSERT_TRUE(conn.closed());
}

TEST_CASE("request handle_error invokes the registered error handler", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto seen = std::make_shared<std::atomic<int>>(0);
    auto handled = std::make_shared<std::atomic<int>>(0);
    auto r = srv->try_on_error(status_code::forbidden, [seen](request& req, status_code code) -> result<void> {
        seen->store(std::to_underlying(code));
        req.set_status(403);
        return req.try_send("denied: " + std::string(req.uri()));
    });
    TEST_ASSERT_TRUE(r.has_value());
    auto r2 = srv->try_on_get("/secret", [handled](request& req) -> result<void> {
        auto res = req.try_handle_error(status_code::forbidden);
        handled->store(res ? 1 : -1);
        return res;
    });
    TEST_ASSERT_TRUE(r2.has_value());

    http_test_conn conn{port};
    auto resp = conn.get("/secret");
    TEST_ASSERT_EQUAL(403, resp.status);
    TEST_ASSERT_EQUAL_STRING("denied: /secret", resp.body.c_str());

    // The error handler succeeded, so the connection stays open
    auto again = conn.get("/secret");
    TEST_ASSERT_EQUAL(403, again.status);
    TEST_ASSERT_EQUAL(403, seen->load());
    TEST_ASSERT_EQUAL(1, handled->load());
}

TEST_CASE("request handle_error without an error handler sends the default response and closes", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto handled = std::make_shared<std::atomic<int>>(0);
    auto r = srv->try_on_get("/private", [handled](request& req) -> result<void> {
        auto res = req.try_handle_error(status_code::unauthorized);
        handled->store(res ? 1 : -1);
        return res;
    });
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    auto resp = conn.get("/private");
    TEST_ASSERT_EQUAL(401, resp.status);
    TEST_ASSERT_TRUE(resp.body.size() > 0);
    TEST_ASSERT_TRUE(conn.closed());
    TEST_ASSERT_EQUAL(1, handled->load());
}

TEST_CASE("request handle_error with internal_server_error closes even when the handler succeeds", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_error(status_code::internal_server_error, [](request& req, status_code) -> result<void> {
        req.set_status(500);
        return req.try_send("oops");
    });
    TEST_ASSERT_TRUE(r.has_value());
    auto r2 = srv->try_on_get(
        "/broken", [](request& req) -> result<void> { return req.try_handle_error(status_code::internal_server_error); }
    );
    TEST_ASSERT_TRUE(r2.has_value());

    http_test_conn conn{port};
    auto resp = conn.get("/broken");
    TEST_ASSERT_EQUAL(500, resp.status);
    TEST_ASSERT_EQUAL_STRING("oops", resp.body.c_str());
    TEST_ASSERT_TRUE(conn.closed());
}

TEST_CASE("http server handler_exists error on duplicate error handler", "[idfxx][http]") {
    ensure_event_loop();
    auto srv = server::make({.server_port = alloc_test_port(), .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto handler = [](request& req, status_code) -> result<void> { return req.try_send("err"); };

    auto r = srv->try_on_error(status_code::not_found, handler);
    TEST_ASSERT_TRUE(r.has_value());

    auto r2 = srv->try_on_error(status_code::not_found, handler);
    TEST_ASSERT_FALSE(r2.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(server::errc::handler_exists), r2.error().value());
    TEST_ASSERT_TRUE(r2.error() == server::errc::handler_exists);

    // Other codes are independent
    auto r3 = srv->try_on_error(status_code::method_not_allowed, handler);
    TEST_ASSERT_TRUE(r3.has_value());
}

TEST_CASE("http server unregistering an error handler restores the default response", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_error(status_code::not_found, [](request& req, status_code) -> result<void> {
        req.set_status(404);
        return req.try_send("custom");
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto r2 = srv->try_unregister_error_handler(status_code::not_found);
    TEST_ASSERT_TRUE(r2.has_value());

    // Unregistering again finds no handler, as for URI handlers
    auto r3 = srv->try_unregister_error_handler(status_code::not_found);
    TEST_ASSERT_FALSE(r3.has_value());
    TEST_ASSERT_TRUE(r3.error() == idfxx::errc::not_found);

    http_test_conn conn{port};
    auto resp = conn.get("/missing");
    TEST_ASSERT_EQUAL(404, resp.status);
    TEST_ASSERT_TRUE(resp.body != "custom");
    TEST_ASSERT_TRUE(resp.body.size() > 0);
    TEST_ASSERT_TRUE(conn.closed());

    // A handler can be registered again
    auto r4 = srv->try_on_error(status_code::not_found, [](request& req, status_code) -> result<void> {
        return req.try_send("again");
    });
    TEST_ASSERT_TRUE(r4.has_value());
}

TEST_CASE("http server rejects an empty error handler", "[idfxx][http]") {
    ensure_event_loop();
    auto srv = server::make({.server_port = alloc_test_port(), .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_error(status_code::not_found, server::error_handler_type{});
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::errc::invalid_arg);
}

// =============================================================================
// Status lines and error responses
// =============================================================================

namespace {

/// Sends a GET request on a new connection and receives the response.
http_test_conn::response get_once(uint16_t port, std::string_view uri) {
    http_test_conn conn{port};
    return conn.get(uri);
}

} // namespace

TEST_CASE("request set_status sends the reason phrase of a status_code", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/conflict", [](request& req) -> result<void> {
        req.set_status(status_code::conflict);
        return req.try_send("conflict");
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/unprocessable", [](request& req) -> result<void> {
        req.set_status(status_code::unprocessable_content);
        return req.try_send("unprocessable");
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/unlisted", [](request& req) -> result<void> {
        req.set_status(static_cast<status_code>(599));
        return req.try_send("unlisted");
    });
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    auto conflict = conn.get("/conflict");
    TEST_ASSERT_EQUAL(409, conflict.status);
    TEST_ASSERT_EQUAL_STRING("409 Conflict", conflict.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("conflict", conflict.body.c_str());

    auto unprocessable = conn.get("/unprocessable");
    TEST_ASSERT_EQUAL_STRING("422 Unprocessable Content", unprocessable.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("unprocessable", unprocessable.body.c_str());

    // A value outside status_code keeps the space that the status line needs after the code
    auto unlisted = conn.get("/unlisted");
    TEST_ASSERT_EQUAL(599, unlisted.status);
    TEST_ASSERT_EQUAL_STRING("599 ", unlisted.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("unlisted", unlisted.body.c_str());
}

TEST_CASE("request set_status with an int sends the same status line as with a status_code", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/conflict", [](request& req) -> result<void> {
        req.set_status(409);
        return req.try_send("conflict");
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/teapot", [](request& req) -> result<void> {
        req.set_status(418);
        return req.try_send("teapot");
    });
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    auto conflict = conn.get("/conflict");
    TEST_ASSERT_EQUAL_STRING("409 Conflict", conflict.status_line.c_str());

    // 418 is not a status_code value
    auto teapot = conn.get("/teapot");
    TEST_ASSERT_EQUAL(418, teapot.status);
    TEST_ASSERT_EQUAL_STRING("418 ", teapot.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("teapot", teapot.body.c_str());
}

TEST_CASE("request try_send_error sends an error response for any status code that allows a body", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/forbidden-message", [](request& req) -> result<void> {
        return req.try_send_error(status_code::forbidden, "nope");
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/forbidden", [](request& req) -> result<void> {
        return req.try_send_error(status_code::forbidden);
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/conflict-message", [](request& req) -> result<void> {
        return req.try_send_error(status_code::conflict, "taken");
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/conflict", [](request& req) -> result<void> {
        return req.try_send_error(status_code::conflict);
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/int-conflict", [](request& req) -> result<void> { return req.try_send_error(409); });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/unlisted", [](request& req) -> result<void> {
        return req.try_send_error(static_cast<status_code>(599));
    });
    TEST_ASSERT_TRUE(r.has_value());

    // A code that error_status accepts gets the server's default error response
    auto forbidden_message = get_once(port, "/forbidden-message");
    TEST_ASSERT_EQUAL_STRING("403 Forbidden", forbidden_message.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("nope", forbidden_message.body.c_str());

    auto forbidden = get_once(port, "/forbidden");
    TEST_ASSERT_EQUAL(403, forbidden.status);
    TEST_ASSERT_TRUE(forbidden.body.size() > 0);

    // Any other code gets the status line of set_status, and the message as the body
    auto conflict_message = get_once(port, "/conflict-message");
    TEST_ASSERT_EQUAL_STRING("409 Conflict", conflict_message.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("taken", conflict_message.body.c_str());

    // Without a message, the body is empty
    auto conflict = get_once(port, "/conflict");
    TEST_ASSERT_EQUAL_STRING("409 Conflict", conflict.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("", conflict.body.c_str());

    auto int_conflict = get_once(port, "/int-conflict");
    TEST_ASSERT_EQUAL_STRING("409 Conflict", int_conflict.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("", int_conflict.body.c_str());

    auto unlisted = get_once(port, "/unlisted");
    TEST_ASSERT_EQUAL_STRING("599 ", unlisted.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("", unlisted.body.c_str());
}

TEST_CASE("request try_send_error rejects a code outside 100 to 999 or whose response has no body", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    // Reports, for each code, whether try_send_error rejected it with invalid_arg. A rejected call
    // sends nothing, so the handler can still send its own response.
    auto r = srv->try_on_get("/rejected", [](request& req) -> result<void> {
        std::string body;
        for (int code : {304, 204, 100, 0, 1000}) {
            bool rejected = error_of(req.try_send_error(code, "body")) == idfxx::errc::invalid_arg;
            body += std::to_string(code) + (rejected ? "=rejected " : "=accepted ");
        }
        bool rejected = error_of(req.try_send_error(status_code::not_modified)) == idfxx::errc::invalid_arg;
        body += rejected ? "not_modified=rejected" : "not_modified=accepted";
        return req.try_send(body);
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/conflict", [](request& req) -> result<void> { return req.try_send_error(409, "taken"); });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/teapot", [](request& req) -> result<void> { return req.try_send_error(418); });
    TEST_ASSERT_TRUE(r.has_value());

    auto rejected = get_once(port, "/rejected");
    TEST_ASSERT_EQUAL_INT32(200, rejected.status);
    TEST_ASSERT_EQUAL_STRING(
        "304=rejected 204=rejected 100=rejected 0=rejected 1000=rejected not_modified=rejected",
        rejected.body.c_str()
    );

    auto conflict = get_once(port, "/conflict");
    TEST_ASSERT_EQUAL_STRING("409 Conflict", conflict.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("taken", conflict.body.c_str());

    auto teapot = get_once(port, "/teapot");
    TEST_ASSERT_EQUAL_INT32(418, teapot.status);
    TEST_ASSERT_EQUAL_STRING("418 ", teapot.status_line.c_str());
}

TEST_CASE("http server keeps a handler that unregisters its own route valid until it returns", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto token = std::make_shared<int>(42);
    std::weak_ptr<int> weak = token;
    auto expired_inside = std::make_shared<std::atomic<int>>(-1);
    server* s = &*srv;
    // Unregisters its own route, then uses its captures
    auto r = srv->try_on_get("/once", [s, token = std::move(token), weak, expired_inside](request& req) -> result<void> {
        auto u = s->try_unregister_handler(method::get, "/once");
        expired_inside->store(weak.expired() ? 1 : 0);
        return req.try_send((u ? "value=" : "failed=") + std::to_string(*token));
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto first = get_once(port, "/once");
    TEST_ASSERT_EQUAL_INT32(200, first.status);
    TEST_ASSERT_EQUAL_STRING("value=42", first.body.c_str());
    TEST_ASSERT_EQUAL_INT32(0, expired_inside->load());

    // The server destroys the handler once the call returns
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_TRUE(weak.expired());

    auto second = get_once(port, "/once");
    TEST_ASSERT_EQUAL_INT32(404, second.status);
}

TEST_CASE("http server keeps an error handler that unregisters itself valid until it returns", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto token = std::make_shared<int>(42);
    std::weak_ptr<int> weak = token;
    auto expired_inside = std::make_shared<std::atomic<int>>(-1);
    server* s = &*srv;
    // Unregisters the handler for its own status, then uses its captures
    auto r = srv->try_on_error(status_code::not_found, [s, token = std::move(token), weak, expired_inside](request& req, status_code) -> result<void> {
        auto u = s->try_unregister_error_handler(status_code::not_found);
        expired_inside->store(weak.expired() ? 1 : 0);
        req.set_status(status_code::not_found);
        return req.try_send((u ? "value=" : "failed=") + std::to_string(*token));
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto first = get_once(port, "/missing");
    TEST_ASSERT_EQUAL_INT32(404, first.status);
    TEST_ASSERT_EQUAL_STRING("value=42", first.body.c_str());
    TEST_ASSERT_EQUAL_INT32(0, expired_inside->load());

    // The server destroys the handler once the call returns
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_TRUE(weak.expired());

    // The default response follows
    auto second = get_once(port, "/missing");
    TEST_ASSERT_EQUAL_INT32(404, second.status);
    TEST_ASSERT_TRUE(second.body.find("value=") == std::string::npos);
}

TEST_CASE("http server keeps an error handler that replaces itself valid until it returns", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto token = std::make_shared<int>(42);
    std::weak_ptr<int> weak = token;
    auto expired_inside = std::make_shared<std::atomic<int>>(-1);
    server* s = &*srv;
    // Replaces the handler for its own status, then uses its captures
    auto r = srv->try_on_error(status_code::not_found, [s, token = std::move(token), weak, expired_inside](request& req, status_code) -> result<void> {
        auto u = s->try_unregister_error_handler(status_code::not_found);
        auto o = s->try_on_error(status_code::not_found, [](request& next_req, status_code) -> result<void> {
            next_req.set_status(status_code::not_found);
            return next_req.try_send("replaced");
        });
        expired_inside->store(weak.expired() ? 1 : 0);
        req.set_status(status_code::not_found);
        return req.try_send((u && o ? "value=" : "failed=") + std::to_string(*token));
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto first = get_once(port, "/missing");
    TEST_ASSERT_EQUAL_INT32(404, first.status);
    TEST_ASSERT_EQUAL_STRING("value=42", first.body.c_str());
    TEST_ASSERT_EQUAL_INT32(0, expired_inside->load());

    // The server destroys the old handler once the call returns
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_TRUE(weak.expired());

    auto second = get_once(port, "/missing");
    TEST_ASSERT_EQUAL_INT32(404, second.status);
    TEST_ASSERT_EQUAL_STRING("replaced", second.body.c_str());
}

TEST_CASE("http server unregistration from another task waits for a running handler", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto entered = std::make_shared<std::atomic<bool>>(false);
    auto returned = std::make_shared<std::atomic<bool>>(false);
    auto r = srv->try_on_get("/slow", [entered, returned](request& req) -> result<void> {
        entered->store(true);
        vTaskDelay(pdMS_TO_TICKS(200));
        returned->store(true);
        return req.try_send("slow");
    });
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    TEST_ASSERT_TRUE(conn.send_get("/slow"));
    for (int i = 0; i < 50 && !entered->load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_TRUE(entered->load());

    // The server task unregisters the handler after the running call returns
    auto u = srv->try_unregister_handler(method::get, "/slow");
    TEST_ASSERT_TRUE(u.has_value());
    TEST_ASSERT_TRUE(returned->load());

    auto first = conn.get_response();
    TEST_ASSERT_EQUAL_INT32(200, first.status);
    TEST_ASSERT_EQUAL_STRING("slow", first.body.c_str());

    auto second = get_once(port, "/slow");
    TEST_ASSERT_EQUAL_INT32(404, second.status);
}

TEST_CASE("http server registration from another task waits for a running handler", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto entered = std::make_shared<std::atomic<bool>>(false);
    auto returned = std::make_shared<std::atomic<bool>>(false);
    auto r = srv->try_on_get("/slow", [entered, returned](request& req) -> result<void> {
        entered->store(true);
        vTaskDelay(pdMS_TO_TICKS(200));
        returned->store(true);
        return req.try_send("slow");
    });
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    TEST_ASSERT_TRUE(conn.send_get("/slow"));
    for (int i = 0; i < 50 && !entered->load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_TRUE(entered->load());

    // The server task registers the handler after the running call returns
    auto reg = srv->try_on_get("/new", send_hello);
    TEST_ASSERT_TRUE(reg.has_value());
    TEST_ASSERT_TRUE(returned->load());

    auto first = conn.get_response();
    TEST_ASSERT_EQUAL_INT32(200, first.status);
    TEST_ASSERT_EQUAL_STRING("slow", first.body.c_str());

    auto added = get_once(port, "/new");
    TEST_ASSERT_EQUAL_INT32(200, added.status);
    TEST_ASSERT_EQUAL_STRING("hello", added.body.c_str());
}

namespace {

/// A call made from a server-task work item, and its outcome. Static, so that the server task can
/// still write to it if the test gives up waiting.
struct server_task_call {
    server* srv = nullptr;
    std::error_code error;
    SemaphoreHandle_t done = nullptr;
};

server_task_call server_task_work;

void unregister_on_server_task(void* arg) {
    auto* work = static_cast<server_task_call*>(arg);
    auto u = work->srv->try_unregister_handler(method::get, "/temp");
    work->error = error_of(u);
    xSemaphoreGive(work->done);
}

result<void> send_custom_not_found(request& req, status_code) {
    req.set_status(status_code::not_found);
    return req.try_send("custom not found");
}

void on_error_on_server_task(void* arg) {
    auto* work = static_cast<server_task_call*>(arg);
    auto r = work->srv->try_on_error(status_code::not_found, send_custom_not_found);
    work->error = error_of(r);
    xSemaphoreGive(work->done);
}

/// Runs fn with server_task_work on the server task of srv. Fails the test if the work does not
/// finish within 2 s, or if the call it makes fails.
void call_on_server_task(server& srv, httpd_work_fn_t fn) {
    if (server_task_work.done == nullptr) {
        server_task_work.done = xSemaphoreCreateBinary();
    }
    TEST_ASSERT_NOT_NULL(server_task_work.done);
    server_task_work.srv = &srv;
    server_task_work.error = std::make_error_code(std::errc::io_error);
    auto queued = httpd_queue_work(srv.idf_handle(), fn, &server_task_work);
    TEST_ASSERT_EQUAL(ESP_OK, queued);

    // The work makes the call on the server task itself, so the call does not wait for itself
    bool finished = xSemaphoreTake(server_task_work.done, pdMS_TO_TICKS(2000)) == pdTRUE;
    TEST_ASSERT_TRUE(finished);
    TEST_ASSERT_FALSE(server_task_work.error);
}

} // namespace

TEST_CASE("http server unregisters a handler from server-task work outside a handler", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());
    TEST_ASSERT_TRUE(srv->try_on_get("/temp", send_hello).has_value());
    TEST_ASSERT_EQUAL_INT32(200, get_once(port, "/temp").status);

    call_on_server_task(*srv, unregister_on_server_task);

    auto after = get_once(port, "/temp");
    TEST_ASSERT_EQUAL_INT32(404, after.status);
}

TEST_CASE("http server registers an error handler from server-task work outside a handler", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    call_on_server_task(*srv, on_error_on_server_task);

    auto missing = get_once(port, "/missing");
    TEST_ASSERT_EQUAL_INT32(404, missing.status);
    TEST_ASSERT_EQUAL_STRING("custom not found", missing.body.c_str());
}

// =============================================================================
// Moving a running server
// =============================================================================

namespace {

/// What the client task of the move test did. Static, so that the client task can still write to
/// it if the test gives up waiting.
struct move_test_client {
    uint16_t port = 0;
    std::atomic<int> connections{0};
    std::atomic<int> found{0};     // expected responses to GET /moving
    std::atomic<int> not_found{0}; // expected responses to GET /missing
    std::atomic<int> failures{0};  // failed exchanges and unexpected responses
    SemaphoreHandle_t done = nullptr;
};

move_test_client move_client;

/// Sends a GET request for uri on the connected socket fd and receives the response. Returns a
/// response with a status of 0 if the exchange fails. Uses no Unity assertions, because it runs on
/// the client task.
http_test_conn::response exchange_get(int fd, std::string_view uri) {
    std::string req = "GET " + std::string(uri) + " HTTP/1.1\r\n"
                      "Host: 127.0.0.1\r\n"
                      "\r\n";
    size_t sent = 0;
    while (sent < req.size()) {
        int n = send(fd, req.data() + sent, req.size() - sent, 0);
        if (n <= 0) {
            return {};
        }
        sent += static_cast<size_t>(n);
    }

    std::string head;
    while (head.size() < 4 || head.compare(head.size() - 4, 4, "\r\n\r\n") != 0) {
        char ch;
        if (recv(fd, &ch, 1, 0) != 1) {
            return {};
        }
        head.push_back(ch);
    }
    if (!head.starts_with("HTTP/1.1 ")) {
        return {};
    }
    size_t len = 0;
    auto pos = head.find("Content-Length: ");
    if (pos != std::string::npos) {
        len = static_cast<size_t>(std::atoi(head.c_str() + pos + 16));
    }
    http_test_conn::response resp;
    resp.body.resize(len);
    size_t got = 0;
    while (got < len) {
        int n = recv(fd, resp.body.data() + got, len - got, 0);
        if (n <= 0) {
            return {};
        }
        got += static_cast<size_t>(n);
    }
    resp.status = std::atoi(head.c_str() + 9);
    return resp;
}

/// For about 1.5 s, opens a connection to move_client.port, sends GET /moving and GET /missing on
/// it, and closes it. Counts the outcomes in move_client and gives move_client.done at the end.
void move_test_client_task(void*) {
    auto& c = move_client;
    TickType_t start = xTaskGetTickCount();
    while (xTaskGetTickCount() - start < pdMS_TO_TICKS(1500)) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            c.failures.fetch_add(1);
            break;
        }
        timeval tv{.tv_sec = 5, .tv_usec = 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(c.port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            close(fd);
            c.failures.fetch_add(1);
            break;
        }
        c.connections.fetch_add(1);

        auto found = exchange_get(fd, "/moving");
        if (found.status == 200 && found.body == "moving") {
            c.found.fetch_add(1);
        } else {
            c.failures.fetch_add(1);
        }
        auto missing = exchange_get(fd, "/missing");
        if (missing.status == 404 && missing.body == "custom not found") {
            c.not_found.fetch_add(1);
        } else {
            c.failures.fetch_add(1);
        }
        close(fd);
    }
    xSemaphoreGive(c.done);
    vTaskDelete(nullptr);
}

} // namespace

// The server task runs handlers, error handlers and session callbacks while the test task moves
// the server. The test cannot prove that there is no race. A server that keeps the state that the
// server task reads in the server object itself can fail it.
TEST_CASE("http server can be moved while it serves requests", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto opened = std::make_shared<std::atomic<int>>(0);
    auto closed = std::make_shared<std::atomic<int>>(0);
    auto route_calls = std::make_shared<std::atomic<int>>(0);
    auto error_calls = std::make_shared<std::atomic<int>>(0);

    std::optional<server> a;
    std::optional<server> b;
    {
        auto srv = server::make({
            .server_port = port,
            .ctrl_port = alloc_ctrl_port(),
            .on_session_open = [opened](int sockfd) -> result<void> {
                opened->fetch_add(1);
                // Without this, each response waits about 250 ms for the client's delayed ACK
                int nodelay = 1;
                setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
                return {};
            },
            .on_session_close = [closed](int) { closed->fetch_add(1); },
        });
        TEST_ASSERT_TRUE(srv.has_value());
        a.emplace(std::move(*srv));
    }
    auto r = a->try_on_get("/moving", [route_calls](request& req) -> result<void> {
        route_calls->fetch_add(1);
        return req.try_send("moving");
    });
    TEST_ASSERT_TRUE(r.has_value());
    auto not_found = [error_calls](request& req, status_code) -> result<void> {
        error_calls->fetch_add(1);
        req.set_status(status_code::not_found);
        return req.try_send("custom not found");
    };
    auto e = a->try_on_error(status_code::not_found, std::move(not_found));
    TEST_ASSERT_TRUE(e.has_value());

    if (move_client.done == nullptr) {
        move_client.done = xSemaphoreCreateBinary();
    }
    TEST_ASSERT_NOT_NULL(move_client.done);
    move_client.port = port;
    move_client.connections.store(0);
    move_client.found.store(0);
    move_client.not_found.store(0);
    move_client.failures.store(0);
    // The client task and the server task have a higher priority than this task. They interrupt
    // this task whenever they can run, so they can run in the middle of a move.
    auto created = xTaskCreate(
        move_test_client_task, "move_client", 4096, nullptr, uxTaskPriorityGet(nullptr) + 1, nullptr
    );
    TEST_ASSERT_EQUAL(pdPASS, created);

    int moves = 0;
    bool client_done = false;
    TickType_t start = xTaskGetTickCount();
    while (!client_done && xTaskGetTickCount() - start < pdMS_TO_TICKS(10000)) {
        for (int i = 0; i < 100; ++i) {
            b.emplace(std::move(*a)); // move construction
            *a = std::move(*b);       // move assignment to the moved-from server
            b.reset();
            moves += 2;
        }
        client_done = xSemaphoreTake(move_client.done, 0) == pdTRUE;
        if (moves % 10000 == 0) {
            // Lets the idle task run
            vTaskDelay(1);
        }
    }
    TEST_ASSERT_TRUE(client_done);
    TEST_ASSERT_TRUE(moves >= 1000);

    // Session teardown is asynchronous. Wait for the close callbacks.
    int connections = move_client.connections.load();
    for (int i = 0; i < 50 && closed->load() < connections; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    TEST_ASSERT_EQUAL_INT32(0, move_client.failures.load());
    TEST_ASSERT_TRUE(connections >= 5);
    TEST_ASSERT_EQUAL_INT32(connections, move_client.found.load());
    TEST_ASSERT_EQUAL_INT32(connections, move_client.not_found.load());
    TEST_ASSERT_EQUAL_INT32(connections, route_calls->load());
    TEST_ASSERT_EQUAL_INT32(connections, error_calls->load());
    TEST_ASSERT_EQUAL_INT32(connections, opened->load());
    TEST_ASSERT_EQUAL_INT32(connections, closed->load());

    // The server still serves requests after the moves
    TEST_ASSERT_EQUAL_INT32(200, get_once(port, "/moving").status);
}

// =============================================================================
// Request path and wildcard
// =============================================================================

namespace {

/// The text that a handler sends for req.wildcard(): the value in brackets, or "none".
std::string describe_wildcard(const request& req) {
    auto w = req.wildcard();
    return w ? "[" + std::string(*w) + "]" : std::string("none");
}

} // namespace

TEST_CASE("request path excludes the query string", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/info", [](request& req) -> result<void> { return req.try_send(req.path()); });
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    auto plain = conn.get("/info");
    TEST_ASSERT_EQUAL(200, plain.status);
    TEST_ASSERT_EQUAL_STRING("/info", plain.body.c_str());

    auto query = conn.get("/info?x=1&y=2");
    TEST_ASSERT_EQUAL(200, query.status);
    TEST_ASSERT_EQUAL_STRING("/info", query.body.c_str());
}

TEST_CASE("request wildcard returns the part of the path that the route's * matched", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port(), .wildcard_uri_match = true});
    TEST_ASSERT_TRUE(srv.has_value());

    auto describe = [](request& req) -> result<void> { return req.try_send(describe_wildcard(req)); };
    auto r = srv->try_on_get("/items/*", describe);
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/opt/?*", describe);
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/rev/*?", describe);
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/plain", describe);
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/quest/?", describe);
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_error(status_code::not_found, [](request& req, status_code) -> result<void> {
        req.set_status(status_code::not_found);
        return req.try_send(describe_wildcard(req));
    });
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    auto check = [&conn](std::string_view uri, const char* expected) {
        auto resp = conn.get(uri);
        TEST_ASSERT_EQUAL(200, resp.status);
        TEST_ASSERT_EQUAL_STRING(expected, resp.body.c_str());
    };

    // "*": the path without the route's start, and without the query string
    check("/items/a/b?x=1", "[a/b]");
    check("/items/", "[]");

    // "?*" and "*?": the optional character is removed if the path has it
    check("/opt", "[]");
    check("/opt/", "[]");
    check("/opt/x", "[x]");
    check("/rev", "[]");
    check("/rev/y/z", "[y/z]");

    // A route without "*" has no wildcard part, even with "?"
    check("/plain", "none");
    check("/quest", "none");
    check("/quest/", "none");

    // An error handler called for a request that matched no route
    auto missing = conn.get("/missing/thing");
    TEST_ASSERT_EQUAL(404, missing.status);
    TEST_ASSERT_EQUAL_STRING("none", missing.body.c_str());
}

TEST_CASE("request wildcard is nullopt when the server does not match wildcards", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/star/*", [](request& req) -> result<void> {
        return req.try_send(describe_wildcard(req));
    });
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    // The "*" is an ordinary character, so only the literal path matches
    auto literal = conn.get("/star/*");
    TEST_ASSERT_EQUAL(200, literal.status);
    TEST_ASSERT_EQUAL_STRING("none", literal.body.c_str());

    auto other = conn.get("/star/abc");
    TEST_ASSERT_EQUAL(404, other.status);
}

TEST_CASE("request wildcard is valid after the handler unregisters its own route", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port(), .wildcard_uri_match = true});
    TEST_ASSERT_TRUE(srv.has_value());

    server* s = &*srv;
    // Unregisters its own route, then reads the wildcard
    auto r = srv->try_on_get("/once/*", [s](request& req) -> result<void> {
        auto u = s->try_unregister_handler(method::get, "/once/*");
        return req.try_send((u ? "" : "failed ") + describe_wildcard(req));
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto first = get_once(port, "/once/a/b?x=1");
    TEST_ASSERT_EQUAL_INT32(200, first.status);
    TEST_ASSERT_EQUAL_STRING("[a/b]", first.body.c_str());

    auto second = get_once(port, "/once/a/b");
    TEST_ASSERT_EQUAL_INT32(404, second.status);
}

// =============================================================================
// Routing
// =============================================================================

namespace {

/// A handler that sends @p text.
server::handler_type reply_with(std::string text) {
    return [text = std::move(text)](request& req) -> result<void> { return req.try_send(text); };
}

/// Registers a GET route for each of @p count paths "<prefix><i>" that sends its own path.
void add_numbered_routes(server& srv, std::string_view prefix, int count) {
    for (int i = 0; i < count; ++i) {
        auto path = std::string(prefix) + std::to_string(i);
        auto r = srv.try_on_get(path, reply_with(path));
        TEST_ASSERT_TRUE(r.has_value());
    }
}

/// Checks that each of @p count paths "<prefix><i>" answers with its own path.
void check_numbered_routes(uint16_t port, std::string_view prefix, int count) {
    http_test_conn conn{port};
    for (int i = 0; i < count; ++i) {
        auto path = std::string(prefix) + std::to_string(i);
        auto resp = conn.get(path);
        TEST_ASSERT_EQUAL_INT32(200, resp.status);
        TEST_ASSERT_EQUAL_STRING(path.c_str(), resp.body.c_str());
    }
}

} // namespace

TEST_CASE("http server serves many routes with the default config", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    add_numbered_routes(*srv, "/r/", 40);
    check_numbered_routes(port, "/r/", 40);
}

#ifdef CONFIG_HTTPD_WS_SUPPORT
TEST_CASE("http server without WebSocket routes serves HTTP routes", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({
        .server_port = port,
        .ctrl_port = alloc_ctrl_port(),
        .max_ws_routes = 0,
    });
    TEST_ASSERT_TRUE(srv.has_value());

    add_numbered_routes(*srv, "/r/", 12);
    check_numbered_routes(port, "/r/", 12);
}

TEST_CASE("http server rejects a max_ws_routes of UINT16_MAX", "[idfxx][http]") {
    ensure_event_loop();
    auto srv = server::make({
        .server_port = alloc_test_port(),
        .ctrl_port = alloc_ctrl_port(),
        .max_ws_routes = UINT16_MAX,
    });
    TEST_ASSERT_FALSE(srv.has_value());
    TEST_ASSERT_TRUE(srv.error() == idfxx::errc::invalid_arg);
}
#endif

TEST_CASE("http server answers 405 with the default response when no route takes the method", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto calls = std::make_shared<std::atomic<int>>(0);
    auto r = srv->try_on_get("/only-get", [calls](request& req) -> result<void> {
        calls->fetch_add(1);
        return req.try_send("ok");
    });
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    auto resp = conn.exchange("POST", "/only-get");
    TEST_ASSERT_EQUAL_INT32(405, resp.status);
    TEST_ASSERT_TRUE(resp.body.size() > 0);
    TEST_ASSERT_TRUE(conn.closed());
    TEST_ASSERT_EQUAL_INT32(0, calls->load());
}

TEST_CASE("http server calls the error handler for 404 and 405 from the router", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    // Each error handler records the status it is called with
    auto seen_404 = std::make_shared<std::atomic<int>>(0);
    auto seen_405 = std::make_shared<std::atomic<int>>(0);
    auto record = [](std::shared_ptr<std::atomic<int>> seen) {
        return [seen](request& req, status_code code) -> result<void> {
            seen->store(std::to_underlying(code));
            req.set_status(code);
            auto code_text = std::to_string(std::to_underlying(code));
            return req.try_send("custom " + code_text + " for " + std::string(req.path()));
        };
    };
    auto r = srv->try_on_error(status_code::not_found, record(seen_404));
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_error(status_code::method_not_allowed, record(seen_405));
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/only-get", reply_with("ok"));
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    auto wrong_method = conn.exchange("POST", "/only-get");
    TEST_ASSERT_EQUAL_INT32(405, wrong_method.status);
    TEST_ASSERT_EQUAL_STRING("custom 405 for /only-get", wrong_method.body.c_str());
    TEST_ASSERT_EQUAL_INT32(405, seen_405->load());
    TEST_ASSERT_EQUAL_INT32(0, seen_404->load());

    // The error handler succeeded, so the connection stays open
    auto unknown = conn.get("/unknown");
    TEST_ASSERT_EQUAL_INT32(404, unknown.status);
    TEST_ASSERT_EQUAL_STRING("custom 404 for /unknown", unknown.body.c_str());
    TEST_ASSERT_EQUAL_INT32(404, seen_404->load());

    auto ok = conn.get("/only-get");
    TEST_ASSERT_EQUAL_INT32(200, ok.status);
    TEST_ASSERT_EQUAL_STRING("ok", ok.body.c_str());
}

TEST_CASE("http server sends a request to the first registered route that matches it", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({
        .server_port = port,
        .ctrl_port = alloc_ctrl_port(),
        .wildcard_uri_match = true,
    });
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/a/b", reply_with("exact"));
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/a/*", reply_with("wildcard"));
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    auto exact = conn.get("/a/b");
    TEST_ASSERT_EQUAL_INT32(200, exact.status);
    TEST_ASSERT_EQUAL_STRING("exact", exact.body.c_str());
    auto other = conn.get("/a/c");
    TEST_ASSERT_EQUAL_INT32(200, other.status);
    TEST_ASSERT_EQUAL_STRING("wildcard", other.body.c_str());

    r = srv->try_unregister_handler(method::get, "/a/b");
    TEST_ASSERT_TRUE(r.has_value());
    auto after = conn.get("/a/b");
    TEST_ASSERT_EQUAL_INT32(200, after.status);
    TEST_ASSERT_EQUAL_STRING("wildcard", after.body.c_str());

    // The route is no longer registered
    r = srv->try_unregister_handler(method::get, "/a/b");
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::errc::not_found);
}

TEST_CASE("http server unregisters a route that on_any registered", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/x", reply_with("get"));
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_any("/x", reply_with("any"));
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    auto post = conn.exchange("POST", "/x");
    TEST_ASSERT_EQUAL_INT32(200, post.status);
    TEST_ASSERT_EQUAL_STRING("any", post.body.c_str());

    // A method does not name the route that on_any registered
    r = srv->try_unregister_handler(method::post, "/x");
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::errc::not_found);

    r = srv->try_unregister_any("/x");
    TEST_ASSERT_TRUE(r.has_value());
    auto post_after = conn.exchange("POST", "/x");
    TEST_ASSERT_EQUAL_INT32(405, post_after.status);
    // The default 405 response closes the connection
    http_test_conn conn2{port};
    auto get_after = conn2.get("/x");
    TEST_ASSERT_EQUAL_INT32(200, get_after.status);
    TEST_ASSERT_EQUAL_STRING("get", get_after.body.c_str());

    // The GET route is not an on_any route, and the on_any route is gone
    r = srv->try_unregister_any("/x");
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::errc::not_found);
}

TEST_CASE("http server rejects a route that an existing route for its method matches", "[idfxx][http]") {
    ensure_event_loop();
    auto srv = server::make({
        .server_port = alloc_test_port(),
        .ctrl_port = alloc_ctrl_port(),
        .wildcard_uri_match = true,
    });
    TEST_ASSERT_TRUE(srv.has_value());

    // "/a/*" matches the path "/a/b"
    auto r = srv->try_on_get("/a/*", reply_with("wildcard"));
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/a/b", reply_with("exact"));
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == server::errc::handler_exists);

    // A route for any method matches a route for one method with the same URI
    r = srv->try_on_any("/x", reply_with("any"));
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/x", reply_with("get"));
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == server::errc::handler_exists);
}

TEST_CASE("http server accepts routes with the same URI and other methods", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    // A route for any method after a route for GET with the same URI takes the other methods
    auto r = srv->try_on_get("/x", reply_with("get x"));
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_any("/x", reply_with("any x"));
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/y", reply_with("get y"));
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_post("/y", reply_with("post y"));
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    auto check = [&conn](std::string_view m, std::string_view uri, const char* expected) {
        auto resp = conn.exchange(m, uri);
        TEST_ASSERT_EQUAL_INT32(200, resp.status);
        TEST_ASSERT_EQUAL_STRING(expected, resp.body.c_str());
    };
    check("GET", "/x", "get x");
    check("POST", "/x", "any x");
    check("PUT", "/x", "any x");
    check("GET", "/y", "get y");
    check("POST", "/y", "post y");
}

TEST_CASE("http server rejects a route with an empty URI", "[idfxx][http]") {
    ensure_event_loop();
    auto srv = server::make({.server_port = alloc_test_port(), .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("", reply_with("empty"));
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::errc::invalid_arg);
    r = srv->try_on(method::post, "", reply_with("empty"));
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::errc::invalid_arg);
    r = srv->try_on_any("", reply_with("empty"));
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::errc::invalid_arg);
#ifdef CONFIG_HTTPD_WS_SUPPORT
    r = srv->try_on_ws("", reply_with("empty"));
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::errc::invalid_arg);
#endif
}

// =============================================================================
// Exceptions thrown by callbacks
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS

namespace {

/// Checks that the server still serves requests, on a new connection.
void assert_serves_ok(uint16_t port) {
    http_test_conn conn(port);
    auto resp = conn.get("/ok");
    TEST_ASSERT_EQUAL(200, resp.status);
    TEST_ASSERT_EQUAL_STRING("ok", resp.body.c_str());
}

/// Sends a GET request on a new connection and checks that the server closes
/// it without sending a response.
void assert_closed_without_response(uint16_t port, std::string_view uri) {
    http_test_conn conn(port);
    // The server may already have closed the connection, so the send may fail
    (void)conn.send_get(uri);
    TEST_ASSERT_TRUE(conn.closed());
}

} // namespace

TEST_CASE("http server closes the connection when a handler throws std::system_error", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto calls = std::make_shared<std::atomic<int>>(0);
    auto r = srv->try_on_get("/throw", [calls](request&) -> result<void> {
        calls->fetch_add(1);
        throw std::system_error(make_error_code(idfxx::errc::invalid_state));
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/ok", [](request& req) -> result<void> { return req.try_send("ok"); });
    TEST_ASSERT_TRUE(r.has_value());

    assert_closed_without_response(port, "/throw");
    TEST_ASSERT_EQUAL(1, calls->load());

    assert_serves_ok(port);
}

TEST_CASE("http server closes the connection when a handler throws another exception", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/throw", [](request&) -> result<void> { throw std::runtime_error("boom"); });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/throw-int", [](request&) -> result<void> { throw 42; });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/ok", [](request& req) -> result<void> { return req.try_send("ok"); });
    TEST_ASSERT_TRUE(r.has_value());

    assert_closed_without_response(port, "/throw");
    assert_closed_without_response(port, "/throw-int");

    assert_serves_ok(port);
}

TEST_CASE("http server closes the connection when an error handler throws", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto calls = std::make_shared<std::atomic<int>>(0);
    auto r = srv->try_on_error(status_code::not_found, [calls](request&, status_code) -> result<void> {
        calls->fetch_add(1);
        throw std::runtime_error("boom");
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/dispatch", [](request& req) -> result<void> {
        return req.try_handle_error(status_code::not_found);
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/ok", [](request& req) -> result<void> { return req.try_send("ok"); });
    TEST_ASSERT_TRUE(r.has_value());

    // One error detected by the server, and one reported by a handler with try_handle_error()
    assert_closed_without_response(port, "/missing");
    assert_closed_without_response(port, "/dispatch");
    TEST_ASSERT_EQUAL(2, calls->load());

    assert_serves_ok(port);
}

TEST_CASE("http server rejects a session when the open handler throws", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto calls = std::make_shared<std::atomic<int>>(0);
    // Throws for the first two sessions, then accepts
    auto srv = server::make({
        .server_port = port,
        .ctrl_port = alloc_ctrl_port(),
        .on_session_open = [calls](int) -> result<void> {
            int n = calls->fetch_add(1);
            if (n == 0) {
                throw std::runtime_error("boom");
            }
            if (n == 1) {
                throw std::system_error(make_error_code(idfxx::errc::invalid_state));
            }
            return {};
        },
    });
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/ok", [](request& req) -> result<void> { return req.try_send("ok"); });
    TEST_ASSERT_TRUE(r.has_value());

    assert_closed_without_response(port, "/ok");
    assert_closed_without_response(port, "/ok");

    assert_serves_ok(port);
    TEST_ASSERT_EQUAL(3, calls->load());
}

TEST_CASE("request send_error sends an error response for a status_code or an int", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/conflict", [](request& req) -> result<void> {
        req.send_error(status_code::conflict, "taken");
        return {};
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/int-conflict", [](request& req) -> result<void> {
        req.send_error(409);
        return {};
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_get("/forbidden", [](request& req) -> result<void> {
        req.send_error(status_code::forbidden, "nope");
        return {};
    });
    TEST_ASSERT_TRUE(r.has_value());

    auto conflict = get_once(port, "/conflict");
    TEST_ASSERT_EQUAL_STRING("409 Conflict", conflict.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("taken", conflict.body.c_str());

    auto int_conflict = get_once(port, "/int-conflict");
    TEST_ASSERT_EQUAL_STRING("409 Conflict", int_conflict.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("", int_conflict.body.c_str());

    auto forbidden = get_once(port, "/forbidden");
    TEST_ASSERT_EQUAL_STRING("403 Forbidden", forbidden.status_line.c_str());
    TEST_ASSERT_EQUAL_STRING("nope", forbidden.body.c_str());
}

#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

// =============================================================================
// WebSocket (over a raw loopback socket)
// =============================================================================

// ESP-IDF 5.5 also passes the upgrade request itself to the WebSocket handler,
// which these tests don't account for.
#if defined(CONFIG_HTTPD_WS_SUPPORT) && ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)

namespace {

/// Minimal WebSocket client over a loopback TCP socket.
class ws_test_client {
public:
    enum class recv_status { frame, closed, timeout };

    struct frame {
        uint8_t opcode = 0;
        std::vector<uint8_t> payload;
    };

    /// Masking key used for every frame sent.
    static constexpr std::array<uint8_t, 4> mask = {0x12, 0x34, 0x56, 0x78};

    /// Connects and completes the WebSocket handshake for @p path.
    explicit ws_test_client(uint16_t port, std::string_view path = "/ws") {
        _fd = socket(AF_INET, SOCK_STREAM, 0);
        TEST_ASSERT_TRUE(_fd >= 0);

        timeval tv{.tv_sec = 5, .tv_usec = 0};
        setsockopt(_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        TEST_ASSERT_EQUAL(0, connect(_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)));

        std::string handshake = "GET " + std::string(path) + " HTTP/1.1\r\n"
                                "Host: 127.0.0.1\r\n"
                                "Upgrade: websocket\r\n"
                                "Connection: Upgrade\r\n"
                                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                "Sec-WebSocket-Version: 13\r\n"
                                "\r\n";
        send_all(reinterpret_cast<const uint8_t*>(handshake.data()), handshake.size());

        // Read the upgrade response one byte at a time so no frame data is consumed
        std::string response;
        while (response.size() < 4 || response.compare(response.size() - 4, 4, "\r\n\r\n") != 0) {
            char ch;
            int n = recv(_fd, &ch, 1, 0);
            TEST_ASSERT_EQUAL(1, n);
            response.push_back(ch);
        }
        TEST_ASSERT_TRUE(response.starts_with("HTTP/1.1 101"));
    }

    ~ws_test_client() {
        if (_fd >= 0) {
            close(_fd);
        }
    }

    ws_test_client(const ws_test_client&) = delete;
    ws_test_client& operator=(const ws_test_client&) = delete;

    /// Sends a single masked frame with the FIN flag set.
    void send_frame(uint8_t opcode, std::span<const uint8_t> payload) {
        auto out = encode_frame(opcode, payload);
        send_all(out.data(), out.size());
    }

    /// Encodes a single masked frame with the FIN flag set.
    static std::vector<uint8_t> encode_frame(uint8_t opcode, std::span<const uint8_t> payload) {
        std::vector<uint8_t> out;
        out.push_back(0x80 | opcode);
        if (payload.size() < 126) {
            out.push_back(0x80 | static_cast<uint8_t>(payload.size()));
        } else {
            out.push_back(0x80 | 126);
            out.push_back(static_cast<uint8_t>(payload.size() >> 8));
            out.push_back(static_cast<uint8_t>(payload.size() & 0xff));
        }
        out.insert(out.end(), mask.begin(), mask.end());
        for (size_t i = 0; i < payload.size(); ++i) {
            out.push_back(payload[i] ^ mask[i % 4]);
        }
        return out;
    }

    /// Sends bytes as they are, e.g. a truncated frame.
    void send_raw(std::span<const uint8_t> data) { send_all(data.data(), data.size()); }

    void send_text(std::string_view text) {
        send_frame(0x1, std::span<const uint8_t>{reinterpret_cast<const uint8_t*>(text.data()), text.size()});
    }

    /// Receives one unmasked frame from the server.
    recv_status recv_frame(frame& f) {
        std::array<uint8_t, 2> hdr;
        auto st = recv_exact(hdr.data(), hdr.size());
        if (st != recv_status::frame) {
            return st;
        }
        f.opcode = hdr[0] & 0x0f;
        size_t len = hdr[1] & 0x7f;
        if (len == 126) {
            std::array<uint8_t, 2> ext;
            st = recv_exact(ext.data(), ext.size());
            if (st != recv_status::frame) {
                return st;
            }
            len = (static_cast<size_t>(ext[0]) << 8) | ext[1];
        }
        f.payload.resize(len);
        return recv_exact(f.payload.data(), len);
    }

    /// Receives one text frame and returns its payload.
    std::string recv_text() {
        frame f;
        TEST_ASSERT_TRUE(recv_frame(f) == recv_status::frame);
        TEST_ASSERT_EQUAL(0x1, f.opcode);
        return std::string(f.payload.begin(), f.payload.end());
    }

private:
    void send_all(const uint8_t* data, size_t len) {
        while (len > 0) {
            int n = send(_fd, data, len, 0);
            TEST_ASSERT_TRUE(n > 0);
            data += n;
            len -= static_cast<size_t>(n);
        }
    }

    recv_status recv_exact(uint8_t* data, size_t len) {
        while (len > 0) {
            int n = recv(_fd, data, len, 0);
            if (n == 0) {
                return recv_status::closed;
            }
            if (n < 0) {
                return (errno == EAGAIN || errno == EWOULDBLOCK) ? recv_status::timeout : recv_status::closed;
            }
            data += n;
            len -= static_cast<size_t>(n);
        }
        return recv_status::frame;
    }

    int _fd = -1;
};

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
std::vector<uint8_t> make_pattern(size_t len) {
    std::vector<uint8_t> v(len);
    for (size_t i = 0; i < len; ++i) {
        v[i] = static_cast<uint8_t>((i * 7 + 3) & 0xff);
    }
    return v;
}
#endif

result<server> make_ws_server(uint16_t port, server::handler_type handler) {
    auto srv = server::make({.stack_size = 6144, .server_port = port, .ctrl_port = alloc_ctrl_port()});
    if (!srv) {
        return srv;
    }
    auto r = srv->try_on_ws("/ws", std::move(handler));
    if (!r) {
        return idfxx::error(r.error());
    }
    return srv;
}

/// Returns the bytes of @p bytes as a string.
std::string as_text(idfxx::byte_view bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

/// Returns a payload that, once masked by ws_test_client, appears on the wire
/// as @p wire. Lets a test place arbitrary bytes, such as a complete frame,
/// inside a frame's payload as they will be seen by the server.
std::vector<uint8_t> payload_for_wire(std::span<const uint8_t> wire) {
    std::vector<uint8_t> payload;
    for (size_t i = 0; i < wire.size(); ++i) {
        payload.push_back(wire[i] ^ ws_test_client::mask[i % 4]);
    }
    return payload;
}

} // namespace

TEST_CASE("request path and wildcard are empty and nullopt for a WebSocket frame", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make(
        {.stack_size = 6144, .server_port = port, .ctrl_port = alloc_ctrl_port(), .wildcard_uri_match = true}
    );
    TEST_ASSERT_TRUE(srv.has_value());
    // The handshake for /ws matches the route. The frames that follow have an empty URI, which
    // "/?*" would also match.
    auto r = srv->try_on_ws("/?*", [](request& req) -> result<void> {
        std::array<uint8_t, 64> buf;
        auto f = req.try_ws_recv(buf);
        if (!f) return idfxx::error(f.error());
        return req.try_ws_send_text("path=[" + std::string(req.path()) + "] " + describe_wildcard(req));
    });
    TEST_ASSERT_TRUE(r.has_value());

    ws_test_client ws{port};
    ws.send_text("hi");
    TEST_ASSERT_EQUAL_STRING("path=[] none", ws.recv_text().c_str());
}

TEST_CASE("ws_recv keeps the connection in sync after an empty frame", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    // Replies with the payload length and the payload
    auto srv = make_ws_server(port, [](request& req) -> result<void> {
        std::array<uint8_t, 64> buf;
        auto f = req.try_ws_recv(buf);
        if (!f) return idfxx::error(f.error());
        return req.try_ws_send_text(
            "len=" + std::to_string(f->data.size()) + ":" + as_text(f->data)
        );
    });
    TEST_ASSERT_TRUE(srv.has_value());

    ws_test_client ws{port};

    ws.send_text("");
    TEST_ASSERT_EQUAL_STRING("len=0:", ws.recv_text().c_str());
    ws.send_text("hi");
    TEST_ASSERT_EQUAL_STRING("len=2:hi", ws.recv_text().c_str());
}

TEST_CASE("ws_recv closes the connection after a frame larger than its buffer", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto calls = std::make_shared<std::atomic<int>>(0);
    auto too_large = std::make_shared<std::atomic<int>>(0);
    // Ignores a receive error and reports success
    auto srv = make_ws_server(port, [calls, too_large](request& req) -> result<void> {
        calls->fetch_add(1);
        std::array<uint8_t, 16> buf;
        auto f = req.try_ws_recv(buf);
        if (!f && f.error() == idfxx::errc::invalid_size) {
            too_large->fetch_add(1);
        }
        return {};
    });
    TEST_ASSERT_TRUE(srv.has_value());

    ws_test_client ws{port};

    // The payload is crafted to appear on the wire as a complete masked text
    // frame. If the connection were kept, httpd would parse the unread payload
    // as the next frame and call the handler again.
    std::string_view smuggled = "smuggled-frame-text";
    auto inner = ws_test_client::encode_frame(
        0x1, std::span<const uint8_t>{reinterpret_cast<const uint8_t*>(smuggled.data()), smuggled.size()}
    );
    ws.send_frame(0x2, payload_for_wire(inner));

    ws_test_client::frame f;
    TEST_ASSERT_TRUE(ws.recv_frame(f) == ws_test_client::recv_status::closed);
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(1, calls->load());
    TEST_ASSERT_EQUAL(1, too_large->load());
}

TEST_CASE("http server closes an open WebSocket session of an unregistered route", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto calls = std::make_shared<std::atomic<int>>(0);
    // Echoes each text frame
    auto srv = make_ws_server(port, [calls](request& req) -> result<void> {
        calls->fetch_add(1);
        std::array<uint8_t, 64> buf;
        auto f = req.try_ws_recv(buf);
        if (!f) return idfxx::error(f.error());
        return req.try_ws_send_text(as_text(f->data));
    });
    TEST_ASSERT_TRUE(srv.has_value());

    ws_test_client ws{port};
    // A round trip shows that the session is open
    ws.send_text("hi");
    TEST_ASSERT_EQUAL_STRING("hi", ws.recv_text().c_str());
    TEST_ASSERT_EQUAL_INT32(1, calls->load());

    auto r = srv->try_unregister_handler(method::get, "/ws");
    TEST_ASSERT_TRUE(r.has_value());
    // The server destroyed the handler, and with it the handler's copy of calls
    TEST_ASSERT_EQUAL_INT32(1, static_cast<int32_t>(calls.use_count()));

    // The session still reaches the route. The server closes it without calling the handler.
    ws.send_text("again");
    ws_test_client::frame f;
    TEST_ASSERT_TRUE(ws.recv_frame(f) == ws_test_client::recv_status::closed);
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL_INT32(1, calls->load());
}

TEST_CASE("http server keeps a WebSocket handler that unregisters its own route valid until it returns", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({.stack_size = 6144, .server_port = port, .ctrl_port = alloc_ctrl_port()});
    TEST_ASSERT_TRUE(srv.has_value());

    auto token = std::make_shared<int>(42);
    std::weak_ptr<int> weak = token;
    auto expired_inside = std::make_shared<std::atomic<int>>(-1);
    auto calls = std::make_shared<std::atomic<int>>(0);
    server* s = &*srv;
    // Unregisters its own route on the first frame, then uses its captures
    auto r = srv->try_on_ws("/ws", [s, token = std::move(token), weak, expired_inside, calls](request& req) -> result<void> {
        calls->fetch_add(1);
        std::array<uint8_t, 64> buf;
        auto f = req.try_ws_recv(buf);
        if (!f) return idfxx::error(f.error());
        auto u = s->try_unregister_handler(method::get, "/ws");
        expired_inside->store(weak.expired() ? 1 : 0);
        return req.try_ws_send_text((u ? "value=" : "failed=") + std::to_string(*token));
    });
    TEST_ASSERT_TRUE(r.has_value());

    ws_test_client ws{port};
    ws.send_text("hi");
    TEST_ASSERT_EQUAL_STRING("value=42", ws.recv_text().c_str());
    TEST_ASSERT_EQUAL_INT32(0, expired_inside->load());

    // The server destroys the handler once the call returns
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_TRUE(weak.expired());

    // The next frame closes the session without calling the handler
    ws.send_text("again");
    ws_test_client::frame f;
    TEST_ASSERT_TRUE(ws.recv_frame(f) == ws_test_client::recv_status::closed);
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL_INT32(1, calls->load());
}

TEST_CASE("http server registers a WebSocket route again after unregistering it without open sessions", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = make_ws_server(port, [](request& req) -> result<void> { return req.try_ws_send_text("old"); });
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_unregister_handler(method::get, "/ws");
    TEST_ASSERT_TRUE(r.has_value());
    // Replies with "new:" and the payload
    r = srv->try_on_ws("/ws", [](request& req) -> result<void> {
        std::array<uint8_t, 64> buf;
        auto f = req.try_ws_recv(buf);
        if (!f) return idfxx::error(f.error());
        return req.try_ws_send_text("new:" + as_text(f->data));
    });
    TEST_ASSERT_TRUE(r.has_value());

    ws_test_client ws{port};
    ws.send_text("hi");
    TEST_ASSERT_EQUAL_STRING("new:hi", ws.recv_text().c_str());
    ws.send_text("again");
    TEST_ASSERT_EQUAL_STRING("new:again", ws.recv_text().c_str());
}

namespace {

/// A WebSocket handler that replies to each text frame with @p prefix and the payload.
server::handler_type ws_echo(std::string prefix) {
    return [prefix = std::move(prefix)](request& req) -> result<void> {
        std::array<uint8_t, 64> buf;
        auto f = req.try_ws_recv(buf);
        if (!f) return idfxx::error(f.error());
        return req.try_ws_send_text(prefix + as_text(f->data));
    };
}

} // namespace

TEST_CASE("http server answers 405 to a POST to a path that only a WebSocket route has", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = make_ws_server(port, ws_echo(""));
    TEST_ASSERT_TRUE(srv.has_value());

    http_test_conn conn{port};
    auto resp = conn.exchange("POST", "/ws");
    TEST_ASSERT_EQUAL_INT32(405, resp.status);
}

TEST_CASE("http server rejects a WebSocket route past max_ws_routes", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({
        .stack_size = 6144,
        .server_port = port,
        .ctrl_port = alloc_ctrl_port(),
        .max_ws_routes = 1,
    });
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_ws("/ws", ws_echo("first:"));
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_ws("/ws2", ws_echo("second:"));
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == server::errc::handlers_full);

    // HTTP routes do not use WebSocket slots
    add_numbered_routes(*srv, "/r/", 10);
    check_numbered_routes(port, "/r/", 10);

    // Unregistering the WebSocket route frees its slot
    r = srv->try_unregister_handler(method::get, "/ws");
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_ws("/ws2", ws_echo("second:"));
    TEST_ASSERT_TRUE(r.has_value());

    ws_test_client ws{port, "/ws2"};
    ws.send_text("hi");
    TEST_ASSERT_EQUAL_STRING("second:hi", ws.recv_text().c_str());
    check_numbered_routes(port, "/r/", 10);
}

namespace {

esp_err_t raw_handler(httpd_req_t* req) {
    return httpd_resp_send(req, "raw", HTTPD_RESP_USE_STRLEN);
}

} // namespace

TEST_CASE("http server registers a WebSocket route from within a route handler", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({
        .stack_size = 6144,
        .server_port = port,
        .ctrl_port = alloc_ctrl_port(),
    });
    TEST_ASSERT_TRUE(srv.has_value());

    server* s = &*srv;
    auto r = srv->try_on_get("/add-ws", [s](request& req) -> result<void> {
        if (auto res = s->try_on_ws("/ws", ws_echo("echo:")); !res) {
            return idfxx::error(res.error());
        }
        return req.try_send("added");
    });
    TEST_ASSERT_TRUE(r.has_value());
    add_numbered_routes(*srv, "/r/", 3);

    http_test_conn conn{port};
    auto resp = conn.get("/add-ws");
    TEST_ASSERT_EQUAL_INT32(200, resp.status);
    TEST_ASSERT_EQUAL_STRING("added", resp.body.c_str());

    // The connection that made the request keeps working, and so do the other routes
    TEST_ASSERT_EQUAL_INT32(200, conn.get("/r/0").status);
    check_numbered_routes(port, "/r/", 3);
    ws_test_client ws{port, "/ws"};
    ws.send_text("hi");
    TEST_ASSERT_EQUAL_STRING("echo:hi", ws.recv_text().c_str());
}

TEST_CASE("http server rejects a route registered directly through idf_handle", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({
        .stack_size = 6144,
        .server_port = port,
        .ctrl_port = alloc_ctrl_port(),
        .max_ws_routes = 1,
    });
    TEST_ASSERT_TRUE(srv.has_value());
    add_numbered_routes(*srv, "/r/", 3);

    // A route handler runs on the server task, where httpd's table may be changed
    auto handle = srv->idf_handle();
    auto r = srv->try_on_get("/raw-register", [handle](request& req) -> result<void> {
        httpd_uri_t uri_def{};
        uri_def.uri = "/raw";
        uri_def.method = HTTP_GET;
        uri_def.handler = raw_handler;
        return req.try_send(esp_err_to_name(httpd_register_uri_handler(handle, &uri_def)));
    });
    TEST_ASSERT_TRUE(r.has_value());
    http_test_conn conn{port};
    auto raw = conn.get("/raw-register");
    TEST_ASSERT_EQUAL_INT32(200, raw.status);
    TEST_ASSERT_EQUAL_STRING("ESP_ERR_HTTPD_HANDLER_EXISTS", raw.body.c_str());

    // The WebSocket slot is still free, and the server still routes requests
    r = srv->try_on_ws("/ws", ws_echo("echo:"));
    TEST_ASSERT_TRUE(r.has_value());
    check_numbered_routes(port, "/r/", 3);
    TEST_ASSERT_EQUAL_INT32(404, fetch(port, "/raw").status);
    ws_test_client ws{port, "/ws"};
    ws.send_text("hi");
    TEST_ASSERT_EQUAL_STRING("echo:hi", ws.recv_text().c_str());
}

TEST_CASE("http server serves a WebSocket route registered between HTTP routes", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({
        .stack_size = 6144,
        .server_port = port,
        .ctrl_port = alloc_ctrl_port(),
    });
    TEST_ASSERT_TRUE(srv.has_value());

    add_numbered_routes(*srv, "/before/", 5);
    auto r = srv->try_on_ws("/ws", ws_echo("echo:"));
    TEST_ASSERT_TRUE(r.has_value());
    add_numbered_routes(*srv, "/after/", 5);

    ws_test_client ws{port};
    ws.send_text("hi");
    TEST_ASSERT_EQUAL_STRING("echo:hi", ws.recv_text().c_str());

    check_numbered_routes(port, "/before/", 5);
    check_numbered_routes(port, "/after/", 5);

    // The session stays open while the server answers HTTP requests
    ws.send_text("again");
    TEST_ASSERT_EQUAL_STRING("echo:again", ws.recv_text().c_str());
}

TEST_CASE("http server sends a request to an HTTP route registered before a WebSocket route that matches it", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto srv = server::make({
        .stack_size = 6144,
        .server_port = port,
        .ctrl_port = alloc_ctrl_port(),
        .wildcard_uri_match = true,
    });
    TEST_ASSERT_TRUE(srv.has_value());

    auto r = srv->try_on_get("/ws/a", reply_with("plain"));
    TEST_ASSERT_TRUE(r.has_value());
    r = srv->try_on_ws("/ws/*", ws_echo("echo:"));
    TEST_ASSERT_TRUE(r.has_value());

    http_test_conn conn{port};
    auto plain = conn.get("/ws/a");
    TEST_ASSERT_EQUAL_INT32(200, plain.status);
    TEST_ASSERT_EQUAL_STRING("plain", plain.body.c_str());

    ws_test_client ws{port, "/ws/b"};
    ws.send_text("hi");
    TEST_ASSERT_EQUAL_STRING("echo:hi", ws.recv_text().c_str());
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)

TEST_CASE("ws_frame_reader reads a frame larger than its buffer in parts", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    // Replies with a summary of the frame, then echoes the reassembled payload
    auto srv = make_ws_server(port, [](request& req) -> result<void> {
        auto rd = req.try_ws_recv_begin();
        if (!rd) return idfxx::error(rd.error());

        bool ok = true;
        std::array<std::byte, 64> buf;
        if (rd->remaining() > 0) {
            auto e = rd->try_read(idfxx::byte_span{});
            ok = ok && !e && e.error() == idfxx::errc::invalid_arg;
        }
        std::vector<std::byte> payload;
        int parts = 0;
        while (rd->remaining() > 0) {
            size_t expect = std::min(buf.size(), rd->remaining());
            auto part = rd->try_read(buf);
            if (!part) return idfxx::error(part.error());
            ok = ok && part->size() == expect && part->data() == buf.data();
            payload.insert(payload.end(), part->begin(), part->end());
            ++parts;
        }
        auto tail = rd->try_read(buf);
        ok = ok && tail && tail->empty() && payload.size() == rd->size();

        std::string summary = "t=" + std::to_string(std::to_underlying(rd->type())) +
            " f=" + std::to_string(rd->final()) + " n=" + std::to_string(rd->size()) +
            " p=" + std::to_string(parts) + " ok=" + std::to_string(ok);
        auto s = req.try_ws_send_text(summary);
        if (!s) return s;
        return req.try_ws_send_binary(payload);
    });
    TEST_ASSERT_TRUE(srv.has_value());

    ws_test_client ws{port};

    // 1000 bytes read through a 64-byte buffer: 15 full parts and one of 40
    auto big = make_pattern(1000);
    ws.send_frame(0x2, big);
    TEST_ASSERT_EQUAL_STRING("t=2 f=1 n=1000 p=16 ok=1", ws.recv_text().c_str());
    ws_test_client::frame echo;
    TEST_ASSERT_TRUE(ws.recv_frame(echo) == ws_test_client::recv_status::frame);
    TEST_ASSERT_EQUAL(0x2, echo.opcode);
    TEST_ASSERT_EQUAL(big.size(), echo.payload.size());
    TEST_ASSERT_TRUE(echo.payload == big);

    // An empty frame has nothing to read, and reading it receives nothing from the connection
    ws.send_text("");
    TEST_ASSERT_EQUAL_STRING("t=1 f=1 n=0 p=0 ok=1", ws.recv_text().c_str());
    TEST_ASSERT_TRUE(ws.recv_frame(echo) == ws_test_client::recv_status::frame);
    TEST_ASSERT_EQUAL(0, echo.payload.size());

    // The connection stays in sync for later frames
    ws.send_text("hi");
    TEST_ASSERT_EQUAL_STRING("t=1 f=1 n=2 p=1 ok=1", ws.recv_text().c_str());
    TEST_ASSERT_TRUE(ws.recv_frame(echo) == ws_test_client::recv_status::frame);
    TEST_ASSERT_EQUAL_STRING("hi", std::string(echo.payload.begin(), echo.payload.end()).c_str());
}

TEST_CASE("ws_frame_reader skip discards the rest of a frame", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    // Reads the first 10 bytes of long frames and skips the rest; echoes short frames
    auto srv = make_ws_server(port, [](request& req) -> result<void> {
        auto begun = req.try_ws_recv_begin();
        if (!begun) return idfxx::error(begun.error());
        // Use the reader after a move: the moved-from reader must not affect the connection
        auto rd = std::move(*begun);

        // A frame can only be begun once per handler invocation
        auto again = req.try_ws_recv_begin();
        if (again || again.error() != idfxx::errc::invalid_state) {
            return req.try_ws_send_text("begin-twice");
        }

        std::array<uint8_t, 16> buf;
        if (rd.size() > buf.size()) {
            auto head = rd.try_read({buf.data(), 10});
            if (!head) return idfxx::error(head.error());
            auto sk = rd.try_skip();
            if (!sk) return sk;
            // Skipping again once everything is consumed does nothing
            auto sk2 = rd.try_skip();
            if (!sk2) return sk2;
            std::string reply = "skip:" + as_text(*head) + ":" + std::to_string(rd.remaining());
            return req.try_ws_send_text(reply);
        }
        auto part = rd.try_read(buf);
        if (!part) return idfxx::error(part.error());
        return req.try_ws_send_text("echo:" + as_text(*part));
    });
    TEST_ASSERT_TRUE(srv.has_value());

    ws_test_client ws{port};

    std::string long_text;
    for (int i = 0; i < 300; ++i) {
        long_text.push_back(static_cast<char>('a' + i % 26));
    }
    ws.send_text(long_text);
    TEST_ASSERT_EQUAL_STRING("skip:abcdefghij:0", ws.recv_text().c_str());

    ws.send_text("next");
    TEST_ASSERT_EQUAL_STRING("echo:next", ws.recv_text().c_str());
}

TEST_CASE("ws handler leaving frame payload unread closes the connection", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto calls = std::make_shared<std::atomic<int>>(0);
    // Reads only part of the payload and reports success
    auto srv = make_ws_server(port, [calls](request& req) -> result<void> {
        calls->fetch_add(1);
        auto rd = req.try_ws_recv_begin();
        if (!rd) return idfxx::error(rd.error());
        std::array<uint8_t, 10> buf;
        auto part = rd->try_read(buf);
        if (!part) return idfxx::error(part.error());
        return {};
    });
    TEST_ASSERT_TRUE(srv.has_value());

    ws_test_client ws{port};

    // The handler reads only the first 10 payload bytes. The rest is crafted so
    // that, on the wire, it is a complete masked text frame. If the connection
    // were kept, httpd would parse it as the next frame and call the handler
    // again, and the connection would stay open.
    std::string_view smuggled = "smuggled";
    auto inner = ws_test_client::encode_frame(
        0x1, std::span<const uint8_t>{reinterpret_cast<const uint8_t*>(smuggled.data()), smuggled.size()}
    );
    std::vector<uint8_t> payload(10, 'x');
    for (size_t i = 0; i < inner.size(); ++i) {
        payload.push_back(inner[i] ^ ws_test_client::mask[(payload.size()) % 4]);
    }
    ws.send_frame(0x2, payload);

    ws_test_client::frame f;
    TEST_ASSERT_TRUE(ws.recv_frame(f) == ws_test_client::recv_status::closed);
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(1, calls->load());
}

/// Creates a server whose WebSocket handler reads each frame with a
/// ws_frame_reader, counts receive failures, and reports success regardless.
static result<server> make_failure_server(uint16_t port, std::shared_ptr<std::atomic<int>> failures) {
    auto srv = server::make({
        .stack_size = 6144,
        .server_port = port,
        .ctrl_port = alloc_ctrl_port(),
        .recv_wait_timeout = std::chrono::seconds{1},
    });
    if (!srv) {
        return srv;
    }
    auto r = srv->try_on_ws("/ws", [failures](request& req) -> result<void> {
        auto rd = req.try_ws_recv_begin();
        if (!rd) {
            failures->fetch_add(1);
            return {};
        }
        std::array<uint8_t, 64> buf;
        while (rd->remaining() > 0) {
            auto part = rd->try_read(buf);
            if (!part) {
                failures->fetch_add(1);
                // A failed reader stays unusable
                auto again = rd->try_skip();
                if (again || again.error() != idfxx::errc::invalid_state) {
                    failures->fetch_add(100);
                }
                return {};
            }
        }
        return {};
    });
    if (!r) {
        return idfxx::error(r.error());
    }
    return srv;
}

TEST_CASE("ws_frame_reader read failure closes the connection", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto failures = std::make_shared<std::atomic<int>>(0);
    auto srv = make_failure_server(port, failures);
    TEST_ASSERT_TRUE(srv.has_value());

    ws_test_client ws{port};

    // Send the header and only part of the payload, then send nothing more. The read
    // times out on the server, leaving the position in the frame unknown. If
    // the connection were kept, the client would see no close before its own
    // receive timeout.
    auto bytes = ws_test_client::encode_frame(0x2, make_pattern(300));
    ws.send_raw(std::span<const uint8_t>{bytes.data(), 4 + 4 + 20});

    ws_test_client::frame f;
    TEST_ASSERT_TRUE(ws.recv_frame(f) == ws_test_client::recv_status::closed);
    TEST_ASSERT_EQUAL(1, failures->load());
}

TEST_CASE("ws_recv_begin failure closes the connection", "[idfxx][http]") {
    ensure_event_loop();
    auto port = alloc_test_port();
    auto failures = std::make_shared<std::atomic<int>>(0);
    auto srv = make_failure_server(port, failures);
    TEST_ASSERT_TRUE(srv.has_value());

    ws_test_client ws{port};

    // Send only the first header byte, then send nothing more. Receiving the rest of
    // the header times out on the server.
    auto bytes = ws_test_client::encode_frame(0x2, make_pattern(300));
    ws.send_raw(std::span<const uint8_t>{bytes.data(), 1});

    ws_test_client::frame f;
    TEST_ASSERT_TRUE(ws.recv_frame(f) == ws_test_client::recv_status::closed);
    TEST_ASSERT_EQUAL(1, failures->load());
}

#endif // ESP_IDF_VERSION >= 6.1.0

#endif // CONFIG_HTTPD_WS_SUPPORT && ESP_IDF_VERSION >= 6.0.0

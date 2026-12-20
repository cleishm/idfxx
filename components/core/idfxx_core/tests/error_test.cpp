// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx error handling
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "idfxx/error"
#include "unity.h"

#include <esp_err.h>
#include <stdexcept>
#include <system_error>
#include <tuple>
#include <type_traits>

using namespace idfxx;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// errc is an enum class with int as underlying type
static_assert(std::is_enum_v<errc>);
static_assert(std::is_same_v<std::underlying_type_t<errc>, int>);

// errc is registered as an error code enum
static_assert(std::is_error_code_enum_v<errc>);

// result<T> is std::expected<T, std::error_code>
static_assert(std::is_same_v<result<int>, std::expected<int, std::error_code>>);
static_assert(std::is_same_v<result<void>, std::expected<void, std::error_code>>);

// Error codes have expected values (matching ESP-IDF)
static_assert(std::to_underlying(errc::fail) == ESP_FAIL);
static_assert(std::to_underlying(errc::invalid_arg) == ESP_ERR_INVALID_ARG);
static_assert(std::to_underlying(errc::invalid_state) == ESP_ERR_INVALID_STATE);
static_assert(std::to_underlying(errc::invalid_size) == ESP_ERR_INVALID_SIZE);
static_assert(std::to_underlying(errc::not_found) == ESP_ERR_NOT_FOUND);
static_assert(std::to_underlying(errc::not_supported) == ESP_ERR_NOT_SUPPORTED);
static_assert(std::to_underlying(errc::timeout) == ESP_ERR_TIMEOUT);
static_assert(std::to_underlying(errc::invalid_response) == ESP_ERR_INVALID_RESPONSE);
static_assert(std::to_underlying(errc::invalid_crc) == ESP_ERR_INVALID_CRC);
static_assert(std::to_underlying(errc::invalid_version) == ESP_ERR_INVALID_VERSION);
static_assert(std::to_underlying(errc::invalid_mac) == ESP_ERR_INVALID_MAC);
static_assert(std::to_underlying(errc::not_finished) == ESP_ERR_NOT_FINISHED);
static_assert(std::to_underlying(errc::not_allowed) == ESP_ERR_NOT_ALLOWED);

// Note: make_error_code is constexpr for errc, but std::error_code::value()
// is not constexpr in the C++ standard library (proposed in P1195, not yet adopted),
// so we verify this at runtime instead (see "make_error_code from errc" test).

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

TEST_CASE("error_category has correct name", "[idfxx][error]") {
    const auto& cat = default_category();
    TEST_ASSERT_EQUAL_STRING("idfxx::Error", cat.name());
}

TEST_CASE("error_category messages are not empty", "[idfxx][error]") {
    const auto& cat = default_category();

    // Test all defined error codes have non-empty messages
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::fail)).empty());
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::invalid_arg)).empty());
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::invalid_state)).empty());
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::invalid_size)).empty());
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::not_found)).empty());
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::not_supported)).empty());
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::timeout)).empty());
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::invalid_response)).empty());
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::invalid_crc)).empty());
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::invalid_version)).empty());
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::invalid_mac)).empty());
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::not_finished)).empty());
    TEST_ASSERT_FALSE(cat.message(std::to_underlying(errc::not_allowed)).empty());
}

TEST_CASE("error_category message content is correct", "[idfxx][error]") {
    const auto& cat = default_category();

    TEST_ASSERT_EQUAL_STRING("Generic failure", cat.message(std::to_underlying(errc::fail)).c_str());
    TEST_ASSERT_EQUAL_STRING("Invalid argument", cat.message(std::to_underlying(errc::invalid_arg)).c_str());
    TEST_ASSERT_EQUAL_STRING("Operation timed out", cat.message(std::to_underlying(errc::timeout)).c_str());
}

TEST_CASE("make_error_code from errc", "[idfxx][error]") {
    std::error_code ec = make_error_code(errc::invalid_arg);

    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), ec.value());
    TEST_ASSERT_EQUAL_STRING("idfxx::Error", ec.category().name());
    auto s = ec.message();
    TEST_ASSERT_EQUAL_STRING("Invalid argument", s.c_str());
}

TEST_CASE("make_error_code from esp_err_t", "[idfxx][error]") {
    // Test mapping of ESP-IDF error codes
    std::error_code ec_invalid_arg = make_error_code(ESP_ERR_INVALID_ARG);
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), ec_invalid_arg.value());

    std::error_code ec_timeout = make_error_code(ESP_ERR_TIMEOUT);
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), ec_timeout.value());

    std::error_code ec_not_found = make_error_code(ESP_ERR_NOT_FOUND);
    TEST_ASSERT_EQUAL(std::to_underlying(errc::not_found), ec_not_found.value());
}

TEST_CASE("make_error_code maps unknown esp_err_t to fail", "[idfxx][error]") {
    // Use an arbitrary unknown error code
    std::error_code ec = make_error_code(static_cast<esp_err_t>(0x9999));
    TEST_ASSERT_EQUAL(std::to_underlying(errc::fail), ec.value());
}

TEST_CASE("errc converts implicitly to std::error_code", "[idfxx][error]") {
    std::error_code ec = errc::invalid_state;

    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), ec.value());
    TEST_ASSERT_EQUAL_STRING("idfxx::Error", ec.category().name());
}

TEST_CASE("wrap with ESP_OK returns success", "[idfxx][error]") {
    result<void> r = wrap(ESP_OK);

    TEST_ASSERT_TRUE(r.has_value());
}

TEST_CASE("wrap with error returns unexpected", "[idfxx][error]") {
    result<void> r = wrap(ESP_ERR_INVALID_ARG);

    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), r.error().value());
}

TEST_CASE("result with value", "[idfxx][error]") {
    result<int> r = 42;

    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL(42, r.value());
}

TEST_CASE("result with error", "[idfxx][error]") {
    result<int> r = error(errc::timeout);

    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), r.error().value());
}

TEST_CASE("result value_or returns default on error", "[idfxx][error]") {
    result<int> r = error(errc::fail);

    TEST_ASSERT_EQUAL(-1, r.value_or(-1));
}

TEST_CASE("error from errc returns unexpected with correct error code", "[idfxx][error]") {
    auto e = error(errc::invalid_arg);
    // Verify the error value matches
    result<int> r = e;
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), r.error().value());
    TEST_ASSERT_EQUAL_STRING("idfxx::Error", r.error().category().name());
}

TEST_CASE("error from esp_err_t returns unexpected with correct error code", "[idfxx][error]") {
    auto e = error(ESP_ERR_TIMEOUT);
    result<void> r = e;
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), r.error().value());
}

TEST_CASE("result value_or returns value on success", "[idfxx][error]") {
    result<int> r = 100;

    TEST_ASSERT_EQUAL(100, r.value_or(-1));
}

TEST_CASE("error codes can be compared", "[idfxx][error]") {
    std::error_code ec1 = errc::invalid_arg;
    std::error_code ec2 = errc::invalid_arg;
    std::error_code ec3 = errc::timeout;

    TEST_ASSERT_TRUE(ec1 == ec2);
    TEST_ASSERT_FALSE(ec1 == ec3);
    TEST_ASSERT_TRUE(ec1 != ec3);
}

TEST_CASE("error from std::error_code preserves value and category", "[idfxx][error]") {
    std::error_code ec = errc::timeout;
    auto e = error(ec);
    result<int> r = e;
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), r.error().value());
    TEST_ASSERT_EQUAL_STRING("idfxx::Error", r.error().category().name());
}

TEST_CASE("error from std::error_code propagates between result types", "[idfxx][error]") {
    // Simulate propagating an error from result<void> to result<int>
    result<void> r1 = error(errc::invalid_arg);
    TEST_ASSERT_FALSE(r1.has_value());

    result<int> r2 = error(r1.error());
    TEST_ASSERT_FALSE(r2.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), r2.error().value());
    TEST_ASSERT_EQUAL_STRING("idfxx::Error", r2.error().category().name());
}

TEST_CASE("error code evaluates to true when set", "[idfxx][error]") {
    std::error_code ec_error = errc::fail;
    std::error_code ec_success;

    TEST_ASSERT_TRUE(static_cast<bool>(ec_error));
    TEST_ASSERT_FALSE(static_cast<bool>(ec_success));
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS

TEST_CASE("unwrap returns value on success", "[idfxx][error]") {
    result<int> r = 42;
    TEST_ASSERT_EQUAL(42, unwrap(std::move(r)));
}

TEST_CASE("unwrap void succeeds on success", "[idfxx][error]") {
    result<void> r = {};
    unwrap(std::move(r));
    // If we get here, it worked
}

TEST_CASE("unwrap throws system_error on error", "[idfxx][error]") {
    result<int> r = error(errc::timeout);
    bool threw = false;
    try {
        std::ignore = unwrap(std::move(r));
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);
}

TEST_CASE("unwrap void throws system_error on error", "[idfxx][error]") {
    result<void> r = error(errc::invalid_arg);
    bool threw = false;
    try {
        unwrap(std::move(r));
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);
}

#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

// =============================================================================
// invoke_guarded tests
// =============================================================================

namespace {
const char* TEST_TAG = "invoke_guarded_test";
}

// The callback's return type is flattened into a single result
static_assert(std::is_same_v<decltype(invoke_guarded(TEST_TAG, "test", [] {})), result<void>>);
static_assert(std::is_same_v<decltype(invoke_guarded(TEST_TAG, "test", [] { return 1; })), result<int>>);
static_assert(std::is_same_v<decltype(invoke_guarded(TEST_TAG, "test", [] { return result<int>{1}; })), result<int>>);
static_assert(std::is_same_v<decltype(invoke_guarded(TEST_TAG, "test", [] { return result<void>{}; })), result<void>>);
static_assert(std::is_same_v<decltype(invoke_guarded(TEST_TAG, "test", "subject", [] {})), result<void>>);
static_assert(noexcept(invoke_guarded(TEST_TAG, "test", [] {})));

TEST_CASE("invoke_guarded passes through a void callback", "[idfxx][error]") {
    int calls = 0;
    auto r = invoke_guarded(TEST_TAG, "test", [&calls] { ++calls; });
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL(1, calls);
}

TEST_CASE("invoke_guarded lets the caller ignore the result of a void callback", "[idfxx][error]") {
    // The build fails if either call returns a [[nodiscard]] result
    int calls = 0;
    invoke_guarded(TEST_TAG, "test", [&calls] { ++calls; });
    invoke_guarded(TEST_TAG, "test", "subject", [&calls] { ++calls; });
    TEST_ASSERT_EQUAL(2, calls);
}

TEST_CASE("invoke_guarded passes through a value", "[idfxx][error]") {
    auto r = invoke_guarded(TEST_TAG, "test", [] { return 42; });
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL(42, *r);
}

TEST_CASE("invoke_guarded passes through a result", "[idfxx][error]") {
    auto ok = invoke_guarded(TEST_TAG, "test", [] { return result<int>{42}; });
    TEST_ASSERT_TRUE(ok.has_value());
    TEST_ASSERT_EQUAL(42, *ok);

    auto err = invoke_guarded(TEST_TAG, "test", "subject", []() -> result<void> { return error(errc::timeout); });
    TEST_ASSERT_FALSE(err.has_value());
    TEST_ASSERT_TRUE(err.error() == errc::timeout);
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS

TEST_CASE("invoke_guarded returns the error code of a thrown system_error", "[idfxx][error]") {
    auto from_void = invoke_guarded(TEST_TAG, "void callback", [] {
        throw std::system_error(make_error_code(errc::invalid_state));
    });
    TEST_ASSERT_FALSE(from_void.has_value());
    TEST_ASSERT_TRUE(from_void.error() == errc::invalid_state);

    auto from_int = invoke_guarded(TEST_TAG, "int callback", []() -> int {
        throw std::system_error(make_error_code(errc::timeout));
    });
    TEST_ASSERT_FALSE(from_int.has_value());
    TEST_ASSERT_TRUE(from_int.error() == errc::timeout);

    auto from_result = invoke_guarded(TEST_TAG, "result callback", []() -> result<int> {
        throw std::system_error(make_error_code(errc::not_found));
    });
    TEST_ASSERT_FALSE(from_result.has_value());
    TEST_ASSERT_TRUE(from_result.error() == errc::not_found);
}

TEST_CASE("invoke_guarded returns fail for a thrown std::exception", "[idfxx][error]") {
    auto from_void = invoke_guarded(TEST_TAG, "void callback", [] { throw std::runtime_error("boom"); });
    TEST_ASSERT_FALSE(from_void.has_value());
    TEST_ASSERT_TRUE(from_void.error() == errc::fail);

    auto from_int = invoke_guarded(TEST_TAG, "int callback", []() -> int { throw std::logic_error("boom"); });
    TEST_ASSERT_FALSE(from_int.has_value());
    TEST_ASSERT_TRUE(from_int.error() == errc::fail);

    auto from_result =
        invoke_guarded(TEST_TAG, "Handler for", "/uri", []() -> result<int> { throw std::runtime_error("boom"); });
    TEST_ASSERT_FALSE(from_result.has_value());
    TEST_ASSERT_TRUE(from_result.error() == errc::fail);
}

TEST_CASE("invoke_guarded returns fail for a thrown non-exception type", "[idfxx][error]") {
    auto from_void = invoke_guarded(TEST_TAG, "void callback", [] { throw 42; });
    TEST_ASSERT_FALSE(from_void.has_value());
    TEST_ASSERT_TRUE(from_void.error() == errc::fail);

    auto from_int = invoke_guarded(TEST_TAG, "int callback", []() -> int { throw 42; });
    TEST_ASSERT_FALSE(from_int.has_value());
    TEST_ASSERT_TRUE(from_int.error() == errc::fail);

    auto from_result = invoke_guarded(TEST_TAG, "result callback", []() -> result<void> { throw 42; });
    TEST_ASSERT_FALSE(from_result.has_value());
    TEST_ASSERT_TRUE(from_result.error() == errc::fail);
}

#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

// =============================================================================
// has_factory concept tests
// =============================================================================

namespace idfxx {

struct test_widget {
    int value;

    explicit test_widget(int v) : value(v) {}

    test_widget(test_widget&&) = default;
    test_widget& operator=(test_widget&&) = default;
    test_widget(const test_widget&) = delete;
    test_widget& operator=(const test_widget&) = delete;

    static result<test_widget> make(int v) {
        if (v < 0) {
            return error(errc::invalid_arg);
        }
        return test_widget{v};
    }
};

} // namespace idfxx

static_assert(has_factory<test_widget, int>);

TEST_CASE("has_factory concept satisfied by test_widget", "[idfxx][error]") {
    auto r = test_widget::make(42);
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL(42, r->value);
}

TEST_CASE("has_factory make returns error on failure", "[idfxx][error]") {
    auto r = test_widget::make(-1);
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), r.error().value());
}

TEST_CASE("core errc codes compare equal to std::errc equivalents", "[idfxx][error]") {
    TEST_ASSERT_TRUE(make_error_code(errc::invalid_arg) == std::errc::invalid_argument);
    TEST_ASSERT_TRUE(make_error_code(errc::not_supported) == std::errc::not_supported);
    TEST_ASSERT_TRUE(make_error_code(errc::timeout) == std::errc::timed_out);
    TEST_ASSERT_TRUE(make_error_code(errc::not_allowed) == std::errc::operation_not_permitted);
}

TEST_CASE("core errc codes without a std::errc equivalent do not match unrelated conditions", "[idfxx][error]") {
    auto ec = make_error_code(errc::invalid_state);
    TEST_ASSERT_FALSE(ec == std::errc::invalid_argument);
    TEST_ASSERT_FALSE(ec == std::errc::timed_out);
    TEST_ASSERT_TRUE(ec.default_error_condition().category() == default_category());
}

TEST_CASE("core errc codes still compare equal to errc values", "[idfxx][error]") {
    auto ec = make_error_code(errc::timeout);
    TEST_ASSERT_TRUE(ec == errc::timeout);
    TEST_ASSERT_FALSE(ec == errc::invalid_arg);
    TEST_ASSERT_TRUE(make_error_code(errc::invalid_state) == errc::invalid_state);
}

TEST_CASE("core category handles arbitrary ESP-IDF codes", "[idfxx][error]") {
    std::error_code ec{ESP_ERR_NO_MEM, default_category()};
    TEST_ASSERT_FALSE(ec == std::errc::invalid_argument);
    TEST_ASSERT_TRUE(ec.default_error_condition().category() == default_category());
}

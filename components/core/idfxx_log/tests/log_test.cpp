// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx log
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "qemu_log_cache.hpp"
#include "test_cleanup.hpp"

#include <idfxx/byte_view>
#include <idfxx/log>
#include <unity.h>

#include <array>
#include <concepts>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <esp_log.h>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

using namespace idfxx::log;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// level enum values match ESP-IDF constants
static_assert(std::to_underlying(level::none) == ESP_LOG_NONE);
static_assert(std::to_underlying(level::error) == ESP_LOG_ERROR);
static_assert(std::to_underlying(level::warn) == ESP_LOG_WARN);
static_assert(std::to_underlying(level::info) == ESP_LOG_INFO);
static_assert(std::to_underlying(level::debug) == ESP_LOG_DEBUG);
static_assert(std::to_underlying(level::verbose) == ESP_LOG_VERBOSE);

// logger is constexpr constructible
static_assert([] {
    constexpr logger log{"test"};
    return log.tag()[0] == 't';
}());

// logger is copyable
static_assert(std::is_copy_constructible_v<logger>);
static_assert(std::is_copy_assignable_v<logger>);

// logger is movable
static_assert(std::is_move_constructible_v<logger>);
static_assert(std::is_move_assignable_v<logger>);

// logger is not default constructible
static_assert(!std::is_default_constructible_v<logger>);

// The buffer functions take bytes as an idfxx::byte_view and text as a std::string_view. Each
// argument below converts to only one of the two, so each call has exactly one overload to pick.
template<typename T>
concept buffer_arg = requires(const logger& lg, const T& data) {
    buffer_hex(level::info, "t", data);
    buffer_char(level::info, "t", data);
    buffer_hex_dump(level::info, "t", data);
    lg.buffer_hex(level::info, data);
    lg.buffer_char(level::info, data);
    lg.buffer_hex_dump(level::info, data);
};

template<typename P>
concept buffer_pointer_arg = requires(const logger& lg, P p, std::size_t n) {
    buffer_hex(level::info, "t", {p, n});
    buffer_char(level::info, "t", {p, n});
    buffer_hex_dump(level::info, "t", {p, n});
    lg.buffer_hex(level::info, {p, n});
    lg.buffer_char(level::info, {p, n});
    lg.buffer_hex_dump(level::info, {p, n});
};

// Bytes go to the byte_view overloads
static_assert(buffer_arg<std::vector<uint8_t>>);
static_assert(buffer_arg<std::array<std::byte, 4>>);
static_assert(buffer_arg<std::span<const uint8_t>>);
static_assert(buffer_arg<uint8_t[4]>);
static_assert(buffer_pointer_arg<const void*>);
static_assert(buffer_pointer_arg<const uint8_t*>);
static_assert(!std::convertible_to<const std::vector<uint8_t>&, std::string_view>);
static_assert(!std::convertible_to<const std::array<std::byte, 4>&, std::string_view>);
static_assert(!std::convertible_to<std::span<const uint8_t>, std::string_view>);
static_assert(!std::convertible_to<const uint8_t (&)[4], std::string_view>);
static_assert(!std::constructible_from<std::string_view, const void*, std::size_t>);
static_assert(!std::constructible_from<std::string_view, const uint8_t*, std::size_t>);

// Text goes to the string_view overloads. A string literal is a const char array.
static_assert(buffer_arg<char[4]>);
static_assert(buffer_arg<std::string>);
static_assert(buffer_arg<std::string_view>);
static_assert(buffer_pointer_arg<const char*>);
static_assert(!std::convertible_to<const char (&)[4], idfxx::byte_view>);
static_assert(!std::convertible_to<const std::string&, idfxx::byte_view>);
static_assert(!std::constructible_from<idfxx::byte_view, const char*, std::size_t>);

// A char array that is not const often holds binary data. None of the functions takes it, so that it
// is not read as a C string. Its first n bytes are logged with {buf, n}.
template<typename T>
concept mutable_char_array_rejected =
    !requires(T& d) { buffer_hex(level::info, "t", d); } &&
    !requires(T& d) { buffer_char(level::info, "t", d); } &&
    !requires(T& d) { buffer_hex_dump(level::info, "t", d); } &&
    !requires(const logger& lg, T& d) { lg.buffer_hex(level::info, d); } &&
    !requires(const logger& lg, T& d) { lg.buffer_char(level::info, d); } &&
    !requires(const logger& lg, T& d) { lg.buffer_hex_dump(level::info, d); };
static_assert(mutable_char_array_rejected<char[4]>);
static_assert(!mutable_char_array_rejected<const char[4]>);
static_assert(!mutable_char_array_rejected<uint8_t[4]>);
static_assert(buffer_pointer_arg<char*>);

// Ranges of other element types are neither bytes nor text
static_assert(!buffer_arg<std::vector<char>>);
static_assert(!buffer_arg<std::vector<uint16_t>>);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

TEST_CASE("logger construction and tag access", "[idfxx][log]") {
    constexpr logger log{"test_tag"};
    TEST_ASSERT_EQUAL_STRING("test_tag", log.tag());
}

TEST_CASE("logger copy preserves tag", "[idfxx][log]") {
    constexpr logger log1{"copy_tag"};
    logger log2 = log1;
    TEST_ASSERT_EQUAL_STRING("copy_tag", log2.tag());
}

TEST_CASE("logger::error logs without crashing", "[idfxx][log]") {
    constexpr logger log{"test_error"};
    log.error("error message: {}", 42);
}

TEST_CASE("logger::warn logs without crashing", "[idfxx][log]") {
    constexpr logger log{"test_warn"};
    log.warn("warn message: {}", "warning");
}

TEST_CASE("logger::info logs without crashing", "[idfxx][log]") {
    constexpr logger log{"test_info"};
    log.info("info message: {}", 3.14);
}

TEST_CASE("logger::debug logs without crashing", "[idfxx][log]") {
    constexpr logger log{"test_debug"};
    log.debug("debug message: {} {}", "a", "b");
}

TEST_CASE("logger::verbose logs without crashing", "[idfxx][log]") {
    constexpr logger log{"test_verbose"};
    log.verbose("verbose message");
}

TEST_CASE("logger::log with explicit level", "[idfxx][log]") {
    constexpr logger log{"test_log"};
    log.log(level::info, "explicit level message: {}", 99);
}

TEST_CASE("free function error logs without crashing", "[idfxx][log]") {
    idfxx::log::error("free_error", "error: {}", 1);
}

TEST_CASE("free function warn logs without crashing", "[idfxx][log]") {
    idfxx::log::warn("free_warn", "warn: {}", 2);
}

TEST_CASE("free function info logs without crashing", "[idfxx][log]") {
    idfxx::log::info("free_info", "info: {}", 3);
}

TEST_CASE("free function debug logs without crashing", "[idfxx][log]") {
    idfxx::log::debug("free_debug", "debug: {}", 4);
}

TEST_CASE("free function verbose logs without crashing", "[idfxx][log]") {
    idfxx::log::verbose("free_verbose", "verbose: {}", 5);
}

TEST_CASE("free function log with explicit level", "[idfxx][log]") {
    idfxx::log::log(level::warn, "free_log", "explicit: {}", "test");
}

TEST_CASE("set_level suppresses messages below threshold", "[idfxx][log]") {
    constexpr logger log{"test_set_level"};

    // Set level to error only
    log.set_level(level::error);

    // These should not crash (they are suppressed at runtime)
    log.info("this should be suppressed");
    log.warn("this should be suppressed");
    log.error("this should still appear");

    // Restore to verbose for other tests
    log.set_level(level::verbose);
}

TEST_CASE("set_default_level does not crash", "[idfxx][log]") {
    set_default_level(level::info);
    // Restore
    set_default_level(level::verbose);
}

TEST_CASE("free function set_level does not crash", "[idfxx][log]") {
    set_level("free_level_test", level::warn);
    // Log at warn should work
    idfxx::log::warn("free_level_test", "this should appear");
    // Log at info should be suppressed
    idfxx::log::info("free_level_test", "this should be suppressed");
}

TEST_CASE("log with multiple argument types", "[idfxx][log]") {
    constexpr logger log{"test_types"};
    int i = 42;
    double d = 3.14;
    std::string s = "hello";
    const char* c = "world";
    log.info("int={} double={:.2f} string={} cstr={}", i, d, s, c);
}

TEST_CASE("log with no format arguments", "[idfxx][log]") {
    constexpr logger log{"test_noargs"};
    log.info("simple message with no arguments");
}

TEST_CASE("IDFXX_LOGI macro logs without crashing", "[idfxx][log]") {
    IDFXX_LOGI("test_macro", "macro info: {}", 42);
}

TEST_CASE("IDFXX_LOGE macro logs without crashing", "[idfxx][log]") {
    IDFXX_LOGE("test_macro", "macro error: {}", "err");
}

TEST_CASE("IDFXX_LOGW macro logs without crashing", "[idfxx][log]") {
    IDFXX_LOGW("test_macro", "macro warn");
}

TEST_CASE("IDFXX_LOGD macro logs without crashing", "[idfxx][log]") {
    IDFXX_LOGD("test_macro", "macro debug: {}", 1.5);
}

TEST_CASE("IDFXX_LOGV macro logs without crashing", "[idfxx][log]") {
    IDFXX_LOGV("test_macro", "macro verbose: {} {}", "a", "b");
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays)
static const uint8_t test_buffer[] = {0x48, 0x65, 0x6C, 0x6C, 0x6F, 0x2C, 0x20, 0x57,
                                      0x6F, 0x72, 0x6C, 0x64, 0x21, 0x00, 0xFF, 0x80};

TEST_CASE("free function buffer_hex logs without crashing", "[idfxx][log]") {
    idfxx::log::buffer_hex(level::info, "test_buf", test_buffer);
}

TEST_CASE("free function buffer_char logs without crashing", "[idfxx][log]") {
    idfxx::log::buffer_char(level::info, "test_buf", test_buffer);
}

TEST_CASE("free function buffer_hex_dump logs without crashing", "[idfxx][log]") {
    idfxx::log::buffer_hex_dump(level::info, "test_buf", test_buffer);
}

TEST_CASE("free function buffer functions take a pointer and a length", "[idfxx][log]") {
    const void* p = test_buffer;
    idfxx::log::buffer_hex(level::info, "test_buf", {p, sizeof(test_buffer)});
    idfxx::log::buffer_char(level::info, "test_buf", {p, sizeof(test_buffer)});
    idfxx::log::buffer_hex_dump(level::info, "test_buf", {p, sizeof(test_buffer)});
}

TEST_CASE("free function buffer functions take text", "[idfxx][log]") {
    idfxx::log::buffer_hex(level::info, "test_buf", "Hello");
    idfxx::log::buffer_char(level::info, "test_buf", std::string{"Hello"});
    idfxx::log::buffer_hex_dump(level::info, "test_buf", std::string_view{"Hello"});
}

TEST_CASE("logger::buffer_hex logs without crashing", "[idfxx][log]") {
    constexpr logger log{"test_buf_logger"};
    log.buffer_hex(level::debug, test_buffer);
}

TEST_CASE("logger::buffer_char logs without crashing", "[idfxx][log]") {
    constexpr logger log{"test_buf_logger"};
    log.buffer_char(level::debug, test_buffer);
}

TEST_CASE("logger::buffer_hex_dump logs without crashing", "[idfxx][log]") {
    constexpr logger log{"test_buf_logger"};
    log.buffer_hex_dump(level::debug, test_buffer);
}

TEST_CASE("logger buffer functions take text", "[idfxx][log]") {
    constexpr logger log{"test_buf_logger"};
    log.buffer_hex(level::info, "Hello");
    log.buffer_char(level::info, std::string{"Hello"});
    log.buffer_hex_dump(level::info, std::string_view{"Hello"});
}

// =============================================================================
// to_string tests
// =============================================================================

TEST_CASE("to_string(level) outputs correct names", "[idfxx][log]") {
    auto s = idfxx::to_string(level::none);
    TEST_ASSERT_EQUAL_STRING("NONE", s.c_str());
    s = idfxx::to_string(level::error);
    TEST_ASSERT_EQUAL_STRING("ERROR", s.c_str());
    s = idfxx::to_string(level::warn);
    TEST_ASSERT_EQUAL_STRING("WARN", s.c_str());
    s = idfxx::to_string(level::info);
    TEST_ASSERT_EQUAL_STRING("INFO", s.c_str());
    s = idfxx::to_string(level::debug);
    TEST_ASSERT_EQUAL_STRING("DEBUG", s.c_str());
    s = idfxx::to_string(level::verbose);
    TEST_ASSERT_EQUAL_STRING("VERBOSE", s.c_str());
}

TEST_CASE("to_string(level) handles unknown values", "[idfxx][log]") {
    auto unknown = static_cast<level>(99);
    auto s = idfxx::to_string(unknown);
    TEST_ASSERT_EQUAL_STRING("unknown(99)", s.c_str());
}

// =============================================================================
// Formatter tests
// =============================================================================

static_assert(std::formattable<level, char>);

TEST_CASE("level formatter outputs correct names", "[idfxx][log]") {
    auto s = std::format("{}", level::none);
    TEST_ASSERT_EQUAL_STRING("NONE", s.c_str());
    s = std::format("{}", level::error);
    TEST_ASSERT_EQUAL_STRING("ERROR", s.c_str());
    s = std::format("{}", level::warn);
    TEST_ASSERT_EQUAL_STRING("WARN", s.c_str());
    s = std::format("{}", level::info);
    TEST_ASSERT_EQUAL_STRING("INFO", s.c_str());
    s = std::format("{}", level::debug);
    TEST_ASSERT_EQUAL_STRING("DEBUG", s.c_str());
    s = std::format("{}", level::verbose);
    TEST_ASSERT_EQUAL_STRING("VERBOSE", s.c_str());
}

TEST_CASE("level formatter handles unknown values", "[idfxx][log]") {
    auto unknown = static_cast<level>(99);
    auto s = std::format("{}", unknown);
    TEST_ASSERT_EQUAL_STRING("unknown(99)", s.c_str());
}

// =============================================================================
// Range buffer tests
// =============================================================================

TEST_CASE("buffer_hex with vector range", "[idfxx][log]") {
    std::vector<uint8_t> data = {0x01, 0x02, 0x03, 0x04};
    idfxx::log::buffer_hex(level::info, "test_range", data);
    // If we get here without crashing, it worked
}

TEST_CASE("buffer_hex with array range", "[idfxx][log]") {
    std::array<uint8_t, 4> data = {0xAA, 0xBB, 0xCC, 0xDD};
    idfxx::log::buffer_hex(level::info, "test_range", data);
}

TEST_CASE("buffer_hex with span range", "[idfxx][log]") {
    uint8_t raw[] = {0x10, 0x20, 0x30};
    std::span<const uint8_t> data(raw, sizeof(raw));
    idfxx::log::buffer_hex(level::info, "test_range", data);
}

TEST_CASE("buffer_char with vector range", "[idfxx][log]") {
    std::vector<uint8_t> data = {'H', 'i', '!', '\0'};
    idfxx::log::buffer_char(level::info, "test_range", data);
}

TEST_CASE("buffer_hex_dump with vector range", "[idfxx][log]") {
    std::vector<uint8_t> data = {0x01, 0x02, 0x03, 0x04, 0x05};
    idfxx::log::buffer_hex_dump(level::info, "test_range", data);
}

TEST_CASE("logger buffer_hex with vector range", "[idfxx][log]") {
    constexpr logger log{"test_range_log"};
    std::vector<uint8_t> data = {0x01, 0x02, 0x03};
    log.buffer_hex(level::debug, data);
}

TEST_CASE("logger buffer_hex_dump with array range", "[idfxx][log]") {
    constexpr logger log{"test_range_log"};
    std::array<uint8_t, 3> data = {0xAA, 0xBB, 0xCC};
    log.buffer_hex_dump(level::debug, data);
}

TEST_CASE("buffer_hex with empty vector", "[idfxx][log]") {
    std::vector<uint8_t> data;
    idfxx::log::buffer_hex(level::info, "test_range", data);
    // Empty buffer should not crash
}

TEST_CASE("buffer_hex with std::byte array", "[idfxx][log]") {
    std::array<std::byte, 3> data = {std::byte{0x11}, std::byte{0x22}, std::byte{0x33}};
    idfxx::log::buffer_hex(level::info, "test_range", data);
}

// =============================================================================
// Long buffer tests
// =============================================================================

namespace {

// 4097 lines of 16 bytes: longer than the 65535 bytes that ESP-IDF's buffer functions take in one
// call. Every byte is 'x' except the last, which is 'Z'.
constexpr size_t long_size = 65552;
constexpr int long_lines = long_size / 16;
constexpr const char* long_tag = "log_long";

// A vprintf installed in place of the console's. It prints nothing. It counts the printed texts
// that hold s_line_text, and records whether a printed text holds s_end_text. Log v1 prints a line
// in one call to the vprintf, and log v2 prints it in three calls, but only one of them holds the
// line's message.
vprintf_like_t s_previous_vprintf = nullptr;
bool s_capturing = false;
const char* s_line_text = "";
const char* s_end_text = "";
int s_line_count = 0;
bool s_end_seen = false;

int capturing_vprintf(const char* format, va_list args) {
    char text[192];
    vsnprintf(text, sizeof(text), format, args);
    std::string_view printed{text};
    if (printed.find(s_line_text) != std::string_view::npos) {
        ++s_line_count;
    }
    if (printed.find(s_end_text) != std::string_view::npos) {
        s_end_seen = true;
    }
    return 0;
}

void stop_capture() {
    if (s_capturing) {
        esp_log_set_vprintf(s_previous_vprintf);
        s_capturing = false;
    }
}

// Starts counting the printed lines that hold `line_text`, and looking for `end_text`. Under QEMU,
// log v2 prints through the installed vprintf only while the flash cache is reported as enabled.
void start_capture(const char* line_text, const char* end_text) {
    sink_test::report_cache_enabled_until_test_end();
    idfxx::test::run_after_each_test(stop_capture);
    idfxx::log::set_level(long_tag, level::info);
    s_line_text = line_text;
    s_end_text = end_text;
    s_line_count = 0;
    s_end_seen = false;
    s_previous_vprintf = esp_log_set_vprintf(capturing_vprintf);
    s_capturing = true;
}

std::vector<uint8_t> long_buffer() {
    std::vector<uint8_t> data(long_size, 'x');
    data.back() = 'Z';
    return data;
}

} // namespace

TEST_CASE("buffer_hex logs every byte of data longer than 65535 bytes", "[idfxx][log]") {
    auto data = long_buffer();
    start_capture("78 78", "78 5a");
    idfxx::log::buffer_hex(level::warn, long_tag, data);
    stop_capture();
    TEST_ASSERT_EQUAL_INT32(long_lines, s_line_count);
    TEST_ASSERT_TRUE(s_end_seen);
}

TEST_CASE("buffer_char logs every byte of data longer than 65535 bytes", "[idfxx][log]") {
    auto data = long_buffer();
    start_capture("xxxx", "xxxZ");
    const logger long_logger{long_tag};
    long_logger.buffer_char(level::warn, data);
    stop_capture();
    TEST_ASSERT_EQUAL_INT32(long_lines, s_line_count);
    TEST_ASSERT_TRUE(s_end_seen);
}

TEST_CASE("buffer_hex_dump logs every byte of data longer than 65535 bytes", "[idfxx][log]") {
    auto data = long_buffer();
    start_capture("|xxxx", "xxxZ|");
    idfxx::log::buffer_hex_dump(level::warn, long_tag, data);
    stop_capture();
    TEST_ASSERT_EQUAL_INT32(long_lines, s_line_count);
    TEST_ASSERT_TRUE(s_end_seen);
}

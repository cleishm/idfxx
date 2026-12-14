// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx chrono utilities
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "idfxx/chrono"
#include "idfxx/error"
#include "idfxx/sched"
#include "unity.h"

#include <chrono>
#include <cstdint>
#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <limits>
#include <type_traits>
#include <utility>

using namespace idfxx::chrono;
using namespace std::chrono_literals;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// picoseconds is a signed 64-bit duration finer than nanoseconds
static_assert(std::is_same_v<picoseconds::period, std::pico>);
static_assert(std::is_same_v<picoseconds::rep, int64_t>);
static_assert(picoseconds(std::chrono::nanoseconds(3)) == picoseconds(3000));

// ticks() is constexpr
static_assert(ticks(std::chrono::milliseconds(0)) == 0);

// ticks() returns TickType_t
static_assert(std::is_same_v<decltype(ticks(1ms)), TickType_t>);
static_assert(std::is_same_v<decltype(ticks(1s)), TickType_t>);
static_assert(std::is_same_v<decltype(ticks(std::chrono::microseconds(1))), TickType_t>);

// ticks() gives 0 for a zero or negative duration
static_assert(ticks(-1ms) == 0);
static_assert(ticks(-1s) == 0);
static_assert(ticks(std::chrono::milliseconds::min()) == 0);
static_assert(ticks(std::chrono::seconds::min()) == 0);
static_assert(ticks(0s) == 0);
static_assert(ticks(std::chrono::duration<double>(-0.5)) == 0);

// ticks() rounds up to whole milliseconds, then down to whole ticks
static_assert(ticks(std::chrono::microseconds(1)) == ticks(1ms));
static_assert(ticks(1000ms) == configTICK_RATE_HZ);
static_assert(ticks(1s) == configTICK_RATE_HZ);

// ticks() gives portMAX_DELAY - 1 for a duration longer than the longest finite wait
static_assert(ticks(24h * 365 * 10) == portMAX_DELAY - 1); // ten years: over the limit at 100 Hz and up
static_assert(ticks(std::chrono::milliseconds::max()) == portMAX_DELAY - 1);
static_assert(ticks(std::chrono::seconds::max()) == portMAX_DELAY - 1);
static_assert(ticks(std::chrono::hours::max()) == portMAX_DELAY - 1);
static_assert(ticks(std::chrono::duration<uint32_t, std::ratio<60>>(UINT32_MAX)) == portMAX_DELAY - 1);
static_assert(ticks(std::chrono::minutes(2)) == configTICK_RATE_HZ * 120);
static_assert(ticks(std::chrono::nanoseconds::max()) < portMAX_DELAY);
static_assert(ticks(std::chrono::duration<uint64_t, std::milli>(UINT64_MAX)) == portMAX_DELAY - 1);
static_assert(
    ticks(std::chrono::duration<uint64_t, std::milli>(uint64_t{INT64_MAX} + 5)) == portMAX_DELAY - 1
);
static_assert(ticks(std::chrono::duration<uint64_t, std::micro>(UINT64_MAX)) == portMAX_DELAY - 1);

// ticks() accepts floating-point durations
static_assert(ticks(std::chrono::duration<double>(1.5)) == configTICK_RATE_HZ * 3 / 2);
static_assert(ticks(std::chrono::duration<float, std::milli>(0.5f)) == ticks(1ms));
static_assert(ticks(std::chrono::duration<double>(1e30)) == portMAX_DELAY - 1);

// detail::clamped_count() rounds up and keeps the sign
static_assert(idfxx::chrono::detail::clamped_count<int>(1500us) == 2);
static_assert(idfxx::chrono::detail::clamped_count<int>(-1500us) == -1);
static_assert(idfxx::chrono::detail::clamped_count<int>(0ms) == 0);
static_assert(idfxx::chrono::detail::clamped_count<int>(-5s) == -5000);
static_assert(idfxx::chrono::detail::clamped_count<int>(std::chrono::duration<double>(0.0005)) == 1);
static_assert(idfxx::chrono::detail::clamped_count<int, std::ratio<1>>(1500ms) == 2);

// detail::timeout_milliseconds() rounds up, gives 0 for a zero, negative or NaN timeout, and
// shortens a timeout of portMAX_DELAY - 1 ticks or longer to detail::max_timeout
static_assert(idfxx::chrono::detail::max_timeout == std::chrono::hours(24 * 365 * 100));
static_assert(idfxx::chrono::detail::timeout_milliseconds(1500us) == 2ms);
static_assert(idfxx::chrono::detail::timeout_milliseconds(0ms) == 0ms);
static_assert(idfxx::chrono::detail::timeout_milliseconds(-5s) == 0ms);
static_assert(idfxx::chrono::detail::timeout_milliseconds(std::chrono::hours::min()) == 0ms);
static_assert(
    idfxx::chrono::detail::timeout_milliseconds(std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN())) ==
    0ms
);
static_assert(idfxx::chrono::detail::timeout_milliseconds(tick_clock::duration{portMAX_DELAY - 2}) ==
              std::chrono::ceil<std::chrono::milliseconds>(tick_clock::duration{portMAX_DELAY - 2}));
static_assert(idfxx::chrono::detail::timeout_milliseconds(tick_clock::duration{portMAX_DELAY - 1}) ==
              idfxx::chrono::detail::max_timeout);
static_assert(idfxx::chrono::detail::timeout_milliseconds(std::chrono::milliseconds::max()) ==
              idfxx::chrono::detail::max_timeout);
static_assert(idfxx::chrono::detail::timeout_milliseconds(std::chrono::hours::max()) ==
              idfxx::chrono::detail::max_timeout);
static_assert(idfxx::chrono::detail::timeout_milliseconds(std::chrono::duration<double>(1e300)) ==
              idfxx::chrono::detail::max_timeout);

// detail::clamped_count() limits the count to the range of the integer type
static_assert(idfxx::chrono::detail::clamped_count<int>(std::chrono::hours::max()) == INT32_MAX);
static_assert(idfxx::chrono::detail::clamped_count<int>(std::chrono::hours::min()) == INT32_MIN);
static_assert(idfxx::chrono::detail::clamped_count<int>(std::chrono::milliseconds::max()) == INT32_MAX);
static_assert(idfxx::chrono::detail::clamped_count<int>(std::chrono::nanoseconds::max()) == INT32_MAX);
static_assert(idfxx::chrono::detail::clamped_count<int>(std::chrono::milliseconds(INT32_MAX)) == INT32_MAX);
static_assert(idfxx::chrono::detail::clamped_count<int>(std::chrono::milliseconds(INT32_MAX - 1)) == INT32_MAX - 1);
static_assert(idfxx::chrono::detail::clamped_count<int>(std::chrono::duration<double>(1e300)) == INT32_MAX);
static_assert(idfxx::chrono::detail::clamped_count<int>(std::chrono::duration<double>(-1e300)) == INT32_MIN);
static_assert(
    idfxx::chrono::detail::clamped_count<int>(std::chrono::duration<double>(std::numeric_limits<double>::infinity())) ==
    INT32_MAX
);
static_assert(
    idfxx::chrono::detail::clamped_count<int>(std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN())) ==
    0
);
static_assert(idfxx::chrono::detail::clamped_count<uint32_t>(-1ms) == 0);
static_assert(idfxx::chrono::detail::clamped_count<uint32_t>(std::chrono::hours::max()) == UINT32_MAX);
static_assert(idfxx::chrono::detail::clamped_count<uint32_t>(std::chrono::duration<uint64_t, std::milli>(UINT64_MAX)) == UINT32_MAX);
static_assert(idfxx::chrono::detail::clamped_count<int, std::ratio<1>>(std::chrono::hours::max()) == INT32_MAX);

// detail::saturating_ceil() limits the count to the range of a 64-bit count type
using idfxx::chrono::detail::saturating_ceil;
static_assert(saturating_ceil<std::chrono::milliseconds>(std::chrono::hours::max()) == std::chrono::milliseconds::max());
static_assert(saturating_ceil<std::chrono::milliseconds>(std::chrono::hours::min()) == std::chrono::milliseconds::min());
static_assert(saturating_ceil<std::chrono::nanoseconds>(std::chrono::duration<uint64_t, std::nano>::max()) ==
              std::chrono::nanoseconds::max());
static_assert(saturating_ceil<std::chrono::nanoseconds>(std::chrono::duration<double>(1e300)) ==
              std::chrono::nanoseconds::max());
static_assert(saturating_ceil<std::chrono::nanoseconds>(std::chrono::duration<double>(-1e300)) ==
              std::chrono::nanoseconds::min());
static_assert(saturating_ceil<std::chrono::nanoseconds>(std::chrono::duration<float, std::ratio<3600>>(3e38f)) ==
              std::chrono::nanoseconds::max());
// detail::saturating_ceil() rounds up at any ratio of the periods, and for a positive duration
// that is too small to convert without rounding to zero
using two_thirds = std::chrono::duration<int64_t, std::ratio<2, 3>>;
static_assert(saturating_ceil<std::chrono::seconds>(two_thirds{4}) == 3s);
static_assert(saturating_ceil<std::chrono::seconds>(two_thirds{-4}) == -2s);
static_assert(saturating_ceil<std::chrono::seconds>(two_thirds::max()) == std::chrono::seconds(INT64_MAX / 3 * 2 + 1));
static_assert(saturating_ceil<std::chrono::milliseconds>(
                  std::chrono::duration<double, std::pico>(std::numeric_limits<double>::denorm_min())
              ) == 1ms);
static_assert(saturating_ceil<std::chrono::duration<uint32_t, std::milli>>(
                  std::chrono::duration<double, std::pico>(std::numeric_limits<double>::denorm_min())
              ) == std::chrono::duration<uint32_t, std::milli>(1));
// ticks() converts an integer period that is not a whole fraction of a millisecond without overflow
static_assert(ticks(std::chrono::duration<int64_t, std::ratio<1, 10007>>::max()) == portMAX_DELAY - 1);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

TEST_CASE("ticks() converts zero duration", "[idfxx][chrono]") {
    TickType_t ticks_0ms = ticks(0ms);
    TEST_ASSERT_EQUAL(0, ticks_0ms);
}

TEST_CASE("ticks() converts milliseconds", "[idfxx][chrono]") {
    // The conversion depends on configTICK_RATE_HZ
    // pdMS_TO_TICKS(1000) should give us the ticks for 1 second
    TickType_t ticks_1s = ticks(1000ms);
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(1000), ticks_1s);

    TickType_t ticks_500ms = ticks(500ms);
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(500), ticks_500ms);

    TickType_t ticks_100ms = ticks(100ms);
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(100), ticks_100ms);
}

TEST_CASE("ticks() converts seconds", "[idfxx][chrono]") {
    TickType_t ticks_1s = ticks(1s);
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(1000), ticks_1s);

    TickType_t ticks_5s = ticks(5s);
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(5000), ticks_5s);
}

TEST_CASE("ticks() converts minutes", "[idfxx][chrono]") {
    TickType_t ticks_1min = ticks(1min);
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(60000), ticks_1min);
}

TEST_CASE("ticks() rounds up sub-millisecond durations", "[idfxx][chrono]") {
    // 1 microsecond should round up to 1 millisecond worth of ticks
    TickType_t ticks_1us = ticks(std::chrono::microseconds(1));
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(1), ticks_1us);

    // 999 microseconds should also round up to 1 millisecond
    TickType_t ticks_999us = ticks(std::chrono::microseconds(999));
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(1), ticks_999us);

    // 1001 microseconds should round up to 2 milliseconds
    TickType_t ticks_1001us = ticks(std::chrono::microseconds(1001));
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(2), ticks_1001us);
}

TEST_CASE("ticks() converts nanoseconds", "[idfxx][chrono]") {
    // Any non-zero nanoseconds should round up to at least 1ms worth of ticks
    TickType_t ticks_1ns = ticks(std::chrono::nanoseconds(1));
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(1), ticks_1ns);

    // 1 million nanoseconds = 1 millisecond exactly
    TickType_t ticks_1ms = ticks(std::chrono::nanoseconds(1000000));
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(1), ticks_1ms);
}

TEST_CASE("ticks() handles chrono literals", "[idfxx][chrono]") {
    // Test various chrono literals work correctly
    auto ticks_ms = ticks(250ms);
    auto ticks_s = ticks(2s);

    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(250), ticks_ms);
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(2000), ticks_s);
}

TEST_CASE("ticks() handles duration arithmetic", "[idfxx][chrono]") {
    auto duration = 1s + 500ms;
    TickType_t ticks_duration = ticks(duration);
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(1500), ticks_duration);
}

TEST_CASE("ticks() with hours", "[idfxx][chrono]") {
    TickType_t ticks_1h = ticks(1h);
    TEST_ASSERT_EQUAL(pdMS_TO_TICKS(3600000), ticks_1h);
}

// =============================================================================
// Clocks
// =============================================================================

// Both clocks satisfy the C++20 Clock requirements
static_assert(std::chrono::is_clock_v<tick_clock>);
static_assert(std::chrono::is_clock_v<rtc_clock>);

// tick_clock counts in a signed 64-bit rep, so a deadline that has passed gives a negative difference
static_assert(std::is_same_v<tick_clock::rep, int64_t>);
static_assert(std::is_signed_v<decltype(tick_clock::now() - tick_clock::now())::rep>);

// rtc_clock counts microseconds in a signed 64-bit representation
static_assert(std::is_same_v<rtc_clock::duration, std::chrono::microseconds>);
static_assert(std::is_same_v<rtc_clock::period, std::micro>);
static_assert(std::is_signed_v<rtc_clock::rep>);
static_assert(sizeof(rtc_clock::rep) >= 8);
static_assert(rtc_clock::is_steady);
static_assert(std::is_same_v<decltype(rtc_clock::now()), rtc_clock::time_point>);
static_assert(noexcept(rtc_clock::now()));

// A time_point is constant-initialized, so it can be stored in RTC memory and survive deep sleep
RTC_DATA_ATTR constinit static rtc_clock::time_point rtc_saved_time_point;

TEST_CASE("rtc_clock::now() has advanced since power-on", "[idfxx][chrono]") {
    TEST_ASSERT_TRUE(rtc_clock::now().time_since_epoch() > rtc_clock::duration::zero());
}

TEST_CASE("rtc_clock::now() never runs backward", "[idfxx][chrono]") {
    auto previous = rtc_clock::now();
    for (int i = 0; i < 1000; ++i) {
        auto current = rtc_clock::now();
        TEST_ASSERT_TRUE(current >= previous);
        previous = current;
    }
}

TEST_CASE("rtc_clock tracks steady_clock", "[idfxx][chrono]") {
    auto rtc_start = rtc_clock::now();
    auto steady_start = std::chrono::steady_clock::now();
    idfxx::delay(200ms);
    auto rtc_elapsed = rtc_clock::now() - rtc_start;
    auto steady_elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - steady_start);

    // The RTC slow clock is calibrated at boot but is not a precision source, and QEMU's
    // emulation of it runs about 10% fast. The tolerance only needs to catch scale errors.
    auto rtc_us = static_cast<int32_t>(rtc_elapsed.count());
    auto steady_us = static_cast<int32_t>(steady_elapsed.count());
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(150'000, rtc_us);
    TEST_ASSERT_INT32_WITHIN(steady_us / 4, steady_us, rtc_us);
}

TEST_CASE("rtc_clock time_point round-trips through RTC memory", "[idfxx][chrono]") {
    auto now = rtc_clock::now();
    rtc_saved_time_point = now;
    TEST_ASSERT_TRUE(rtc_saved_time_point == now);
    TEST_ASSERT_TRUE(rtc_clock::now() - rtc_saved_time_point >= rtc_clock::duration::zero());
}

// =============================================================================
// System time
// =============================================================================

// set_system_time accepts any sys_time duration
static_assert(std::is_same_v<decltype(try_set_system_time(std::chrono::sys_seconds{})), idfxx::result<void>>);
static_assert(std::is_same_v<
              decltype(try_set_system_time(std::chrono::sys_time<std::chrono::nanoseconds>{})),
              idfxx::result<void>>);

TEST_CASE("try_set_system_time() sets system_clock", "[idfxx][chrono]") {
    using namespace std::chrono;
    const auto original = system_clock::now();
    const auto steady_start = steady_clock::now();

    // 2024-02-29T12:34:56.789
    const auto target = sys_days{2024y / February / 29} + 12h + 34min + 56s + 789ms;
    TEST_ASSERT_TRUE(try_set_system_time(target).has_value());
    const auto now = system_clock::now();

    // Restore the original time, adjusted for the time spent in this test
    TEST_ASSERT_TRUE(try_set_system_time(original + (steady_clock::now() - steady_start)).has_value());

    const auto diff_ms = static_cast<int32_t>(duration_cast<milliseconds>(now - target).count());
    TEST_ASSERT_INT32_WITHIN(1000, 0, diff_ms);
}

TEST_CASE("try_set_system_time() rejects times before 1970", "[idfxx][chrono]") {
    using namespace std::chrono;
    const auto before = system_clock::now();

    auto r = try_set_system_time(sys_days{1970y / January / 1} - 1us);
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), r.error().value());

    // The system time is left unchanged
    const auto diff_ms = static_cast<int32_t>(duration_cast<milliseconds>(system_clock::now() - before).count());
    TEST_ASSERT_INT32_WITHIN(1000, 0, diff_ms);
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
TEST_CASE("set_system_time() sets system_clock", "[idfxx][chrono]") {
    using namespace std::chrono;
    const auto original = system_clock::now();
    const auto steady_start = steady_clock::now();

    // 2099-12-31T23:59:59
    const auto target = sys_days{2099y / December / 31} + 23h + 59min + 59s;
    set_system_time(target);
    const auto now = system_clock::now();

    set_system_time(original + (steady_clock::now() - steady_start));

    const auto diff_ms = static_cast<int32_t>(duration_cast<milliseconds>(now - target).count());
    TEST_ASSERT_INT32_WITHIN(1000, 0, diff_ms);
}
#endif

TEST_CASE("tick_clock::now() low 32 bits equal the tick count", "[idfxx][chrono]") {
    const TickType_t before = xTaskGetTickCount();
    const auto count = tick_clock::now().time_since_epoch().count();
    const TickType_t after = xTaskGetTickCount();

    const auto low = static_cast<uint32_t>(count);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(before, low);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(after, low);
}

TEST_CASE("tick_clock::now() advances across a delay", "[idfxx][chrono]") {
    const auto before = tick_clock::now();
    vTaskDelay(2);
    const auto after = tick_clock::now();

    TEST_ASSERT_TRUE(after > before);
    TEST_ASSERT_TRUE(after - before >= tick_clock::duration{1});
}

TEST_CASE("tick_clock deadline in the past gives a negative difference", "[idfxx][chrono]") {
    const auto past = tick_clock::now() - tick_clock::duration{5};
    TEST_ASSERT_TRUE(past - tick_clock::now() < tick_clock::duration::zero());
}

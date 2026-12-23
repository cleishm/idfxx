// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx::pwm
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "idfxx/pwm"
#include "unity.h"

#include <atomic>
#include <chrono>
#include <esp_partition.h>
#include <esp_private/esp_sleep_internal.h>
#include <esp_rom_sys.h>
#include <esp_sleep.h>
#include <functional>
#include <limits>
#include <memory>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using namespace idfxx::pwm;
using namespace quanta::frequency_literals;

static constexpr float nan_duty = std::numeric_limits<float>::quiet_NaN();

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// timer is a value type: copyable and movable. It is not default constructible, because it
// needs a number.
static_assert(!std::is_default_constructible_v<timer>);
static_assert(std::is_copy_constructible_v<timer>);
static_assert(std::is_copy_assignable_v<timer>);
static_assert(std::is_move_constructible_v<timer>);
static_assert(std::is_move_assignable_v<timer>);

// timer::config is an aggregate. The frequency has no default
static_assert(std::is_aggregate_v<timer::config>);
static_assert(!std::is_default_constructible_v<timer::config>);
static_assert(timer::config{.frequency = quanta::frequency::hertz{5000}}.resolution_bits == 13);
static_assert(timer::config{.frequency = quanta::frequency::hertz{5000}}.clk_source == clk_source::auto_select);

// Predefined timer constants have correct numbers
static_assert(timer_0.num() == 0);
static_assert(timer_1.num() == 1);
static_assert(timer_2.num() == 2);
static_assert(timer_3.num() == 3);

// Predefined timers default to low speed
static_assert(timer_0.speed_mode() == speed_mode::low_speed);
static_assert(timer_3.speed_mode() == speed_mode::low_speed);

#if SOC_LEDC_SUPPORT_HS_MODE
// High-speed timer constants
static_assert(hs_timer_0.num() == 0);
static_assert(hs_timer_0.speed_mode() == speed_mode::high_speed);
static_assert(hs_timer_3.num() == 3);
static_assert(hs_timer_3.speed_mode() == speed_mode::high_speed);
#endif


// output is non-copyable and move-only
static_assert(!std::is_default_constructible_v<output>);
static_assert(!std::is_copy_constructible_v<output>);
static_assert(!std::is_copy_assignable_v<output>);
static_assert(std::is_move_constructible_v<output>);
static_assert(std::is_move_assignable_v<output>);

// output_config is an aggregate with sensible defaults
static_assert(std::is_aggregate_v<output_config>);
static_assert(std::is_default_constructible_v<output_config>);

// hpoint has the type that set_duty_ticks takes
static_assert(std::is_same_v<decltype(output_config::hpoint), uint32_t>);


// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

TEST_CASE("timer try_configure with zero frequency returns error", "[idfxx][pwm][timer]") {
    auto tmr = timer_0;
    auto result = tmr.try_configure({.frequency = 0_Hz});
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), result.error().value());
}

TEST_CASE("timer try_configure with valid config succeeds", "[idfxx][pwm][timer]") {
    auto tmr = timer_0;
    auto result = tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13});
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_EQUAL(13, tmr.resolution_bits());
    TEST_ASSERT_EQUAL(1u << 13, tmr.max_ticks());
}

TEST_CASE("timer try_configure convenience overload succeeds", "[idfxx][pwm][timer]") {
    auto tmr = timer_1;
    auto result = tmr.try_configure(1000_Hz, 10);
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_EQUAL(10, tmr.resolution_bits());
}

TEST_CASE("timer frequency reads back configured value", "[idfxx][pwm][timer][hw]") {
    auto tmr = timer_0;
    auto result = tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13});
    TEST_ASSERT_TRUE(result.has_value());

    auto freq = tmr.frequency();
    // Frequency may differ slightly due to clock divider rounding
    TEST_ASSERT_INT_WITHIN(100, 5000, static_cast<int>(freq.count()));
}

TEST_CASE("timer unconfigured frequency returns zero", "[idfxx][pwm][timer][hw]") {
    auto tmr = timer_2;
    TEST_ASSERT_EQUAL(0, tmr.frequency().count());
}

TEST_CASE("timer period returns expected value", "[idfxx][pwm][timer][hw]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto p = tmr.period();
    // 1/5000 Hz = 200000 ns = 200 us
    TEST_ASSERT_INT_WITHIN(5000, 200000, static_cast<int>(p.count()));
}

TEST_CASE("timer tick_period returns expected value", "[idfxx][pwm][timer][hw]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto tp = tmr.tick_period();
    // period ~200000 ns / 8192 ticks ~= 24 ns
    TEST_ASSERT_INT_WITHIN(5, 24, static_cast<int>(tp.count()));
}

TEST_CASE("timer try_set_period changes frequency", "[idfxx][pwm][timer][hw]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    // Set period to 1 ms => 1000 Hz
    auto result = tmr.try_set_period(std::chrono::milliseconds{1});
    TEST_ASSERT_TRUE(result.has_value());

    auto freq = tmr.frequency();
    TEST_ASSERT_INT_WITHIN(50, 1000, static_cast<int>(freq.count()));
}

TEST_CASE("timer unconfigured period returns zero", "[idfxx][pwm][timer][hw]") {
    auto tmr = timer_2;
    TEST_ASSERT_EQUAL(0, tmr.period().count());
    TEST_ASSERT_EQUAL(0, tmr.tick_period().count());
}

TEST_CASE("timer try_pause and try_resume succeed", "[idfxx][pwm][timer]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto pause_result = tmr.try_pause();
    TEST_ASSERT_TRUE(pause_result.has_value());

    auto resume_result = tmr.try_resume();
    TEST_ASSERT_TRUE(resume_result.has_value());
}

TEST_CASE("timer try_reset succeeds", "[idfxx][pwm][timer]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = tmr.try_reset();
    TEST_ASSERT_TRUE(result.has_value());
}

TEST_CASE("try_start with unconfigured timer returns error", "[idfxx][pwm][output]") {
    auto tmr = timer_3;  // not configured
    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), result.error().value());
}

TEST_CASE("try_start with NC gpio returns error", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio::nc(), tmr, channel::ch_0);
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), result.error().value());
}

TEST_CASE("try_start with NaN duty returns error", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0, {.duty = nan_duty});
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), result.error().value());
    TEST_ASSERT_FALSE(is_active(channel::ch_0));
}

TEST_CASE("try_start with an out-of-range hpoint returns error", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0, {.hpoint = 1u << 13});
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), result.error().value());
    TEST_ASSERT_FALSE(is_active(channel::ch_0));
}

TEST_CASE("output try_set_duty_ticks with an out-of-range hpoint returns error", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0, {.hpoint = (1u << 13) - 1});
    TEST_ASSERT_TRUE(result.has_value());

    auto set_result = result->try_set_duty_ticks(0, 1u << 13);
    TEST_ASSERT_FALSE(set_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), set_result.error().value());
}

TEST_CASE("try_start with valid config succeeds", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(channel::ch_0), std::to_underlying(result->channel()));
}

TEST_CASE("output try_set_duty with ratio succeeds", "[idfxx][pwm][output][hw]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result.has_value());

    auto& out = *result;
    auto set_result = out.try_set_duty(0.5f);
    TEST_ASSERT_TRUE(set_result.has_value());
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.5f, out.duty());
}

TEST_CASE("output try_set_duty with NaN returns error", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0, {.duty = 0.5f});
    TEST_ASSERT_TRUE(result.has_value());

    auto& out = *result;
    auto ticks = out.duty_ticks();
    auto set_result = out.try_set_duty(nan_duty);
    TEST_ASSERT_FALSE(set_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), set_result.error().value());
    TEST_ASSERT_EQUAL(ticks, out.duty_ticks());
}

TEST_CASE("output try_fade_to with NaN returns error", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result.has_value());

    auto fade_result = result->try_fade_to(nan_duty, std::chrono::milliseconds{10});
    TEST_ASSERT_FALSE(fade_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), fade_result.error().value());
}

TEST_CASE("output fades with huge or negative durations start", "[idfxx][pwm][output][hw]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());

    auto& out = *result;
    // A negative duration is treated as zero, so waiting for the fade does not block
    auto start = std::chrono::steady_clock::now();
    auto negative = out.try_fade_to_duty_ticks(4096, std::chrono::milliseconds(-1), fade_mode::wait_done);
    auto elapsed = std::chrono::steady_clock::now() - start;
#if SOC_LEDC_SUPPORT_FADE_STOP
    // A fade that runs blocks the next fade on the channel until it ends, so each one is stopped.
    // Without fade stop, a huge fade could not be ended, so only the negative duration is tested.
    auto huge = out.try_fade_to(0.5f, std::chrono::hours::max());
    auto huge_stop = out.try_fade_stop();
    auto huge_double = out.try_fade_to_duty_ticks(1000, std::chrono::duration<double>(1e300));
    auto huge_double_stop = out.try_fade_stop();
#endif
    output::uninstall_fade_service();

    TEST_ASSERT_TRUE(negative.has_value());
#if SOC_LEDC_SUPPORT_FADE_STOP
    TEST_ASSERT_TRUE(huge.has_value());
    TEST_ASSERT_TRUE(huge_stop.has_value());
    TEST_ASSERT_TRUE(huge_double.has_value());
    TEST_ASSERT_TRUE(huge_double_stop.has_value());
#endif
    TEST_ASSERT_TRUE(elapsed < std::chrono::milliseconds(100));
}

TEST_CASE("output try_set_duty_ticks succeeds and reads back", "[idfxx][pwm][output][hw]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result.has_value());

    auto& out = *result;
    auto set_result = out.try_set_duty_ticks(4096);
    TEST_ASSERT_TRUE(set_result.has_value());
    TEST_ASSERT_EQUAL(4096u, out.duty_ticks());
}

TEST_CASE("output try_set_pulse_width succeeds", "[idfxx][pwm][output][hw]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result.has_value());

    auto& out = *result;
    // Set ~50% duty via pulse width (period ~200us, so 100us ~= 50%)
    auto set_result = out.try_set_pulse_width(std::chrono::microseconds{100});
    TEST_ASSERT_TRUE(set_result.has_value());

    // Verify pulse width reads back approximately correctly
    auto pw = out.pulse_width();
    TEST_ASSERT_INT_WITHIN(1000, 100000, static_cast<int>(pw.count()));
}

TEST_CASE("output try_stop succeeds", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result.has_value());

    auto stop_result = result->try_stop();
    TEST_ASSERT_TRUE(stop_result.has_value());
}

TEST_CASE("output move semantics", "[idfxx][pwm][output][hw]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result.has_value());

    // Move construct
    output moved(std::move(*result));
    TEST_ASSERT_EQUAL(std::to_underlying(channel::ch_0), std::to_underlying(moved.channel()));

    // Duty should work on moved-to object
    auto set_result = moved.try_set_duty(0.5f);
    TEST_ASSERT_TRUE(set_result.has_value());
}

TEST_CASE("output release prevents cleanup on destruction", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto ch = channel::ch_0;
    {
        auto result = try_start(idfxx::gpio_18, tmr, ch);
        TEST_ASSERT_TRUE(result.has_value());
        TEST_ASSERT_TRUE(is_active(ch));

        auto released_ch = result->release();
        TEST_ASSERT_EQUAL(std::to_underlying(ch), std::to_underlying(released_ch));
    }
    // Channel should still be active after output destroyed
    TEST_ASSERT_TRUE(is_active(ch));

    // Clean up via free stop
    auto stop_result = idfxx::pwm::try_stop(ch);
    TEST_ASSERT_TRUE(stop_result.has_value());
    TEST_ASSERT_FALSE(is_active(ch));
}

TEST_CASE("output is_active returns true for active output", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_TRUE(result->is_active());
}

TEST_CASE("output is_active returns false after release", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result.has_value());

    result->release();
    TEST_ASSERT_FALSE(result->is_active());

    idfxx::pwm::try_stop(channel::ch_0);
}

TEST_CASE("output is_active returns false after move", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result.has_value());

    output moved(std::move(*result));
    TEST_ASSERT_FALSE(result->is_active());
    TEST_ASSERT_TRUE(moved.is_active());
}

TEST_CASE("output is_active returns false after free function try_stop", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_TRUE(result->is_active());

    idfxx::pwm::try_stop(channel::ch_0);
    TEST_ASSERT_FALSE(result->is_active());
}

TEST_CASE("output is_active returns false after channel reused", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure({.frequency = 5000_Hz, .resolution_bits = 13}).has_value());

    auto result1 = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result1.has_value());
    result1->release();

    auto result2 = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(result2.has_value());

    TEST_ASSERT_FALSE(result1->is_active());
    TEST_ASSERT_TRUE(result2->is_active());
}

// =============================================================================
// Auto-allocating try_start tests
// =============================================================================

TEST_CASE("auto try_start with valid config succeeds", "[idfxx][pwm][auto][hw]") {
    auto result = try_start(idfxx::gpio_18, {.frequency = 5000_Hz, .resolution_bits = 13});
    TEST_ASSERT_TRUE(result.has_value());

    auto& out = *result;
    auto set_result = out.try_set_duty(0.5f);
    TEST_ASSERT_TRUE(set_result.has_value());
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.5f, out.duty());
}

TEST_CASE("auto try_start with NaN duty returns error", "[idfxx][pwm][auto]") {
    auto result = try_start(
        idfxx::gpio_18, {.frequency = 5000_Hz, .resolution_bits = 13}, {.duty = nan_duty}
    );
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), result.error().value());
}

TEST_CASE("auto try_start with NC gpio returns error", "[idfxx][pwm][auto]") {
    auto result = try_start(idfxx::gpio::nc(), {.frequency = 5000_Hz, .resolution_bits = 13});
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), result.error().value());
}

TEST_CASE("auto try_start reuses matching timer", "[idfxx][pwm][auto][hw]") {
    // Second output pin: the ESP32-C2 only has GPIO 0-20, so it uses a lower
    // pin than the default 21.
#ifdef CONFIG_IDF_TARGET_ESP32C2
    constexpr auto second_pin = idfxx::gpio_4;
#else
    constexpr auto second_pin = idfxx::gpio_21;
#endif
    auto result1 = try_start(idfxx::gpio_18, {.frequency = 5000_Hz, .resolution_bits = 13});
    TEST_ASSERT_TRUE(result1.has_value());

    auto result2 = try_start(second_pin, {.frequency = 5000_Hz, .resolution_bits = 13});
    TEST_ASSERT_TRUE(result2.has_value());

    // Both should be on the same timer
    auto tmr1 = get_timer(result1->channel());
    auto tmr2 = get_timer(result2->channel());
    TEST_ASSERT_TRUE(tmr1.has_value());
    TEST_ASSERT_TRUE(tmr2.has_value());
    TEST_ASSERT_TRUE(*tmr1 == *tmr2);

    // But different channels
    TEST_ASSERT_NOT_EQUAL(std::to_underlying(result1->channel()), std::to_underlying(result2->channel()));
}

TEST_CASE("auto try_start cleanup releases channel for reuse", "[idfxx][pwm][auto][hw]") {
    channel ch;
    {
        auto result = try_start(idfxx::gpio_18, {.frequency = 5000_Hz, .resolution_bits = 13});
        TEST_ASSERT_TRUE(result.has_value());
        ch = result->channel();
        TEST_ASSERT_TRUE(is_active(ch));
    }
    // Channel should be freed after output goes out of scope
    TEST_ASSERT_FALSE(is_active(ch));
}

// =============================================================================
// Shared clock tests
// =============================================================================

// The source that auto_select uses for 5 kHz at 13 bits, when no other timer is configured.
#if SOC_LEDC_SUPPORT_APB_CLOCK
static constexpr auto fast_source = clk_source::apb;
#else
static constexpr auto fast_source = clk_source::pll_div;
#endif

// A source that conflicts with fast_source, and that can make 1 kHz at 10 bits.
#if SOC_LEDC_SUPPORT_XTAL_CLOCK
static constexpr auto other_source = clk_source::xtal;
#else
static constexpr auto other_source = clk_source::rc_fast;
#endif

static void deconfigure_all_timers() {
    for (auto tmr : {timer{timer_0}, timer{timer_1}, timer{timer_2}, timer{timer_3}}) {
        TEST_ASSERT_TRUE(tmr.try_deconfigure().has_value());
        TEST_ASSERT_FALSE(tmr.is_configured());
    }
}

static void assert_error(idfxx::errc expected, const idfxx::result<void>& result) {
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(expected), result.error().value());
}

TEST_CASE("timer clk_source reports the selected source", "[idfxx][pwm][clock]") {
    deconfigure_all_timers();
    auto tmr = timer_0;
    TEST_ASSERT_FALSE(tmr.clk_source().has_value());

    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    TEST_ASSERT_TRUE(tmr.clk_source() == fast_source);

    // A timer does not conflict with its own previous configuration.
    TEST_ASSERT_TRUE(
        tmr.try_configure({.frequency = 1000_Hz, .resolution_bits = 10, .clk_source = other_source}).has_value()
    );
    TEST_ASSERT_TRUE(tmr.clk_source() == other_source);
    deconfigure_all_timers();
}

TEST_CASE("timer try_configure with a conflicting clock source returns error", "[idfxx][pwm][clock]") {
    deconfigure_all_timers();
    auto first = timer_0;
    auto second = timer_1;
    const timer::config conflicting{.frequency = 1000_Hz, .resolution_bits = 10, .clk_source = other_source};
    TEST_ASSERT_TRUE(first.try_configure(5000_Hz, 13).has_value());

    assert_error(idfxx::errc::invalid_state, second.try_configure(conflicting));
    TEST_ASSERT_FALSE(second.is_configured());

    auto out = try_start(idfxx::gpio_18, conflicting);
    TEST_ASSERT_FALSE(out.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), out.error().value());

    // The source is available once no other timer needs a different one.
    TEST_ASSERT_TRUE(first.try_deconfigure().has_value());
    TEST_ASSERT_TRUE(second.try_configure(conflicting).has_value());
    deconfigure_all_timers();
}

TEST_CASE("timer auto_select uses the clock source that is in use", "[idfxx][pwm][clock]") {
    deconfigure_all_timers();
    auto first = timer_0;
    auto second = timer_1;

    // On its own, the second configuration selects apb on some targets and xtal on others. Try it
    // with each source in use.
    for (auto source : {fast_source, other_source}) {
        TEST_ASSERT_TRUE(
            first.try_configure({.frequency = 2000_Hz, .resolution_bits = 10, .clk_source = source}).has_value()
        );
        TEST_ASSERT_TRUE(second.try_configure(1000_Hz, 10).has_value());
        TEST_ASSERT_TRUE(second.clk_source() == source);
        TEST_ASSERT_TRUE(second.try_deconfigure().has_value());
    }
    deconfigure_all_timers();
}

TEST_CASE("timer auto_select returns error if only a conflicting source fits", "[idfxx][pwm][clock]") {
    deconfigure_all_timers();
    auto first = timer_0;
    auto second = timer_1;
    TEST_ASSERT_TRUE(
        first.try_configure({.frequency = 1000_Hz, .resolution_bits = 10, .clk_source = other_source}).has_value()
    );

    // 5 kHz at 13 bits needs a source of at least 40.96 MHz.
    assert_error(idfxx::errc::invalid_state, second.try_configure(5000_Hz, 13));
    deconfigure_all_timers();
}

#if SOC_LEDC_SUPPORT_REF_TICK
TEST_CASE("timers can use apb and ref_tick together", "[idfxx][pwm][clock]") {
    deconfigure_all_timers();
    auto first = timer_0;
    auto second = timer_1;
    TEST_ASSERT_TRUE(
        first.try_configure({.frequency = 5000_Hz, .resolution_bits = 13, .clk_source = clk_source::apb}).has_value()
    );
    TEST_ASSERT_TRUE(
        second.try_configure({.frequency = 50_Hz, .resolution_bits = 10, .clk_source = clk_source::ref_tick})
            .has_value()
    );
    deconfigure_all_timers();
}
#endif

TEST_CASE("timer with a frequency that no source can make returns error", "[idfxx][pwm][clock]") {
    deconfigure_all_timers();
    auto tmr = timer_0;
    assert_error(idfxx::errc::fail, tmr.try_configure(1000000_Hz, 13));
    // The product of the frequency and the tick count does not fit in 32 bits.
    assert_error(idfxx::errc::fail, tmr.try_configure(4200000_Hz, 10));
    assert_error(idfxx::errc::fail, tmr.try_configure(quanta::frequency::hertz{int64_t{1} << 40}, 1));
    TEST_ASSERT_FALSE(tmr.is_configured());

    assert_error(idfxx::errc::invalid_state, tmr.try_set_frequency(1000_Hz));
    TEST_ASSERT_TRUE(tmr.try_configure(1000_Hz, 10).has_value());
    assert_error(idfxx::errc::fail, tmr.try_set_frequency(4200000_Hz));
    deconfigure_all_timers();
}

TEST_CASE("timer try_deconfigure with an active output returns error", "[idfxx][pwm][clock]") {
    deconfigure_all_timers();
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    {
        auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
        TEST_ASSERT_TRUE(out.has_value());
        assert_error(idfxx::errc::invalid_state, tmr.try_deconfigure());
        TEST_ASSERT_TRUE(tmr.is_configured());
    }
    deconfigure_all_timers();
}

TEST_CASE("auto try_start reuses a timer whose frequency is rounded", "[idfxx][pwm][auto][clock]") {
    deconfigure_all_timers();
    // The divider cannot make exactly 3 kHz at 13 bits.
    const timer::config cfg{.frequency = 3000_Hz, .resolution_bits = 13};
    {
        auto out1 = try_start(idfxx::gpio_18, cfg);
        auto out2 = try_start(idfxx::gpio_4, cfg);
        TEST_ASSERT_TRUE(out1.has_value());
        TEST_ASSERT_TRUE(out2.has_value());
        TEST_ASSERT_TRUE(get_timer(out1->channel()) == get_timer(out2->channel()));
    }
    deconfigure_all_timers();
}

TEST_CASE("auto try_start does not reuse a timer whose frequency changed", "[idfxx][pwm][auto][clock][hw]") {
    deconfigure_all_timers();
    const timer::config cfg{.frequency = 3000_Hz, .resolution_bits = 13};
    {
        auto out1 = try_start(idfxx::gpio_18, cfg);
        TEST_ASSERT_TRUE(out1.has_value());
        auto tmr = get_timer(out1->channel());
        TEST_ASSERT_TRUE(tmr.has_value());
        TEST_ASSERT_TRUE(tmr->try_set_frequency(1000_Hz).has_value());

        auto out2 = try_start(idfxx::gpio_4, cfg);
        TEST_ASSERT_TRUE(out2.has_value());
        TEST_ASSERT_FALSE(get_timer(out2->channel()) == tmr);
    }
    deconfigure_all_timers();
}

TEST_CASE("timer try_deconfigure with a released output returns error", "[idfxx][pwm][clock]") {
    deconfigure_all_timers();
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    {
        auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
        TEST_ASSERT_TRUE(out.has_value());
        out->release();
    }
    assert_error(idfxx::errc::invalid_state, tmr.try_deconfigure());
    TEST_ASSERT_TRUE(idfxx::pwm::try_stop(channel::ch_0).has_value());
    deconfigure_all_timers();
}

TEST_CASE("timer resolution cannot change while an output is active", "[idfxx][pwm][clock]") {
    deconfigure_all_timers();
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    {
        auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0, {.duty = 0.5f});
        TEST_ASSERT_TRUE(out.has_value());

        assert_error(idfxx::errc::invalid_state, tmr.try_configure(5000_Hz, 10));
        TEST_ASSERT_EQUAL(13, tmr.resolution_bits());

        // The frequency and the clock source can change, and the duty cycle stays the same.
        const timer::config changed{.frequency = 500_Hz, .resolution_bits = 13, .clk_source = other_source};
        TEST_ASSERT_TRUE(tmr.try_configure(changed).has_value());
        TEST_ASSERT_TRUE(tmr.clk_source() == other_source);
        TEST_ASSERT_TRUE(out->is_active());
        TEST_ASSERT_EQUAL_FLOAT(0.5f, out->duty());

        // A released channel is still active.
        out->release();
        assert_error(idfxx::errc::invalid_state, tmr.try_configure(5000_Hz, 10));

        // An output on another timer does not matter.
        auto other = timer_1;
        TEST_ASSERT_TRUE(other.try_configure(500_Hz, 13).has_value());
        TEST_ASSERT_TRUE(other.try_configure(500_Hz, 10).has_value());
    }
    TEST_ASSERT_TRUE(idfxx::pwm::try_stop(channel::ch_0).has_value());
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 10).has_value());
    TEST_ASSERT_EQUAL(10, tmr.resolution_bits());
    deconfigure_all_timers();
}

#if SOC_LEDC_SUPPORT_XTAL_CLOCK
TEST_CASE("keep_alive output keeps a new clock source on in light sleep", "[idfxx][pwm][timer]") {
    deconfigure_all_timers();
    // The number of users that need each clock in light sleep.
    const int32_t* users = esp_sleep_sub_mode_dump_config(nullptr);
    const auto xtal = users[ESP_SLEEP_DIG_USE_XTAL_MODE];
    const auto rc_fast = users[ESP_SLEEP_DIG_USE_RC_FAST_MODE];
    // Under QEMU, every channel reads as connected to timer 0. The driver then skips a change to it.
    auto tmr = timer_1;
    {
        TEST_ASSERT_TRUE(tmr.try_configure({1000_Hz, 10, clk_source::xtal}).has_value());
        auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0, {.sleep_mode = sleep_mode::keep_alive});
        TEST_ASSERT_TRUE(out.has_value());
        TEST_ASSERT_EQUAL(xtal + 1, users[ESP_SLEEP_DIG_USE_XTAL_MODE]);

        TEST_ASSERT_TRUE(tmr.try_configure({1000_Hz, 10, clk_source::rc_fast}).has_value());
        TEST_ASSERT_EQUAL(xtal, users[ESP_SLEEP_DIG_USE_XTAL_MODE]);
        TEST_ASSERT_EQUAL(rc_fast + 1, users[ESP_SLEEP_DIG_USE_RC_FAST_MODE]);

        // A source that stops in light sleep does not need a user.
        TEST_ASSERT_TRUE(tmr.try_configure({1000_Hz, 10, fast_source}).has_value());
        TEST_ASSERT_EQUAL(rc_fast, users[ESP_SLEEP_DIG_USE_RC_FAST_MODE]);
        TEST_ASSERT_TRUE(tmr.try_configure({1000_Hz, 10, clk_source::xtal}).has_value());
        TEST_ASSERT_EQUAL(xtal + 1, users[ESP_SLEEP_DIG_USE_XTAL_MODE]);
        TEST_ASSERT_TRUE(tmr.try_configure({1000_Hz, 10, clk_source::rc_fast}).has_value());
    }
    deconfigure_all_timers();
    TEST_ASSERT_EQUAL(xtal, users[ESP_SLEEP_DIG_USE_XTAL_MODE]);
    TEST_ASSERT_EQUAL(rc_fast, users[ESP_SLEEP_DIG_USE_RC_FAST_MODE]);
}
#endif

TEST_CASE("keep_alive output keeps its clock when another timer is deconfigured", "[idfxx][pwm][timer][hw]") {
    deconfigure_all_timers();
    // The number of users that need the clock in light sleep.
    const int32_t* users = esp_sleep_sub_mode_dump_config(nullptr);
    const auto rc_fast = users[ESP_SLEEP_DIG_USE_RC_FAST_MODE];
    auto first = timer_0;
    auto second = timer_1;
    TEST_ASSERT_TRUE(first.try_configure({1000_Hz, 10, clk_source::rc_fast}).has_value());
    TEST_ASSERT_TRUE(second.try_configure({500_Hz, 10, clk_source::rc_fast}).has_value());
    {
        // The clock is already kept on when the second output starts.
        auto old = try_start(idfxx::gpio_4, second, channel::ch_1, {.sleep_mode = sleep_mode::keep_alive});
        TEST_ASSERT_TRUE(old.has_value());
        auto out = try_start(idfxx::gpio_18, first, channel::ch_0, {.sleep_mode = sleep_mode::keep_alive});
        TEST_ASSERT_TRUE(out.has_value());
        const auto frequency = first.frequency();
        old = idfxx::error(idfxx::errc::fail);
        TEST_ASSERT_TRUE(second.try_deconfigure().has_value());
        TEST_ASSERT_TRUE(first.frequency() == frequency);
        TEST_ASSERT_EQUAL(rc_fast + 1, users[ESP_SLEEP_DIG_USE_RC_FAST_MODE]);
    }
    deconfigure_all_timers();
}

TEST_CASE("auto try_start that fails does not keep a timer", "[idfxx][pwm][auto][clock]") {
    deconfigure_all_timers();
    auto out = try_start(
        idfxx::gpio_18, {.frequency = 5000_Hz, .resolution_bits = 13}, {.hpoint = 1u << 13}
    );
    TEST_ASSERT_FALSE(out.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), out.error().value());
    for (auto tmr : {timer{timer_0}, timer{timer_1}, timer{timer_2}, timer{timer_3}}) {
        TEST_ASSERT_FALSE(tmr.is_configured());
    }
}

// =============================================================================
// Channel ownership tests
// =============================================================================

static void assert_inactive(output& out) {
    TEST_ASSERT_FALSE(out.is_active());
    TEST_ASSERT_EQUAL_FLOAT(0.0f, out.duty());
    TEST_ASSERT_EQUAL(0u, out.duty_ticks());
    assert_error(idfxx::errc::invalid_state, out.try_set_duty(0.5f));
    assert_error(idfxx::errc::invalid_state, out.try_set_duty_ticks(1));
    assert_error(idfxx::errc::invalid_state, out.try_set_duty_ticks(1, 0));
    assert_error(idfxx::errc::invalid_state, out.try_fade_to_duty_ticks(1, std::chrono::milliseconds(1)));
    assert_error(idfxx::errc::invalid_state, out.try_fade_with_step(1, 1, 1));
    assert_error(idfxx::errc::invalid_state, out.try_register_fade_end_callback([] {}));
    assert_error(idfxx::errc::invalid_state, out.try_register_fade_end_callback(nullptr));
    assert_error(idfxx::errc::invalid_state, out.try_stop());
}

TEST_CASE("output that lost its channel cannot control it", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());

    auto first = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(first.has_value());
    TEST_ASSERT_TRUE(idfxx::pwm::try_stop(channel::ch_0).has_value());
    assert_inactive(*first);

    auto second = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(second.has_value());
    assert_inactive(*first);
    TEST_ASSERT_TRUE(second->is_active());
}

TEST_CASE("output try_set_duty_ticks with an out-of-range duty returns error", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());

    TEST_ASSERT_TRUE(out->try_set_duty_ticks(1u << 13).has_value());
    assert_error(idfxx::errc::invalid_arg, out->try_set_duty_ticks((1u << 13) + 1));
    assert_error(idfxx::errc::invalid_arg, out->try_set_duty_ticks((1u << 13) + 1, 0));
    TEST_ASSERT_EQUAL(1u << 13, out->duty_ticks());
}

TEST_CASE("channel functions reject an invalid channel", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    for (int number : {-1, SOC_LEDC_CHANNEL_NUM}) {
        auto ch = static_cast<channel>(number);
        auto out = try_start(idfxx::gpio_18, tmr, ch);
        TEST_ASSERT_FALSE(out.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), out.error().value());
        assert_error(idfxx::errc::invalid_arg, idfxx::pwm::try_stop(ch));
        TEST_ASSERT_FALSE(is_active(ch));
        TEST_ASSERT_FALSE(get_timer(ch).has_value());
    }
}

TEST_CASE("timer try_set_period rejects a period that whole hertz cannot express", "[idfxx][pwm][timer]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(1000_Hz, 10).has_value());
    assert_error(idfxx::errc::fail, tmr.try_set_period(1500ms));
    assert_error(idfxx::errc::fail, tmr.try_set_period(std::chrono::hours::max()));
    assert_error(idfxx::errc::invalid_arg, tmr.try_set_period(0ms));
}

TEST_CASE("auto try_start does not use a paused timer", "[idfxx][pwm][auto]") {
    deconfigure_all_timers();
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(1000_Hz, 10).has_value());
    TEST_ASSERT_TRUE(tmr.try_pause().has_value());
    {
        auto out = try_start(idfxx::gpio_18, {.frequency = 1000_Hz, .resolution_bits = 10});
        TEST_ASSERT_TRUE(out.has_value());
        TEST_ASSERT_FALSE(out->timer() == tmr);
    }
    TEST_ASSERT_TRUE(tmr.try_resume().has_value());
    {
        auto out = try_start(idfxx::gpio_18, {.frequency = 1000_Hz, .resolution_bits = 10});
        TEST_ASSERT_TRUE(out.has_value());
        TEST_ASSERT_TRUE(out->timer() == tmr);
    }
    deconfigure_all_timers();
}

#if CONFIG_IDF_TARGET_ESP32S3 // the pins are free on this target
TEST_CASE("auto try_start replaces the output on its pin if every channel is in use", "[idfxx][pwm][auto]") {
    deconfigure_all_timers();
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(1000_Hz, 10).has_value());
    const idfxx::gpio pins[] = {
        idfxx::gpio_4, idfxx::gpio_5, idfxx::gpio_6, idfxx::gpio_7,
        idfxx::gpio_15, idfxx::gpio_16, idfxx::gpio_17, idfxx::gpio_18,
    };
    std::vector<output> outputs;
    for (int c = 0; c < SOC_LEDC_CHANNEL_NUM; ++c) {
        auto out = try_start(pins[c], tmr, static_cast<channel>(c));
        TEST_ASSERT_TRUE(out.has_value());
        outputs.push_back(std::move(*out));
    }
    auto none = try_start(idfxx::gpio_21, {.frequency = 1000_Hz, .resolution_bits = 10});
    TEST_ASSERT_FALSE(none.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::not_found), none.error().value());

    auto replaced = try_start(pins[2], {.frequency = 1000_Hz, .resolution_bits = 10});
    TEST_ASSERT_TRUE(replaced.has_value());
    TEST_ASSERT_EQUAL(2, std::to_underlying(replaced->channel()));
    TEST_ASSERT_FALSE(outputs[2].is_active());

    outputs.clear();
    TEST_ASSERT_TRUE(replaced->is_active());
    replaced = idfxx::error(idfxx::errc::fail);
    deconfigure_all_timers();
}
#endif

TEST_CASE("output on a pin that is in use replaces the old output", "[idfxx][pwm][auto]") {
    const timer::config slow{.frequency = 1000_Hz, .resolution_bits = 10};
    const timer::config fast{.frequency = 2000_Hz, .resolution_bits = 10};
    auto pin = idfxx::gpio_18;
    deconfigure_all_timers();
    {
        auto first = try_start(pin, slow);
        TEST_ASSERT_TRUE(first.has_value());
        auto second = try_start(pin, fast);
        TEST_ASSERT_TRUE(second.has_value());
        assert_inactive(*first);
        TEST_ASSERT_TRUE(second->is_active());

        // The assignment destroys the old output after the new one starts.
        output out = std::move(*second);
        auto third = try_start(pin, slow);
        TEST_ASSERT_TRUE(third.has_value());
        out = std::move(*third);
        TEST_ASSERT_TRUE(out.is_active());
    }
    deconfigure_all_timers();
}

// QEMU does not report whether a pin is an output.
TEST_CASE("output keeps its pin when the old output is destroyed", "[idfxx][pwm][auto][hw]") {
    auto pin = idfxx::gpio_18;
    deconfigure_all_timers();
    {
        auto out = try_start(pin, {.frequency = 1000_Hz, .resolution_bits = 10});
        TEST_ASSERT_TRUE(out.has_value());
        out = try_start(pin, {.frequency = 2000_Hz, .resolution_bits = 10});
        TEST_ASSERT_TRUE(out.has_value());
        TEST_ASSERT_TRUE(out->is_active());
        TEST_ASSERT_TRUE(pin.get_state().output_enabled);
    }
    deconfigure_all_timers();
}

#if !SOC_LEDC_SUPPORT_SLEEP_RETENTION
TEST_CASE("try_start that fails in the driver leaves the channel inactive", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto first = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(first.has_value());

    // The driver does not support this sleep mode on these targets.
    auto second = try_start(idfxx::gpio_18, tmr, channel::ch_0, {.sleep_mode = sleep_mode::no_alive_allow_pd});
    TEST_ASSERT_FALSE(second.has_value());
    TEST_ASSERT_FALSE(first->is_active());
    TEST_ASSERT_FALSE(is_active(channel::ch_0));
}
#endif

// Pulls the pin away from the expected level, so that the level only reads back if the pin is driven.
static void assert_driven(idfxx::gpio pin, idfxx::gpio::level expected) {
    using idfxx::gpio;
    TEST_ASSERT_TRUE(pin.get_state().output_enabled);
    auto pull = expected == gpio::level::high ? gpio::pull_mode::pulldown : gpio::pull_mode::pullup;
    TEST_ASSERT_TRUE(pin.try_set_pull_mode(pull).has_value());
    pin.input_enable();
    vTaskDelay(1);
    TEST_ASSERT_EQUAL(std::to_underlying(expected), std::to_underlying(pin.get_level()));
    pin.reset();
}

TEST_CASE("stopped output drives the idle level", "[idfxx][pwm][output][hw]") {
    using level = idfxx::gpio::level;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto pin = idfxx::gpio_18;

    TEST_ASSERT_TRUE(try_start(pin, tmr, channel::ch_0).has_value());
    assert_driven(pin, level::low);

    TEST_ASSERT_TRUE(try_start(pin, tmr, channel::ch_0, {.output_invert = true}).has_value());
    assert_driven(pin, level::high);

    auto out = try_start(pin, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(idfxx::pwm::try_stop(channel::ch_0, speed_mode::low_speed, level::high).has_value());
    assert_driven(pin, level::high);

    // A new output on the channel leaves the old pin at its idle level.
    {
        auto old = try_start(pin, tmr, channel::ch_0, {.duty = 1.0f});
        TEST_ASSERT_TRUE(old.has_value());
        auto next = try_start(idfxx::gpio_4, tmr, channel::ch_0);
        TEST_ASSERT_TRUE(next.has_value());
        assert_driven(pin, level::low);
    }

    // The destructor keeps the level that stop() set, also after a move.
    {
        auto stopped = try_start(pin, tmr, channel::ch_0);
        TEST_ASSERT_TRUE(stopped.has_value());
        TEST_ASSERT_TRUE(stopped->try_stop(level::high).has_value());
        output moved = std::move(*stopped);
    }
    assert_driven(pin, level::high);

    // A new duty starts the output again, so the level no longer applies.
    {
        auto restarted = try_start(pin, tmr, channel::ch_0);
        TEST_ASSERT_TRUE(restarted.has_value());
        TEST_ASSERT_TRUE(restarted->try_stop(level::high).has_value());
        TEST_ASSERT_TRUE(restarted->try_set_duty(0.5f).has_value());
    }
    assert_driven(pin, level::low);
}

#if !SOC_LEDC_SUPPORT_SLEEP_RETENTION
TEST_CASE("pin keeps the idle level of the old output if a start fails", "[idfxx][pwm][output][hw]") {
    using level = idfxx::gpio::level;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto pin = idfxx::gpio_18;

    // The driver does not support this sleep mode on these targets. The new output uses the channel
    // of the old one, and then another channel.
    for (auto ch : {channel::ch_0, channel::ch_1}) {
        auto old = try_start(pin, tmr, channel::ch_0);
        TEST_ASSERT_TRUE(old.has_value());
        TEST_ASSERT_TRUE(old->try_stop(level::high).has_value());
        TEST_ASSERT_FALSE(try_start(pin, tmr, ch, {.sleep_mode = sleep_mode::no_alive_allow_pd}).has_value());
        TEST_ASSERT_FALSE(old->is_active());
        assert_driven(pin, level::high);
    }
}
#endif

TEST_CASE("output pulse width conversions are accurate", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());

    TEST_ASSERT_TRUE(out->try_set_pulse_width(100us).has_value());
    TEST_ASSERT_INT_WITHIN(4, 4096, static_cast<int>(out->duty_ticks()));
    TEST_ASSERT_INT_WITHIN(100, 100000, static_cast<int>(out->pulse_width().count()));

    // A width outside the period is clamped.
    TEST_ASSERT_TRUE(out->try_set_pulse_width(1h).has_value());
    TEST_ASSERT_EQUAL(1u << 13, out->duty_ticks());
    TEST_ASSERT_TRUE(out->try_set_pulse_width(-1us).has_value());
    TEST_ASSERT_EQUAL(0u, out->duty_ticks());
}

TEST_CASE("output at the widest resolution can be set to full duty", "[idfxx][pwm][output]") {
    deconfigure_all_timers();
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(10_Hz, SOC_LEDC_TIMER_BIT_WIDTH).has_value());
    {
        auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0, {.duty = 1.0f});
        TEST_ASSERT_TRUE(out.has_value());
        TEST_ASSERT_EQUAL(tmr.max_ticks(), out->duty_ticks());
        TEST_ASSERT_TRUE(out->try_set_duty(1.0f).has_value());
        TEST_ASSERT_EQUAL(tmr.max_ticks(), out->duty_ticks());
    }
    deconfigure_all_timers();
}

TEST_CASE("fade-end callback is not called after release", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    static std::atomic<int> calls;
    calls = 0;
    {
        auto released = try_start(idfxx::gpio_18, tmr, channel::ch_0);
        TEST_ASSERT_TRUE(released.has_value());
        TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());
        auto registered = released->try_register_fade_end_callback([] { calls = calls + 1; });
        TEST_ASSERT_TRUE(registered.has_value());
        TEST_ASSERT_TRUE(released->try_fade_to(0.5f, 20ms, fade_mode::wait_done).has_value());
        vTaskDelay(pdMS_TO_TICKS(50));
        TEST_ASSERT_EQUAL(1, calls);
        released->release();
    }
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(out->try_fade_to(0.5f, 20ms, fade_mode::wait_done).has_value());
    output::uninstall_fade_service();
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(1, calls);
}

TEST_CASE("fade-end callback can use its output", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());

    // Each call starts the next fade. The last call replaces the callback that is running.
    std::atomic<int> calls = 0;
    std::atomic<bool> replaced = false;
    std::atomic<bool> failed = false;
    auto registered = out->try_register_fade_end_callback([&, step = 0]() mutable {
        ++step;
        calls = step;
        if (step == 3) {
            failed = failed || !out->try_register_fade_end_callback([&] { replaced = true; });
        }
        failed = failed || !out->try_fade_to((step % 2) == 0 ? 1.0f : 0.0f, 20ms);
    });
    TEST_ASSERT_TRUE(registered.has_value());
    TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 20ms).has_value());
    vTaskDelay(pdMS_TO_TICKS(500));
    output::uninstall_fade_service();

    TEST_ASSERT_FALSE(failed);
    TEST_ASSERT_EQUAL(3, calls);
    TEST_ASSERT_TRUE(replaced);
}

TEST_CASE("fade-end callback can destroy its output", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());

    std::atomic<int> calls = 0;
    auto token = std::make_shared<int>(0);
    auto registered = out->try_register_fade_end_callback([&, token] {
        out = idfxx::error(idfxx::errc::fail);
        // The captures are still valid.
        calls += static_cast<int>(token.use_count() > 1);
    });
    TEST_ASSERT_TRUE(registered.has_value());
    TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 20ms).has_value());
    vTaskDelay(pdMS_TO_TICKS(200));
    output::uninstall_fade_service();

    TEST_ASSERT_EQUAL(1, calls);
    TEST_ASSERT_FALSE(is_active(channel::ch_0));
    TEST_ASSERT_EQUAL(1, token.use_count());
}

TEST_CASE("output waits for its fade-end callback when it is released", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());

    std::atomic<bool> started = false;
    std::atomic<bool> finished = false;
    auto token = std::make_shared<int>(0);
    auto registered = out->try_register_fade_end_callback([&, token] {
        started = true;
        vTaskDelay(pdMS_TO_TICKS(200));
        // The output no longer owns the channel, but the object is still valid.
        finished = !out->is_active();
    });
    TEST_ASSERT_TRUE(registered.has_value());
    TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 20ms, fade_mode::wait_done).has_value());
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_FALSE(finished);
    // Release waits in the same way as the destructor, and the object stays valid for the callback.
    out->release();
    TEST_ASSERT_TRUE(finished);
    TEST_ASSERT_EQUAL(1, token.use_count());
    TEST_ASSERT_TRUE(try_stop(channel::ch_0).has_value());
    output::uninstall_fade_service();
}

TEST_CASE("output waits for a fade-end callback that unregistered itself", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());
    const std::function<void(output&)> actions[] = {
        [](output& out) { std::ignore = out.try_register_fade_end_callback(nullptr); },
        [](output& out) { std::ignore = out.try_register_fade_end_callback([] {}); },
        [](output& out) { out.release(); },
    };
    for (const auto& action : actions) {
        std::atomic<bool> started = false;
        std::atomic<bool> finished = false;
        auto token = std::make_shared<int>(0);
        {
            auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
            TEST_ASSERT_TRUE(out.has_value());
            auto registered = out->try_register_fade_end_callback([&, token] {
                action(*out);
                started = true;
                vTaskDelay(pdMS_TO_TICKS(100));
                finished = true;
            });
            TEST_ASSERT_TRUE(registered.has_value());
            TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 20ms, fade_mode::wait_done).has_value());
            vTaskDelay(pdMS_TO_TICKS(50));
            TEST_ASSERT_TRUE(started);
            TEST_ASSERT_FALSE(finished);
        }
        TEST_ASSERT_TRUE(finished);
        TEST_ASSERT_EQUAL(1, token.use_count());
        TEST_ASSERT_TRUE(try_stop(channel::ch_0).has_value());
    }
    output::uninstall_fade_service();
}

TEST_CASE("fade-end callback runs after a fade that ends during a flash write", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    const auto* partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "log");
    TEST_ASSERT_NOT_NULL(partition);
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());
    std::atomic<int> calls = 0;
    TEST_ASSERT_TRUE(out->try_register_fade_end_callback([&] { ++calls; }).has_value());

    // The flash cache is disabled for most of the erase. Different fade times make it likely that a
    // fade ends in that time.
    constexpr int fades = 10;
    for (int i = 0; i < fades; ++i) {
        const auto duration = std::chrono::milliseconds(10 + 7 * i);
        TEST_ASSERT_TRUE(out->try_fade_to((i % 2) == 0 ? 1.0f : 0.0f, duration).has_value());
        TEST_ASSERT_EQUAL(ESP_OK, esp_partition_erase_range(partition, 0, partition->size));
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    output::uninstall_fade_service();
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(fades, calls);
}

#if SOC_LEDC_SUPPORT_FADE_STOP
TEST_CASE("output duty after a stopped fade is the actual duty", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());

    TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 2s).has_value());
    vTaskDelay(pdMS_TO_TICKS(200));
    auto stopped = out->try_fade_stop();
    auto ticks = out->duty_ticks();
    output::uninstall_fade_service();

    TEST_ASSERT_TRUE(stopped.has_value());
    TEST_ASSERT_TRUE(ticks > 0 && ticks < (1u << 12));
}
#endif

#if SOC_LEDC_SUPPORT_FADE_STOP
TEST_CASE("output set_duty and stop end a fade in progress", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());

    TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 2s).has_value());
    const auto start = std::chrono::steady_clock::now();
    TEST_ASSERT_TRUE(out->try_set_duty(0.25f).has_value());
    TEST_ASSERT_TRUE(std::chrono::steady_clock::now() - start < 200ms);
    TEST_ASSERT_EQUAL_FLOAT(0.25f, out->duty());

    // fade_stop() must not start a stopped output again.
    TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 2s).has_value());
    TEST_ASSERT_TRUE(out->try_stop(idfxx::gpio::level::high).has_value());
    TEST_ASSERT_TRUE(out->try_fade_stop().has_value());
    output::uninstall_fade_service();
    out = idfxx::error(idfxx::errc::fail);
    assert_driven(idfxx::gpio_18, idfxx::gpio::level::high);
}
#endif

TEST_CASE("fade-end callback is not called for a fade that stop() ends", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());
    static std::atomic<int> calls;
    calls = 0;
    auto registered = out->try_register_fade_end_callback([] { calls = calls + 1; });
    TEST_ASSERT_TRUE(registered.has_value());

    TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 200ms).has_value());
    TEST_ASSERT_TRUE(out->try_stop().has_value());
    vTaskDelay(pdMS_TO_TICKS(400));
    TEST_ASSERT_EQUAL(0, calls);
    // The callback is called again for the next fade.
    TEST_ASSERT_TRUE(out->try_fade_to(0.5f, 50ms, fade_mode::wait_done).has_value());
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(1, calls);
    output::uninstall_fade_service();
}

TEST_CASE("output try_fade_with_step with an out-of-range step returns error", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    assert_error(idfxx::errc::invalid_arg, out->try_fade_with_step(100, 0, 1));
    assert_error(idfxx::errc::invalid_arg, out->try_fade_with_step(100, 1024, 1));
    assert_error(idfxx::errc::invalid_arg, out->try_fade_with_step(100, 1, 0));
    assert_error(idfxx::errc::invalid_arg, out->try_fade_with_step(100, 1, 1024));
    assert_error(idfxx::errc::invalid_arg, out->try_fade_with_step(tmr.max_ticks() + 1, 1, 1));
}

#if SOC_LEDC_SUPPORT_FADE_STOP
TEST_CASE("a stopped fade releases the task that waits for it", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());

    const std::function<void(output&)> actions[] = {
        [](output& out) { TEST_ASSERT_TRUE(out.try_set_duty(0.25f).has_value()); },
        [](output& out) { TEST_ASSERT_TRUE(out.try_fade_to(0.25f, 50ms, fade_mode::wait_done).has_value()); },
        [](output& out) { TEST_ASSERT_TRUE(out.try_fade_stop().has_value()); },
        [](output& out) { TEST_ASSERT_TRUE(out.try_stop().has_value()); },
        [](output& out) { TEST_ASSERT_TRUE(try_stop(out.channel()).has_value()); },
        [](output&) { output::uninstall_fade_service(); },
    };
    for (const auto& action : actions) {
        auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
        TEST_ASSERT_TRUE(out.has_value());
        TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());

        idfxx::result<void> faded;
        const auto start = std::chrono::steady_clock::now();
        std::thread waiting([&] { faded = out->try_fade_to(1.0f, 5s, fade_mode::wait_done); });
        vTaskDelay(pdMS_TO_TICKS(100));
        action(*out);
        waiting.join();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        output::uninstall_fade_service();

        TEST_ASSERT_TRUE(elapsed < 1s);
        TEST_ASSERT_FALSE(faded.has_value());
        TEST_ASSERT_TRUE(faded.error() == std::errc::operation_canceled);
    }
}

TEST_CASE("a new fade replaces the fade in progress", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());
    static std::atomic<int> calls;
    calls = 0;
    auto registered = out->try_register_fade_end_callback([] { calls = calls + 1; });
    TEST_ASSERT_TRUE(registered.has_value());

    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) {
        TEST_ASSERT_TRUE(out->try_fade_to((i % 2) == 0 ? 1.0f : 0.0f, 5s).has_value());
        vTaskDelay(1);
    }
    TEST_ASSERT_EQUAL(0, calls);
    TEST_ASSERT_TRUE(out->try_fade_to(0.5f, 50ms, fade_mode::wait_done).has_value());
    const auto elapsed = std::chrono::steady_clock::now() - start;
    output::uninstall_fade_service();

    TEST_ASSERT_TRUE(elapsed < 2s);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(1, calls);
    TEST_ASSERT_EQUAL(1u << 12, out->duty_ticks());
}
#else
TEST_CASE("output changes that wait for a fade fail when the timer pauses", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());

    TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 500ms).has_value());
    idfxx::result<void> changed;
    const auto start = std::chrono::steady_clock::now();
    std::thread waiting([&] { changed = out->try_set_duty(0.25f); });
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_TRUE(tmr.try_pause().has_value());
    waiting.join();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_ASSERT_TRUE(tmr.try_resume().has_value());
    output::uninstall_fade_service();

    TEST_ASSERT_TRUE(elapsed < 300ms);
    assert_error(idfxx::errc::invalid_state, changed);
}

TEST_CASE("output changes fail while the timer is paused", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());

    TEST_ASSERT_TRUE(tmr.try_pause().has_value());
    assert_error(idfxx::errc::invalid_state, out->try_set_duty(0.5f));
    assert_error(idfxx::errc::invalid_state, out->try_fade_to(0.5f, 20ms));
    auto other = try_start(idfxx::gpio_4, tmr, channel::ch_1);
    TEST_ASSERT_FALSE(other.has_value());
    TEST_ASSERT_TRUE(tmr.try_resume().has_value());
    TEST_ASSERT_TRUE(out->try_fade_to(0.5f, 20ms, fade_mode::wait_done).has_value());
    output::uninstall_fade_service();
}

TEST_CASE("output set_duty waits for the end of a fade", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());

    const auto start = std::chrono::steady_clock::now();
    TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 500ms).has_value());
    TEST_ASSERT_TRUE(out->try_set_duty(0.25f).has_value());
    TEST_ASSERT_TRUE(std::chrono::steady_clock::now() - start > 300ms);
    TEST_ASSERT_EQUAL_FLOAT(0.25f, out->duty());

    // The service is removed after the fade ends, so the output can be used again.
    TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 500ms).has_value());
    output::uninstall_fade_service();
    TEST_ASSERT_TRUE(out->try_set_duty(0.5f).has_value());
}

TEST_CASE("channel can be used again after its timer stops at once", "[idfxx][pwm][output][hw]") {
    deconfigure_all_timers();
    auto first = timer_0;
    auto second = timer_1;
    // The timer stops before its first period ends, so it does not apply the duty.
    TEST_ASSERT_TRUE(first.try_configure(1_Hz, 13).has_value());
    TEST_ASSERT_TRUE(try_start(idfxx::gpio_18, first, channel::ch_0).has_value());
    TEST_ASSERT_TRUE(first.try_deconfigure().has_value());
    TEST_ASSERT_TRUE(second.try_configure(5000_Hz, 13).has_value());
    // This blocks forever if the driver still waits for the first timer.
    TEST_ASSERT_TRUE(try_start(idfxx::gpio_18, second, channel::ch_0).has_value());
    deconfigure_all_timers();
}
#endif

TEST_CASE("channel can be used again after its output is destroyed during a fade", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    deconfigure_all_timers();
    auto first = timer_0;
    auto second = timer_1;
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());
    // A paused timer does not advance the fade.
    for (bool paused : {false, true}) {
        TEST_ASSERT_TRUE(first.try_configure(5000_Hz, 13).has_value());
        {
            auto out = try_start(idfxx::gpio_18, first, channel::ch_0);
            TEST_ASSERT_TRUE(out.has_value());
            TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 500ms).has_value());
            // The driver rejects this fade, and the first one goes on.
            TEST_ASSERT_FALSE(out->try_fade_with_step(100, 0, 1).has_value());
            if (paused) {
                TEST_ASSERT_TRUE(first.try_pause().has_value());
            }
        }
        TEST_ASSERT_TRUE(first.try_deconfigure().has_value());
        TEST_ASSERT_TRUE(second.try_configure(5000_Hz, 13).has_value());
        // This blocks forever if the driver still waits for the fade.
        TEST_ASSERT_TRUE(try_start(idfxx::gpio_18, second, channel::ch_0).has_value());
        TEST_ASSERT_TRUE(second.try_deconfigure().has_value());
    }
    output::uninstall_fade_service();
    deconfigure_all_timers();
}

#if SOC_LEDC_GAMMA_CURVE_FADE_SUPPORTED
TEST_CASE("output try_multi_fade with an out-of-range step returns error", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    const fade_param steps[] = {{.increasing = true, .cycle_num = 1, .scale = 1, .step_num = 1024}};
    assert_error(idfxx::errc::invalid_arg, out->try_multi_fade(0, steps));
}

TEST_CASE("output try_multi_fade outside the duty range returns error", "[idfxx][pwm][output]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 10).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    const fade_param above[] = {
        {.increasing = true, .cycle_num = 1, .scale = 5, .step_num = 205},
        {.increasing = false, .cycle_num = 1, .scale = 5, .step_num = 205},
    };
    const fade_param below[] = {
        {.increasing = false, .cycle_num = 1, .scale = 1, .step_num = 11},
        {.increasing = true, .cycle_num = 1, .scale = 1, .step_num = 11},
    };
    assert_error(idfxx::errc::invalid_arg, out->try_multi_fade(0, above));
    assert_error(idfxx::errc::invalid_arg, out->try_multi_fade(10, below));
    assert_error(idfxx::errc::invalid_arg, out->try_multi_fade(1025, below));
}

TEST_CASE("filled multi-fade steps at the widest resolution can be used", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    deconfigure_all_timers();
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(10_Hz, SOC_LEDC_TIMER_BIT_WIDTH).has_value());
    {
        auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
        TEST_ASSERT_TRUE(out.has_value());
        auto steps = out->try_fill_multi_fade_params(0, tmr.max_ticks(), 1, 2s, [](uint32_t duty) { return duty; });
        TEST_ASSERT_TRUE(steps.has_value());
        TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());
        auto faded = out->try_multi_fade(0, *steps);
        output::uninstall_fade_service();
        TEST_ASSERT_TRUE(faded.has_value());
    }
    deconfigure_all_timers();
}

TEST_CASE("filled multi-fade steps reach the end duty", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());

    // 8000 ticks in 300 cycles is not a whole number of ticks per cycle.
    auto steps = out->try_fill_multi_fade_params(0, 8000, 1, 60ms, [](uint32_t duty) { return duty; });
    TEST_ASSERT_TRUE(steps.has_value());
    uint32_t duty = 0;
    for (const auto& step : *steps) {
        TEST_ASSERT_TRUE(step.step_num > 0);
        duty += step.scale * step.step_num;
    }
    TEST_ASSERT_EQUAL(8000u, duty);
}

TEST_CASE("output duty after a multi-fade is the final duty", "[idfxx][pwm][output][hw]") {
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(5000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());

    const fade_param steps[] = {
        {.increasing = true, .cycle_num = 1, .scale = 10, .step_num = 100},
        {.increasing = false, .cycle_num = 1, .scale = 5, .step_num = 40},
    };
    auto faded = out->try_multi_fade(0, steps, fade_mode::wait_done);
    output::uninstall_fade_service();

    TEST_ASSERT_TRUE(faded.has_value());
    TEST_ASSERT_EQUAL(800u, out->duty_ticks());
}

TEST_CASE("output try_multi_fade replaces a change of the duty that has not ended", "[idfxx][pwm][output][hw]") {
    using namespace std::chrono_literals;
    auto tmr = timer_0;
    TEST_ASSERT_TRUE(tmr.try_configure(1000_Hz, 13).has_value());
    auto out = try_start(idfxx::gpio_18, tmr, channel::ch_0);
    TEST_ASSERT_TRUE(out.has_value());
    TEST_ASSERT_TRUE(output::try_install_fade_service().has_value());
    const fade_param steps[] = {
        {.increasing = true, .cycle_num = 1, .scale = 10, .step_num = 10},
        {.increasing = false, .cycle_num = 1, .scale = 5, .step_num = 10},
    };
    // The driver aborts if the interrupt of the earlier change arrives during the multi-fade. The
    // delays move the start of the multi-fade through the PWM period.
    for (uint32_t i = 0; i < 100; ++i) {
        if (i % 2 == 0) {
            TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 5s).has_value());
        } else {
            TEST_ASSERT_TRUE(out->try_set_duty(0.5f).has_value());
        }
        esp_rom_delay_us(i * 30);
        TEST_ASSERT_TRUE(out->try_multi_fade(0, steps, fade_mode::wait_done).has_value());
        TEST_ASSERT_EQUAL(50u, out->duty_ticks());
    }

    // The wait before a multi-fade takes real PWM periods.
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 10; ++i) {
        TEST_ASSERT_TRUE(out->try_multi_fade(0, steps).has_value());
    }
    TEST_ASSERT_TRUE(std::chrono::steady_clock::now() - start >= 20ms);

    // The interrupt of one change can end the next short fade early.
    for (uint32_t i = 0; i < 100; ++i) {
        TEST_ASSERT_TRUE(out->try_set_duty(0.5f).has_value());
        esp_rom_delay_us(i * 30);
        TEST_ASSERT_TRUE(out->try_fade_to(0.25f, 0ms, fade_mode::wait_done).has_value());
        TEST_ASSERT_TRUE(out->try_fade_to(0.75f, 0ms, fade_mode::wait_done).has_value());
        TEST_ASSERT_TRUE(out->try_multi_fade(0, steps, fade_mode::wait_done).has_value());
    }

    // A change can still have the period of the old frequency.
    for (uint32_t i = 0; i < 20; ++i) {
        TEST_ASSERT_TRUE(tmr.try_set_frequency(50_Hz).has_value());
        TEST_ASSERT_TRUE(out->try_set_duty(0.5f).has_value());
        vTaskDelay(pdMS_TO_TICKS(i));
        TEST_ASSERT_TRUE(tmr.try_set_frequency(1000_Hz).has_value());
        TEST_ASSERT_TRUE(out->try_multi_fade(0, steps, fade_mode::wait_done).has_value());
    }

    // A multi-fade that is rejected does not stop the fade in progress.
    TEST_ASSERT_TRUE(out->try_fade_to(1.0f, 200ms).has_value());
    TEST_ASSERT_TRUE(tmr.try_pause().has_value());
    assert_error(idfxx::errc::invalid_state, out->try_multi_fade(0, steps));
    TEST_ASSERT_EQUAL(tmr.max_ticks(), out->duty_ticks());
    TEST_ASSERT_TRUE(tmr.try_resume().has_value());
    output::uninstall_fade_service();
}
#endif

// =============================================================================
// to_string tests
// =============================================================================

TEST_CASE("to_string(timer) returns expected values", "[idfxx][pwm][to_string]") {
    auto s = idfxx::to_string(timer_0);
    TEST_ASSERT_EQUAL_STRING("PWM_TIMER_0", s.c_str());
    s = idfxx::to_string(timer_3);
    TEST_ASSERT_EQUAL_STRING("PWM_TIMER_3", s.c_str());
}

TEST_CASE("to_string(channel) returns expected values", "[idfxx][pwm][to_string]") {
    auto s = idfxx::to_string(channel::ch_0);
    TEST_ASSERT_EQUAL_STRING("PWM_CH_0", s.c_str());
    s = idfxx::to_string(channel::ch_5);
    TEST_ASSERT_EQUAL_STRING("PWM_CH_5", s.c_str());
}

TEST_CASE("to_string(speed_mode) returns expected values", "[idfxx][pwm][to_string]") {
    auto s = idfxx::to_string(speed_mode::low_speed);
    TEST_ASSERT_EQUAL_STRING("low_speed", s.c_str());
}

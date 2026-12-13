// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/chrono>
 * @file chrono.hpp
 * @brief IDFXX chrono utilities.
 *
 * @addtogroup idfxx_core
 * @{
 * @defgroup idfxx_core_chrono Chrono Utilities
 * @brief std::chrono clocks and FreeRTOS tick conversions.
 *
 * Provides utilities for converting `std::chrono::duration` to FreeRTOS ticks,
 * std::chrono-compatible clocks over the FreeRTOS tick count and the RTC timer, and
 * setting the system wall-clock time.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/error>

#include <chrono>
#include <concepts>
#include <cstdint>
#include <esp_rtc_time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <limits>
#include <ratio>
#include <system_error>
#include <type_traits>
#include <utility>

/**
 * @brief ESP-IDF C++ chrono utilities.
 */
namespace idfxx::chrono {

/**
 * @headerfile <idfxx/chrono>
 * @brief Duration with picosecond resolution.
 *
 * Extends the standard `std::chrono` duration aliases below nanoseconds, for
 * quantities such as Wi-Fi FTM round-trip times.
 *
 * @code
 * idfxx::chrono::picoseconds rtt{12'500};
 * auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(rtt); // 12ns
 * @endcode
 */
using picoseconds = std::chrono::duration<int64_t, std::pico>;

/**
 * @brief Converts a std::chrono duration to FreeRTOS ticks.
 *
 * The function rounds the duration up to whole milliseconds. It then rounds the result down to
 * whole ticks.
 *
 * A zero or negative duration gives 0. A duration that is longer than the longest finite wait
 * gives `portMAX_DELAY - 1`. As a result, a finite duration never gives `portMAX_DELAY`, which
 * means to wait without a limit.
 *
 * @tparam Rep The representation type of the duration.
 * @tparam Period The period type of the duration.
 * @param d The duration to convert.
 * @return The number of ticks, from 0 to `portMAX_DELAY - 1`.
 */
template<class Rep, class Period>
[[nodiscard]] constexpr TickType_t ticks(const std::chrono::duration<Rep, Period>& d) {
    constexpr int64_t max_ticks = static_cast<int64_t>(portMAX_DELAY) - 1;
    constexpr int64_t hz = static_cast<int64_t>(configTICK_RATE_HZ);
    // The least number of milliseconds that gives max_ticks.
    constexpr int64_t max_ms = (max_ticks * 1000 + hz - 1) / hz;

    if (!(d > d.zero())) {
        return 0;
    }
    // A duration that is longer than max_ms gives max_ticks. For floating-point durations and
    // durations in milliseconds or coarser units, the check comes before the conversion to
    // milliseconds, so that the conversion cannot overflow. Integer durations are compared
    // without floating-point math.
    if constexpr (std::chrono::treat_as_floating_point_v<Rep>) {
        if (std::chrono::duration<double, std::milli>(d).count() > static_cast<double>(max_ms)) {
            return static_cast<TickType_t>(max_ticks);
        }
    } else if constexpr (!std::ratio_less_v<Period, std::milli>) {
        constexpr auto limit = std::chrono::floor<std::chrono::duration<int64_t, Period>>(
            std::chrono::milliseconds(max_ms)
        );
        if (d > limit) {
            return static_cast<TickType_t>(max_ticks);
        }
    }
    const int64_t ms = std::chrono::ceil<std::chrono::milliseconds>(d).count();
    if (ms >= max_ms) {
        return static_cast<TickType_t>(max_ticks);
    }
    return static_cast<TickType_t>(ms * hz / 1000);
}

/** @cond INTERNAL */
namespace detail {

// The longest timeout or remaining time that idfxx passes on. It is longer than any FreeRTOS wait.
// It can be added to a std::chrono::steady_clock time point without overflow.
inline constexpr std::chrono::hours max_timeout{24 * 365 * 100};

// Converts a timeout to whole milliseconds, rounded up, for code that takes the timeout in
// milliseconds. A zero or negative timeout gives 0, and so does NaN. A timeout of
// portMAX_DELAY - 1 ticks or longer gives max_timeout. The checks come before the conversion, so
// that the conversion cannot overflow.
template<class Rep, class Period>
[[nodiscard]] constexpr std::chrono::milliseconds
timeout_milliseconds(const std::chrono::duration<Rep, Period>& timeout) {
    if (!(timeout > timeout.zero())) {
        return std::chrono::milliseconds::zero();
    }
    if (ticks(timeout) >= portMAX_DELAY - 1) {
        return max_timeout;
    }
    return std::chrono::ceil<std::chrono::milliseconds>(timeout);
}

// Converts a duration to a whole number of units of ToPeriod, rounded up, for code that passes the
// count as an integer of type Int. A duration below the range of Int gives the lowest value of
// Int, and a duration above the range gives the highest value. NaN gives 0. Other durations keep
// their sign. The checks come before the conversion, so that the conversion cannot overflow.
template<std::integral Int, class ToPeriod = std::milli, class Rep, class Period>
    requires(sizeof(Int) <= 4)
[[nodiscard]] constexpr Int clamped_count(const std::chrono::duration<Rep, Period>& d) {
    using to_duration = std::chrono::duration<int64_t, ToPeriod>;
    constexpr int64_t lowest = std::numeric_limits<Int>::min();
    constexpr int64_t highest = std::numeric_limits<Int>::max();

    if constexpr (std::chrono::treat_as_floating_point_v<Rep>) {
        // Every count of Int is exact in a double, so that the comparisons are exact at the
        // limits.
        const double count = std::chrono::duration<double, ToPeriod>(d).count();
        if (count != count) {
            return 0;
        }
        if (count <= static_cast<double>(lowest)) {
            return static_cast<Int>(lowest);
        }
        if (count >= static_cast<double>(highest)) {
            return static_cast<Int>(highest);
        }
        const int64_t n = std::chrono::ceil<to_duration>(d).count();
        return static_cast<Int>(n < lowest ? lowest : (n > highest ? highest : n));
    } else if constexpr (std::ratio_less_v<Period, ToPeriod> &&
                         std::ratio_divide<Period, ToPeriod>::num == 1) {
        // A ToPeriod unit is a whole number of the duration's units. The conversion divides the
        // count, so it cannot overflow. The count is held in a type that is at least 64 bits
        // wide, so that the conversion keeps every count of Rep.
        using wide = std::chrono::duration<std::common_type_t<Rep, int64_t>, ToPeriod>;
        const auto n = std::chrono::ceil<wide>(d).count();
        if (std::cmp_less(n, lowest)) {
            return static_cast<Int>(lowest);
        }
        if (std::cmp_greater(n, highest)) {
            return static_cast<Int>(highest);
        }
        return static_cast<Int>(n);
    } else {
        // The comparisons are in the duration's own period, against the limits rounded down to
        // that period. A count that is above the lower limit and not above the upper limit
        // converts without overflow, and its rounded-up count is in the range of Int.
        using own_duration = std::chrono::duration<int64_t, Period>;
        constexpr int64_t low = std::chrono::floor<own_duration>(to_duration{lowest}).count();
        constexpr int64_t high = std::chrono::floor<own_duration>(to_duration{highest}).count();
        const Rep count = d.count();
        if (std::cmp_less_equal(count, low)) {
            return static_cast<Int>(lowest);
        }
        if (std::cmp_greater(count, high)) {
            return static_cast<Int>(highest);
        }
        return static_cast<Int>(
            std::chrono::ceil<to_duration>(own_duration{static_cast<int64_t>(count)}).count()
        );
    }
}

} // namespace detail
/** @endcond */

/**
 * @headerfile <idfxx/chrono>
 * @brief Steady clock based on the FreeRTOS tick count.
 *
 * Provides a std::chrono-compatible clock with tick-based precision. The tick rate is set by
 * `CONFIG_FREERTOS_HZ` (the FreeRTOS `configTICK_RATE_HZ`). The clock counts ticks from the
 * start of the scheduler.
 *
 * The count is a signed 64-bit value that continues past the point where the 32-bit FreeRTOS
 * tick count wraps to zero. As a result, the clock never runs backward. The difference
 * `deadline - tick_clock::now()` is negative when the deadline has passed.
 *
 * The low 32 bits of the count equal the value that `xTaskGetTickCount()` returns.
 *
 * @code
 * using namespace std::chrono_literals;
 * using idfxx::chrono::tick_clock;
 *
 * auto deadline = tick_clock::now() + 500ms;
 * while (tick_clock::now() < deadline) {
 *     poll();
 * }
 * @endcode
 */
struct tick_clock {
    using rep = int64_t;
    using period = std::ratio<1, configTICK_RATE_HZ>;
    using duration = std::chrono::duration<rep, period>;
    using time_point = std::chrono::time_point<tick_clock>;
    static constexpr bool is_steady = true;

    /**
     * @brief Returns the current tick count as a time_point.
     *
     * @return Current time as a time_point.
     *
     * @note Must not be called from ISR context. In an ISR, use `std::chrono::steady_clock`,
     *       `rtc_clock` or `esp_timer_get_time()`.
     */
    [[nodiscard]] static time_point now() noexcept {
        // The overflow count and the tick count are read together under the kernel lock, so
        // that a wrap of the tick count cannot happen between the two reads.
        TimeOut_t state;
        vTaskSetTimeOutState(&state);
        const auto overflows =
            static_cast<uint64_t>(static_cast<UBaseType_t>(state.xOverflowCount));
        const auto ticks = static_cast<uint64_t>(state.xTimeOnEntering);
        return time_point{duration{
            static_cast<rep>((overflows << std::numeric_limits<TickType_t>::digits) | ticks)
        }};
    }
};

/**
 * @headerfile <idfxx/chrono>
 * @brief Steady clock based on the RTC timer.
 *
 * Provides a std::chrono-compatible clock with microsecond resolution that counts from
 * the last power-on reset. The RTC timer keeps running through light sleep, deep sleep,
 * and every kind of reset other than power-on, so time points taken before a deep sleep
 * or a software reset remain comparable with those taken afterward. By contrast,
 * `std::chrono::steady_clock` restarts from zero at every boot (including wake-up from
 * deep sleep). `std::chrono::system_clock` jumps whenever the wall-clock time is set.
 *
 * The clock never runs backward. Its accuracy depends on the RTC slow clock source that is
 * selected in the project configuration. The default internal RC oscillator drifts with
 * temperature. An external 32 kHz crystal keeps accurate time. Recalibrating the slow
 * clock changes only the rate at which the clock advances from that point on.
 *
 * @code
 * using namespace std::chrono_literals;
 * using idfxx::chrono::rtc_clock;
 *
 * // Time since power-on, including time spent in deep sleep
 * auto uptime = rtc_clock::now().time_since_epoch();
 *
 * // Rate-limit an action across deep-sleep cycles: the time point is stored in RTC
 * // memory, so it survives the wake-up reset
 * RTC_DATA_ATTR static rtc_clock::time_point last_report;
 * if (rtc_clock::now() - last_report >= 1h) {
 *     send_report();
 *     last_report = rtc_clock::now();
 * }
 * @endcode
 */
struct rtc_clock {
    using duration = std::chrono::microseconds;
    using rep = duration::rep;
    using period = duration::period;
    using time_point = std::chrono::time_point<rtc_clock>;
    static constexpr bool is_steady = true;

    /**
     * @brief Returns the time elapsed since the last power-on reset as a time_point.
     *
     * Reading the RTC timer can take up to one RTC slow clock cycle (roughly 7 µs with the
     * internal RC oscillator, 30 µs with a 32 kHz crystal). Safe to call from an ISR.
     *
     * @return Current time as a time_point.
     */
    [[nodiscard]] static time_point now() noexcept {
        return time_point{duration{static_cast<rep>(esp_rtc_get_time_us())}};
    }
};

// =============================================================================
// System time
// =============================================================================

/** @cond INTERNAL */
namespace detail {
[[nodiscard]] result<void>
try_set_system_time_us(std::chrono::sys_time<std::chrono::microseconds> us);
} // namespace detail
/** @endcond */

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @headerfile <idfxx/chrono>
 * @brief Sets the system wall-clock time.
 *
 * Sets the time reported by `std::chrono::system_clock`, `time()` and `gettimeofday()`.
 * The time is truncated to whole microseconds, rounding toward the past. The new time takes
 * effect immediately and does not survive a reset. To keep time across power loss,
 * restore it at boot from a battery-backed source such as an external real-time clock.
 *
 * @tparam Duration The duration type of the time point. Any `std::chrono` duration.
 * @param t The new wall-clock time (UTC), no earlier than 1970-01-01T00:00:00.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error with `idfxx::errc::invalid_arg` if @p t is before 1970, or
 *         with an error code in `std::generic_category()` holding the `errno` value
 *         (`idfxx::errc::fail` if none was reported) if the time cannot be set.
 *
 * @code
 * // At boot, restore the system time from a battery-backed real-time clock
 * idfxx::chrono::set_system_time(rtc.now());
 * @endcode
 */
template<typename Duration>
void set_system_time(std::chrono::sys_time<Duration> t);
#endif

/**
 * @headerfile <idfxx/chrono>
 * @brief Sets the system wall-clock time.
 *
 * Sets the time reported by `std::chrono::system_clock`, `time()` and `gettimeofday()`.
 * The time is truncated to whole microseconds, rounding toward the past. The new time takes
 * effect immediately and does not survive a reset. To keep time across power loss,
 * restore it at boot from a battery-backed source such as an external real-time clock.
 *
 * @tparam Duration The duration type of the time point. Any `std::chrono` duration.
 * @param t The new wall-clock time (UTC), no earlier than 1970-01-01T00:00:00.
 * @return Success, or an error.
 * @retval idfxx::errc::invalid_arg @p t is before 1970.
 * @retval std::generic_category() The time cannot be set. The code holds the `errno`
 *         value (`idfxx::errc::fail` if none was reported).
 */
template<typename Duration>
[[nodiscard]] result<void> try_set_system_time(std::chrono::sys_time<Duration> t) {
    return detail::try_set_system_time_us(std::chrono::floor<std::chrono::microseconds>(t));
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
template<typename Duration>
void set_system_time(std::chrono::sys_time<Duration> t) {
    unwrap(try_set_system_time(t));
}
#endif

} // namespace idfxx::chrono

/** @} */ // end of idfxx_core_chrono
/** @} */ // end of idfxx_core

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

/** @cond INTERNAL */
namespace detail {

// Converts a duration to the duration type To, rounded up. A duration below the range of To's
// count gives the lowest count, and a duration above the range gives the highest count. NaN gives
// 0. Other durations keep their sign. The checks come before the conversion, so that the
// conversion cannot overflow.
template<class To, class Rep, class Period>
    requires std::integral<typename To::rep> &&
    (std::in_range<intmax_t>(std::numeric_limits<typename To::rep>::max()))
[[nodiscard]] constexpr To saturating_ceil(const std::chrono::duration<Rep, Period>& d) {
    using to_rep = typename To::rep;
    constexpr intmax_t lowest = std::numeric_limits<to_rep>::min();
    constexpr intmax_t highest = std::numeric_limits<to_rep>::max();
    // The duration is count * num / den units of To.
    using ratio = std::ratio_divide<Period, typename To::period>;

    if constexpr (std::chrono::treat_as_floating_point_v<Rep>) {
        if (d.count() != d.count()) {
            return To::zero();
        }
        if constexpr (ratio::num != 1) {
            // The conversion multiplies the count by num. The check comes before the conversion,
            // so that the multiplication cannot overflow. A count beyond the bound converts to
            // more than max / (2 * den) in magnitude. For every den that std::ratio can hold, this
            // is beyond the range of To.
            constexpr Rep bound =
                std::numeric_limits<Rep>::max() / 2 / static_cast<Rep>(ratio::num);
            if (d.count() > bound) {
                return To{static_cast<to_rep>(highest)};
            }
            if (d.count() < -bound) {
                return To{static_cast<to_rep>(lowest)};
            }
        }
        // The count is converted and compared in the precision of Rep. A limit that Rep cannot
        // hold exactly rounds away from zero, so that a count between the limits converts to an
        // integer without overflow. Near such a limit, the values of Rep are whole numbers, so
        // that rounding the count up stays in range.
        const Rep count = std::chrono::duration<Rep, typename To::period>(d).count();
        if (!(count < static_cast<Rep>(highest))) {
            return To{static_cast<to_rep>(highest)};
        }
        // The lowest count is 0 or a negative power of two, which Rep holds exactly. A count equal
        // to it is rounded up below.
        if (count < static_cast<Rep>(lowest)) {
            return To{static_cast<to_rep>(lowest)};
        }
        // As in std::chrono::ceil, the comparison is in the common type of the two durations.
        auto n = static_cast<intmax_t>(count);
        if (To{static_cast<to_rep>(n)} < d) {
            ++n;
        }
        return To{static_cast<to_rep>(n)};
    } else {
        // The count is split into a multiple of den and a remainder that is less than den in
        // magnitude. As a result, only the multiple can be large, and it is compared with the
        // limits before it is multiplied. The count is held in a type that is at least 64 bits
        // wide, so that the split keeps every count of Rep.
        using count_type = std::common_type_t<Rep, intmax_t>;
        const count_type count = d.count();
        const count_type whole = count / ratio::den;
        if (std::cmp_greater(whole, highest / ratio::num)) {
            return To{static_cast<to_rep>(highest)};
        }
        if (std::cmp_less(whole, lowest / ratio::num)) {
            return To{static_cast<to_rep>(lowest)};
        }
        const intmax_t scaled = static_cast<intmax_t>(whole) * ratio::num;
        // The remainder has the sign of the count. rest * num / den is less than num in
        // magnitude. Rounding up a negative value truncates it.
        const auto rest = static_cast<intmax_t>(count - whole * ratio::den);
        intmax_t part = 0;
        if constexpr (ratio::num == 1) {
            part = rest > 0 ? 1 : 0;
        } else {
            static_assert(
                ratio::num <= (std::numeric_limits<intmax_t>::max() - ratio::den) / ratio::den,
                "the ratio of the periods is too large to convert without overflow"
            );
            part = rest > 0 ? (rest * ratio::num + ratio::den - 1) / ratio::den
                            : rest * ratio::num / ratio::den;
        }
        if (rest > 0 && part > highest - scaled) {
            return To{static_cast<to_rep>(highest)};
        }
        if (rest < 0 && part < lowest - scaled) {
            return To{static_cast<to_rep>(lowest)};
        }
        return To{static_cast<to_rep>(scaled + part)};
    }
}

} // namespace detail
/** @endcond */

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

    const int64_t ms =
        detail::saturating_ceil<std::chrono::duration<int64_t, std::milli>>(d).count();
    if (ms <= 0) {
        return 0;
    }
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
// portMAX_DELAY - 1 ticks or longer gives max_timeout.
template<class Rep, class Period>
[[nodiscard]] constexpr std::chrono::milliseconds
timeout_milliseconds(const std::chrono::duration<Rep, Period>& timeout) {
    const auto ms = saturating_ceil<std::chrono::milliseconds>(timeout);
    if (ms <= ms.zero()) {
        return std::chrono::milliseconds::zero();
    }
    if (ticks(ms) >= portMAX_DELAY - 1) {
        return max_timeout;
    }
    return ms;
}

// Converts a duration to a whole number of units of ToPeriod, rounded up, for code that passes the
// count as an integer of type Int. A duration below the range of Int gives the lowest value of
// Int, and a duration above the range gives the highest value. NaN gives 0. Other durations keep
// their sign.
template<std::integral Int, class ToPeriod = std::milli, class Rep, class Period>
[[nodiscard]] constexpr Int clamped_count(const std::chrono::duration<Rep, Period>& d) {
    return saturating_ceil<std::chrono::duration<Int, ToPeriod>>(d).count();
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

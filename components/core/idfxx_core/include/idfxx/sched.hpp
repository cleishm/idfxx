// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/sched>
 * @file sched.hpp
 * @brief IDFXX scheduling utilities.
 *
 * @addtogroup idfxx_core
 * @{
 * @defgroup idfxx_core_sched Scheduling Utilities
 * @brief Delay, retry and yield functions for task scheduling.
 *
 * Provides scheduling primitives for the current task context:
 * - delay() and delay_until() for time-based suspension
 * - delay(next_tick) for the shortest blocking delay, as the back-off in polling loops
 * - retry_for() and retry_until() for blocking waits that last until a timeout or deadline
 * - yield() and yield_from_isr() for cooperative scheduling
 * @{
 */

#include <idfxx/chrono>
#include <idfxx/error>

#include <algorithm>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <functional>
#include <limits>
#include <optional>
#include <ratio>
#include <type_traits>
#include <utility>

namespace idfxx {

/** @cond INTERNAL */
namespace detail {

// Converts a duration for delay(), or another wait that takes microseconds, to whole
// microseconds, rounded up. A zero, negative or NaN duration gives 0. A duration longer than
// chrono::detail::max_timeout gives max_timeout. The checks come before the conversion, so that the
// conversion cannot overflow.
template<typename Rep, typename Period>
[[nodiscard]] constexpr std::chrono::microseconds
delay_microseconds(const std::chrono::duration<Rep, Period>& duration) {
    constexpr std::chrono::microseconds max_us = chrono::detail::max_timeout;
    if (!(duration > duration.zero())) {
        return std::chrono::microseconds::zero();
    }
    if constexpr (std::chrono::treat_as_floating_point_v<Rep>) {
        // The check treats infinity as too long.
        if (!(std::chrono::duration<double, std::micro>(duration).count() <
              static_cast<double>(max_us.count()))) {
            return max_us;
        }
    } else if constexpr (std::ratio_greater_v<Period, std::micro>) {
        // The comparison is in the duration's own period, in a type that is at least 64 bits
        // wide. A duration that is not longer than the limit in that period converts without
        // overflow.
        using wide = std::chrono::duration<std::common_type_t<Rep, int64_t>, Period>;
        if (wide{duration} > std::chrono::floor<wide>(chrono::detail::max_timeout)) {
            return max_us;
        }
    }
    // A duration with a period as fine as a microsecond, or finer, converts without overflow.
    return std::min(std::chrono::ceil<std::chrono::microseconds>(duration), max_us);
}

// True when Duration is an integral duration with a longer period than the clock's duration.
template<typename Clock, typename Duration>
inline constexpr bool is_coarser_than_clock_v =
    !std::chrono::treat_as_floating_point_v<typename Duration::rep> &&
    std::ratio_greater_v<typename Duration::period, typename Clock::duration::period>;

// Gives the time that remains from `now` until `deadline`, or std::nullopt when the deadline has
// passed. A deadline that is not after `now` has passed. A NaN deadline has also passed.
//
// A deadline with a longer period than the clock's can be too large or too small to convert to
// the clock's duration. Such a deadline is compared with `now` rounded down to the deadline's
// period. This comparison is exact, and no value is converted to a finer period before the
// comparison. A remaining time longer than chrono::detail::max_timeout gives max_timeout.
template<typename Clock, typename Duration>
[[nodiscard]] constexpr std::optional<std::common_type_t<Duration, typename Clock::duration>>
time_until(
    const std::chrono::time_point<Clock, Duration>& deadline,
    const std::chrono::time_point<Clock, typename Clock::duration>& now
) {
    using remaining_type = std::common_type_t<Duration, typename Clock::duration>;
    if constexpr (is_coarser_than_clock_v<Clock, Duration>) {
        // The counts are held in a type that is at least 64 bits wide, so that a Duration with a
        // narrow count type can hold `now` and max_timeout.
        using wide = std::chrono::duration<
            std::common_type_t<typename Duration::rep, int64_t>,
            typename Duration::period>;
        const wide d = deadline.time_since_epoch();
        const wide n = std::chrono::floor<wide>(now.time_since_epoch());
        if (d <= n) {
            return std::nullopt;
        }
        // n + cap cannot overflow when n is negative, and d - n cannot overflow when n is not
        // negative.
        constexpr wide cap = std::chrono::floor<wide>(chrono::detail::max_timeout);
        if (n < wide::zero() ? d > n + cap : d - n > cap) {
            return std::chrono::duration_cast<remaining_type>(chrono::detail::max_timeout);
        }
        return std::chrono::duration_cast<remaining_type>(d - n) - (now.time_since_epoch() - n);
    } else {
        // The comparison comes before the subtraction, which overflows for a deadline far in the
        // past.
        if (!(deadline > now)) {
            return std::nullopt;
        }
        return deadline - now;
    }
}

} // namespace detail
/** @endcond */

/**
 * @brief Delays the calling task for at least the specified duration.
 *
 * How the delay is carried out depends on its length relative to the scheduler
 * tick period (`1 / CONFIG_FREERTOS_HZ`; 10 ms at the default 100 Hz):
 *
 * - Durations of one tick or more block the task, so other tasks can run during
 *   the delay. The task wakes on a tick boundary, so the delay is never shorter
 *   than requested but may overshoot by up to one tick.
 * - Durations shorter than one tick cannot be scheduled, so they are busy-waited
 *   with microsecond precision. The CPU spins for the whole duration. No task of
 *   equal or lower priority runs during the delay. The delay is accurate to
 *   within a few microseconds.
 *
 * @warning Sub-tick delays are busy-waits. Do not use a short delay() as the
 *   back-off in a polling loop. It keeps the CPU busy and starves lower-priority
 *   tasks, including the idle task that feeds the task watchdog. Use
 *   `delay(next_tick)` instead, which always blocks until the next tick.
 *
 * @tparam Rep The representation type of the duration.
 * @tparam Period The period type of the duration.
 * @param duration The minimum duration to delay for.
 *
 * @note Must not be called from ISR context. Debug builds will assert on ISR context.
 * @note Zero, negative or NaN durations return immediately.
 * @note A duration longer than 100 years is shortened to 100 years.
 */
template<typename Rep, typename Period>
void delay(const std::chrono::duration<Rep, Period>& duration) {
    delay(detail::delay_microseconds(duration));
}

/// @cond INTERNAL
template<>
void delay(const std::chrono::microseconds& duration);
/// @endcond

/**
 * @brief Delays until the specified time point.
 *
 * Computes the remaining time from `Clock::now()` to the target time point
 * and delays for that duration (see delay() for how sub-tick and longer
 * remainders are handled). If the target time has already passed, returns
 * immediately without delaying.
 *
 * A time point of `idfxx::chrono::tick_clock` uses a separate overload, which
 * waits on the scheduler tick count instead.
 *
 * @tparam Clock The clock type (must provide `Clock::now()`).
 * @tparam Duration The duration type of the time point.
 * @param target The time point to delay until.
 *
 * @note Must not be called from ISR context.
 */
template<typename Clock, typename Duration>
void delay_until(const std::chrono::time_point<Clock, Duration>& target) {
    const auto remaining = detail::time_until(target, Clock::now());
    if (!remaining) {
        return;
    }
    delay(*remaining);
}

/// @cond INTERNAL
void delay_until(const chrono::tick_clock::time_point& target);
/// @endcond

/**
 * @brief Blocks the calling task until the tick count reaches the specified time point.
 *
 * The task blocks until `tick_clock::now()` reaches the target, and wakes on
 * that tick. A target between two ticks is rounded up to the next tick. This
 * overload never busy-waits. If the target has already passed, it returns
 * immediately without delaying.
 *
 * Use it for periodic loops that run on a fixed tick cadence. Execution time
 * between iterations does not cause drift:
 * @code
 * auto next = idfxx::chrono::tick_clock::now() + 100ms;
 * while (true) {
 *     idfxx::delay_until(next);
 *     next += 100ms;
 *     // Runs every 100ms regardless of execution time
 * }
 * @endcode
 *
 * @tparam Duration The duration type of the time point.
 * @param target The time point to delay until.
 *
 * @note Must not be called from ISR context. Debug builds will assert on ISR context.
 */
template<typename Duration>
void delay_until(const std::chrono::time_point<chrono::tick_clock, Duration>& target) {
    using chrono::tick_clock;
    if constexpr (detail::is_coarser_than_clock_v<tick_clock, Duration> ||
                  std::chrono::treat_as_floating_point_v<typename Duration::rep>) {
        // A target that has passed, a NaN target, or a target more than max_timeout ahead can be
        // too large or too small to convert to ticks. A target this far ahead is never reached.
        const auto remaining = detail::time_until(target, tick_clock::now());
        if (!remaining) {
            return;
        }
        if (*remaining >= chrono::detail::max_timeout) {
            delay_until(tick_clock::time_point::max());
            return;
        }
    }
    delay_until(std::chrono::ceil<tick_clock::duration>(target));
}

/** @cond INTERNAL */
namespace detail {

// Converts the time that remains until a deadline to a wait in ticks. The time is rounded up to
// whole ticks. The result is at least 1 and at most portMAX_DELAY - 1. The remaining time must be
// greater than zero.
template<typename Rep, typename Period>
[[nodiscard]] constexpr TickType_t
retry_ticks(const std::chrono::duration<Rep, Period>& remaining) {
    using tick_period = chrono::tick_clock::period;
    using tick_duration = std::chrono::duration<int64_t, tick_period>;
    constexpr int64_t max_ticks = static_cast<int64_t>(portMAX_DELAY) - 1;

    // A remaining time that is longer than max_ticks gives max_ticks. The check comes before any
    // multiplication, so that the conversion to ticks cannot overflow.
    int64_t n = 0;
    if constexpr (std::chrono::treat_as_floating_point_v<Rep>) {
        // The check treats infinity and NaN as too long.
        const double t = std::chrono::duration<double, tick_period>(remaining).count();
        if (!(t < static_cast<double>(max_ticks))) {
            return static_cast<TickType_t>(max_ticks);
        }
        n = std::chrono::ceil<tick_duration>(remaining).count();
    } else {
        // The remaining time is count * num / den ticks. The count is split into a multiple of
        // den and a remainder that is less than den. As a result, only the multiple can be large,
        // and it is compared with the limit before it is multiplied.
        using ratio = std::ratio_divide<Period, tick_period>;
        using count_type = std::common_type_t<Rep, intmax_t>;
        const count_type count = remaining.count();
        if constexpr (ratio::num == 1 &&
                      std::cmp_less_equal(
                          ratio::den, std::numeric_limits<count_type>::max() / (max_ticks + 1)
                      )) {
            // The remaining time is count / den ticks. (max_ticks + 1) * den fits in count_type.
            // As a result, a count that is not above max_ticks * den is rounded up without
            // overflow.
            constexpr count_type limit = static_cast<count_type>(max_ticks) * ratio::den;
            if (count > limit) {
                return static_cast<TickType_t>(max_ticks);
            }
            n = static_cast<int64_t>((count + ratio::den - 1) / ratio::den);
        } else {
            const count_type whole = count / ratio::den;
            const count_type rest = count % ratio::den;
            if (whole > static_cast<count_type>(max_ticks / ratio::num)) {
                return static_cast<TickType_t>(max_ticks);
            }
            n = static_cast<int64_t>(
                whole * ratio::num + (rest * ratio::num + ratio::den - 1) / ratio::den
            );
        }
    }
    if (n < 1) {
        return 1;
    }
    if (n > max_ticks) {
        return static_cast<TickType_t>(max_ticks);
    }
    return static_cast<TickType_t>(n);
}

// Converts the time that remains until a deadline to the ticks of a single wait that does not end
// before the deadline, for a wait that cannot be repeated. A wait of n ticks ends on the n-th tick
// interrupt, so it lasts more than n - 1 tick periods. As a result, a wait of the remaining time
// rounded up to whole ticks, plus one tick, does not end early. The result is at most
// portMAX_DELAY - 1. A zero, negative or NaN time gives 0.
template<typename Rep, typename Period>
[[nodiscard]] constexpr TickType_t
single_wait_ticks(const std::chrono::duration<Rep, Period>& remaining) {
    if (!(remaining > remaining.zero())) {
        return 0;
    }
    const TickType_t ticks = retry_ticks(remaining);
    // portMAX_DELAY means to wait without a limit.
    return ticks < portMAX_DELAY - 1 ? ticks + 1 : ticks;
}

// Returns the std::chrono::steady_clock time at which a wait with the given timeout ends. A zero,
// negative or NaN timeout gives the current time, which has already passed. A timeout of
// portMAX_DELAY - 1 ticks or longer gives time_point::max(), which means no limit. Other timeouts
// are rounded up. The checks come before the conversion, so that the conversion cannot overflow.
template<typename Rep, typename Period>
[[nodiscard]] std::chrono::steady_clock::time_point
deadline_after(const std::chrono::duration<Rep, Period>& timeout) {
    using clock = std::chrono::steady_clock;
    if (!(timeout > timeout.zero())) {
        return clock::now();
    }
    if (chrono::ticks(timeout) >= portMAX_DELAY - 1) {
        return clock::time_point::max();
    }
    return clock::now() + std::chrono::ceil<clock::duration>(timeout);
}

} // namespace detail
/** @endcond */

/**
 * @brief Repeats a blocking attempt until it is done or a deadline has passed.
 *
 * A FreeRTOS wait of n ticks ends on the n-th tick interrupt. As a result, it can end almost one
 * tick before n tick periods have passed. retry_until() calls @p fn again until the deadline has
 * passed. As a result, an attempt that times out does not return before the deadline.
 *
 * Each call `fn(ticks)` makes one attempt that blocks for at most `ticks` ticks:
 * - @p fn returns true when it is done. Done means success, or a failure that is not a timeout.
 * - @p fn returns false when the attempt timed out.
 * - @p fn stores the outcome of the attempt itself, for example in a variable that it captures.
 *
 * While the deadline is in the future, @p fn receives the remaining time, rounded up to whole
 * ticks. This value is at least 1 and at most `portMAX_DELAY - 1`. @p fn never receives
 * `portMAX_DELAY`, which means to wait without a limit. When the deadline has passed, @p fn
 * receives 0 for one last attempt, which must not block. As a result:
 * - A deadline that has already passed gives exactly one call, with 0 ticks.
 * - After the last attempt that times out, one more call with 0 ticks follows.
 *
 * @p fn can be called again after it returns false. An attempt that times out must therefore leave
 * no effect that a second attempt would repeat.
 *
 * The deadline can use any clock, for example `std::chrono::steady_clock`,
 * `std::chrono::system_clock` or `idfxx::chrono::tick_clock`.
 *
 * @code
 * auto deadline = std::chrono::steady_clock::now() + 50ms;
 * uint32_t value = 0;
 * bool received = idfxx::retry_until(deadline, [&](TickType_t ticks) {
 *     value = ulTaskNotifyTake(pdTRUE, ticks);
 *     return value != 0;
 * });
 * @endcode
 *
 * @tparam Clock The clock of the deadline.
 * @tparam Duration The duration type of the deadline.
 * @tparam Fn The type of the attempt. It is callable with a `TickType_t` and returns a value that
 *            converts to bool.
 * @param deadline The time point after which no attempt blocks.
 * @param fn The attempt. It receives the largest number of ticks that it can block for.
 * @return true if @p fn returned true. false if the deadline passed and the last attempt timed
 *         out.
 *
 * @note Must not be called from ISR context.
 */
template<typename Clock, typename Duration, typename Fn>
    requires std::predicate<Fn&, TickType_t>
bool retry_until(const std::chrono::time_point<Clock, Duration>& deadline, Fn&& fn) {
    for (;;) {
        const auto remaining = detail::time_until(deadline, Clock::now());
        if (!remaining) {
            return static_cast<bool>(std::invoke(fn, TickType_t{0}));
        }
        if (std::invoke(fn, detail::retry_ticks(*remaining))) {
            return true;
        }
    }
}

/**
 * @brief Repeats a blocking attempt until it is done or a timeout has passed.
 *
 * A FreeRTOS wait of n ticks ends on the n-th tick interrupt. As a result, it can end almost one
 * tick before n tick periods have passed. retry_for() calls @p fn again until the timeout has
 * passed. As a result, an attempt that times out does not return before the timeout.
 *
 * Each call `fn(ticks)` makes one attempt that blocks for at most `ticks` ticks:
 * - @p fn returns true when it is done. Done means success, or a failure that is not a timeout.
 * - @p fn returns false when the attempt timed out.
 * - @p fn stores the outcome of the attempt itself, for example in a variable that it captures.
 *
 * While the timeout has not passed, @p fn receives the remaining time, rounded up to whole ticks.
 * This value is at least 1 and at most `portMAX_DELAY - 1`. @p fn never receives
 * `portMAX_DELAY`, which means to wait without a limit. When the timeout has passed, @p fn
 * receives 0 for one last attempt, which must not block. As a result:
 * - A zero or negative timeout gives exactly one call, with 0 ticks.
 * - After the last attempt that times out, one more call with 0 ticks follows.
 *
 * @p fn can be called again after it returns false. An attempt that times out must therefore leave
 * no effect that a second attempt would repeat.
 *
 * The function measures the timeout with `std::chrono::steady_clock`. A timeout of
 * `portMAX_DELAY - 1` ticks or longer lasts until `std::chrono::steady_clock::time_point::max()`.
 *
 * @code
 * uint32_t value = 0;
 * bool received = idfxx::retry_for(50ms, [&](TickType_t ticks) {
 *     value = ulTaskNotifyTake(pdTRUE, ticks);
 *     return value != 0;
 * });
 * @endcode
 *
 * @tparam Rep The representation type of the timeout.
 * @tparam Period The period type of the timeout.
 * @tparam Fn The type of the attempt. It is callable with a `TickType_t` and returns a value that
 *            converts to bool.
 * @param timeout The time after which no attempt blocks.
 * @param fn The attempt. It receives the largest number of ticks that it can block for.
 * @return true if @p fn returned true. false if the timeout passed and the last attempt timed
 *         out.
 *
 * @note Must not be called from ISR context.
 */
template<typename Rep, typename Period, typename Fn>
    requires std::predicate<Fn&, TickType_t>
bool retry_for(const std::chrono::duration<Rep, Period>& timeout, Fn&& fn) {
    if (!(timeout > timeout.zero())) {
        return static_cast<bool>(std::invoke(fn, TickType_t{0}));
    }
    // The clock is read once, before the first attempt. The first attempt receives the whole
    // timeout. Later attempts receive the time that remains until the deadline.
    const auto deadline = detail::deadline_after(timeout);
    if (std::invoke(fn, detail::retry_ticks(timeout))) {
        return true;
    }
    return retry_until(deadline, fn);
}

/** @cond INTERNAL */
namespace detail {

// Repeats attempt(ticks) with retry_for() or retry_until() until the attempt is done, and returns
// the result of the last attempt. The limit is a timeout (a std::chrono::duration) or a deadline
// (a std::chrono::time_point). attempt(ticks) returns an idfxx::result.
//
// An attempt is done when it succeeds or fails with an error other than errc::timeout. After an
// attempt that fails with errc::timeout, also_done(ticks) receives the ticks of that attempt. It
// returns true to end the retries, for example when another attempt would not wait either.
//
// Each result is constructed in place, so that the value type of the result need not be
// assignable.
template<typename Limit, typename Attempt, typename AlsoDone>
[[nodiscard]] auto retry_result(const Limit& limit, Attempt&& attempt, AlsoDone&& also_done) {
    std::optional<std::invoke_result_t<Attempt&, TickType_t>> res;
    const auto once = [&](TickType_t ticks) {
        res.emplace(std::invoke(attempt, ticks));
        return res->has_value() || res->error() != errc::timeout ||
            static_cast<bool>(std::invoke(also_done, ticks));
    };
    // Only a time point has a clock.
    if constexpr (requires { typename Limit::clock; }) {
        retry_until(limit, once);
    } else {
        retry_for(limit, once);
    }
    // retry_for() and retry_until() always make at least one attempt, so res holds a result.
    return std::move(*res);
}

// Repeats attempt(ticks) as retry_result(limit, attempt, also_done) does, with an also_done that
// always returns false.
template<typename Limit, typename Attempt>
[[nodiscard]] auto retry_result(const Limit& limit, Attempt&& attempt) {
    return retry_result(limit, std::forward<Attempt>(attempt), [](TickType_t) { return false; });
}

} // namespace detail
/** @endcond */

/** @cond INTERNAL */
// The type of `next_tick`, selecting the delay-until-next-tick overload of delay().
struct next_tick_t {
    explicit next_tick_t() = default;
};
/** @endcond */

/**
 * @headerfile <idfxx/sched>
 * @brief Tag requesting a delay until the next scheduler tick: `idfxx::delay(idfxx::next_tick)`.
 */
inline constexpr next_tick_t next_tick{};

/**
 * @brief Blocks the calling task until the next scheduler tick.
 *
 * The shortest delay that gives up the CPU. The task is suspended until the
 * next tick interrupt. This takes from almost no time up to one full tick
 * period (`1 / CONFIG_FREERTOS_HZ`; 10 ms at the default 100 Hz). While the
 * task is suspended, every other ready task can run, whatever its priority.
 * Use it as the back-off in polling loops:
 *
 * @code
 * while (busy_pin.get_level() == idfxx::gpio::level::high) {
 *     idfxx::delay(idfxx::next_tick);
 * }
 * @endcode
 *
 * Unlike yield(), `delay(next_tick)` always blocks. yield() gives the CPU only
 * to ready tasks of equal priority, and returns at once when there are none. A
 * loop that uses `delay(next_tick)` cannot starve lower-priority tasks or the
 * idle task. Unlike a short duration-based delay(), it never busy-waits.
 *
 * @param tag The `next_tick` tag.
 *
 * @note Must not be called from ISR context. Debug builds will assert on ISR context.
 */
void delay(next_tick_t tag) noexcept;

/**
 * @brief Yields execution to other ready tasks of equal priority.
 *
 * Requests an immediate context switch without blocking. If no task of equal
 * or higher priority is ready, the calling task simply continues. Lower-priority
 * tasks never run as a result of a yield. For a back-off in a polling loop that
 * does not starve lower-priority tasks, use `delay(next_tick)` instead.
 */
inline void yield() noexcept {
    taskYIELD();
}

/**
 * @brief Requests a context switch from ISR context.
 *
 * Call this at the end of an ISR when a FreeRTOS API has indicated that
 * a higher priority task was woken. This ensures the scheduler switches
 * to the higher priority task immediately upon ISR completion rather than
 * waiting for the next tick.
 *
 * @param higher_priority_task_woken true if a higher priority task was woken
 *        by a FreeRTOS call during the ISR, false otherwise. When false,
 *        no context switch is requested. Defaults to true for unconditional
 *        context switch.
 *
 * @code
 * void IRAM_ATTR my_isr() {
 *     bool need_yield = worker_task->resume_from_isr();
 *     idfxx::yield_from_isr(need_yield);
 * }
 * @endcode
 */
void yield_from_isr(bool higher_priority_task_woken = true) noexcept;

} // namespace idfxx

/** @} */ // end of idfxx_core_sched
/** @} */ // end of idfxx_core

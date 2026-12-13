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

#include <chrono>
#include <concepts>
#include <cstdint>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <functional>
#include <ratio>
#include <type_traits>

namespace idfxx {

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
 * @note Zero or negative durations return immediately.
 */
template<typename Rep, typename Period>
void delay(const std::chrono::duration<Rep, Period>& duration) {
    delay(std::chrono::ceil<std::chrono::microseconds>(duration));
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
    auto remaining = target - Clock::now();
    if (remaining > decltype(remaining)::zero()) {
        delay(remaining);
    }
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
    delay_until(std::chrono::ceil<chrono::tick_clock::duration>(target));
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
        const count_type whole = count / ratio::den;
        const count_type rest = count % ratio::den;
        if (whole > static_cast<count_type>(max_ticks / ratio::num)) {
            return static_cast<TickType_t>(max_ticks);
        }
        n = static_cast<int64_t>(
            whole * ratio::num + (rest * ratio::num + ratio::den - 1) / ratio::den
        );
    }
    if (n < 1) {
        return 1;
    }
    if (n > max_ticks) {
        return static_cast<TickType_t>(max_ticks);
    }
    return static_cast<TickType_t>(n);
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
    auto now = Clock::now();
    for (;;) {
        // The comparison comes before the subtraction, which overflows for a deadline far in the
        // past.
        if (deadline <= now) {
            return static_cast<bool>(std::invoke(fn, TickType_t{0}));
        }
        if (std::invoke(fn, detail::retry_ticks(deadline - now))) {
            return true;
        }
        now = Clock::now();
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
    using clock = std::chrono::steady_clock;
    if (!(timeout > timeout.zero())) {
        return static_cast<bool>(std::invoke(fn, TickType_t{0}));
    }
    // A timeout this long cannot be added to the current time without overflow. The attempts
    // continue until the latest time point instead.
    if (chrono::ticks(timeout) >= portMAX_DELAY - 1) {
        return retry_until(clock::time_point::max(), fn);
    }
    return retry_until(clock::now() + std::chrono::ceil<clock::duration>(timeout), fn);
}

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

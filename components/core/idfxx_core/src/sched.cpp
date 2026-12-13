// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "idfxx/sched"

#include <idfxx/chrono>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <limits>

namespace {

using tick_duration = idfxx::chrono::tick_clock::duration;

// One scheduler tick: the finest delay that vTaskDelay() can express.
constexpr auto tick_period = std::chrono::ceil<std::chrono::microseconds>(tick_duration{1});

[[nodiscard]] bool in_isr_context() noexcept {
    return xPortInIsrContext() != 0;
}

// The number of ticks to pass to vTaskDelay() so that it does not wake before
// `remaining` has elapsed. The count is rounded up and clamped to portMAX_DELAY.
// The caller loops for longer delays.
[[nodiscard]] TickType_t ticks_for(std::chrono::microseconds remaining) noexcept {
    const auto ticks =
        static_cast<uint64_t>((remaining.count() + tick_period.count() - 1) / tick_period.count());
    return static_cast<TickType_t>(std::min<uint64_t>(ticks, portMAX_DELAY));
}

void busy_wait(std::chrono::microseconds duration) noexcept {
    auto us = duration.count();
    // esp_rom_delay_us takes a uint32_t; split very long waits
    while (us > UINT32_MAX) {
        esp_rom_delay_us(UINT32_MAX);
        us -= UINT32_MAX;
    }
    if (us > 0) {
        esp_rom_delay_us(static_cast<uint32_t>(us));
    }
}

} // anonymous namespace

namespace idfxx {

template<>
void delay(const std::chrono::microseconds& duration) {
    if (duration <= std::chrono::microseconds::zero()) {
        return;
    }

    assert(!in_isr_context() && "delay() must not be called from ISR context");

    if (duration < tick_period) {
        // The scheduler cannot resolve sub-tick durations. Spin for precision.
        busy_wait(duration);
        return;
    }

    // vTaskDelay(n) wakes on the n-th tick interrupt after the call, which can
    // arrive almost a full tick before n tick periods have elapsed. Re-check the
    // clock and delay again until the deadline has passed, so that the delay is
    // never short. A duration longer than max_timeout would overflow the deadline, so it is
    // shortened to max_timeout.
    auto remaining = std::min<std::chrono::microseconds>(duration, chrono::detail::max_timeout);
    const auto deadline = std::chrono::steady_clock::now() + remaining;
    while (remaining > std::chrono::microseconds::zero()) {
        vTaskDelay(ticks_for(remaining));
        remaining = std::chrono::ceil<std::chrono::microseconds>(
            deadline - std::chrono::steady_clock::now()
        );
    }
}

void delay_until(const chrono::tick_clock::time_point& target) {
    assert(!in_isr_context() && "delay_until() must not be called from ISR context");

    // The 32-bit tick count that xTaskDelayUntil() works with is the low part of the
    // tick_clock count. Each step waits at most half the 32-bit range, so that
    // xTaskDelayUntil() can tell a future wake time from a past one.
    constexpr auto max_step = tick_duration{std::numeric_limits<TickType_t>::max() / 2};
    for (;;) {
        const auto now = chrono::tick_clock::now();
        const auto remaining = target - now;
        if (remaining <= tick_duration::zero()) {
            return;
        }
        auto previous = static_cast<TickType_t>(now.time_since_epoch().count());
        xTaskDelayUntil(&previous, static_cast<TickType_t>(std::min(remaining, max_step).count()));
    }
}

void delay(next_tick_t) noexcept {
    assert(!in_isr_context() && "delay(next_tick) must not be called from ISR context");
    vTaskDelay(1);
}

void IRAM_ATTR yield_from_isr(bool higher_priority_task_woken) noexcept {
    portYIELD_FROM_ISR(higher_priority_task_woken);
}

} // namespace idfxx

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx scheduling utilities
// Uses ESP-IDF Unity test framework

#include "idfxx/chrono"
#include "idfxx/sched"
#include "unity.h"

#include <chrono>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <limits>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

// One scheduler tick as a std::chrono duration (10ms at the default 100Hz).
constexpr auto tick = std::chrono::ceil<std::chrono::microseconds>(idfxx::chrono::tick_clock::duration{1});

// Wall-clock time spent in `fn`, and the number of scheduler ticks that passed.
template<typename Fn>
auto measure(Fn&& fn) {
    const auto start_ticks = xTaskGetTickCount();
    const auto start = std::chrono::steady_clock::now();
    fn();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto elapsed_ticks = xTaskGetTickCount() - start_ticks;
    return std::pair{elapsed, elapsed_ticks};
}

// Whether `fn` ever completes without the tick count advancing.
//
// A tick interrupt can occur inside the measurement window whatever `fn` does, so a single
// zero-tick measurement is not guaranteed, even for a call that never blocks. This is common
// under QEMU, where guest timers follow the host clock, and a stalled host appears in the
// guest as elapsed ticks. Retry rather than tolerate a tick. A call that returns immediately
// gets a zero-tick window within a few attempts. A call that blocks never does.
template<typename Fn>
bool returns_without_blocking(Fn&& fn) {
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (measure(fn).second == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

// =============================================================================
// Delay tests
// =============================================================================

TEST_CASE("delay() with zero duration returns immediately", "[idfxx][sched]") {
    TEST_ASSERT_TRUE(returns_without_blocking([] { idfxx::delay(0ms); }));
}

TEST_CASE("delay() with negative duration returns immediately", "[idfxx][sched]") {
    TEST_ASSERT_TRUE(returns_without_blocking([] { idfxx::delay(-100ms); }));
}

TEST_CASE("delay() busy-waits sub-tick durations", "[idfxx][sched][hw]") {
    // Half a tick cannot be scheduled, so it spins. The delay is accurate and never as long as a
    // full tick
    // Note: Requires precise hardware timing - QEMU timing is not accurate enough
    auto [elapsed, ticks] = measure([] { idfxx::delay(tick / 2); });
    TEST_ASSERT_GREATER_OR_EQUAL(tick.count() / 2, std::chrono::ceil<std::chrono::microseconds>(elapsed).count());
    TEST_ASSERT_LESS_OR_EQUAL(1, ticks);
}

TEST_CASE("delay() works with microseconds", "[idfxx][sched][hw]") {
    // 500 microseconds is sub-tick at any supported tick rate, so it busy-waits
    // Note: Requires precise hardware timing - QEMU timing is not accurate enough
    auto [elapsed, ticks] = measure([] { idfxx::delay(500us); });
    TEST_ASSERT_GREATER_OR_EQUAL(500, std::chrono::ceil<std::chrono::microseconds>(elapsed).count());
    TEST_ASSERT_LESS_OR_EQUAL(1, ticks);
}

TEST_CASE("delay() of one tick blocks for at least one tick", "[idfxx][sched]") {
    // Exactly one tick is the shortest scheduled (non-spinning) delay. vTaskDelay(1) alone can
    // return almost immediately. delay() must delay again so that the full tick period elapses.
    auto [elapsed, ticks] = measure([] { idfxx::delay(tick); });
    TEST_ASSERT_GREATER_OR_EQUAL(tick.count(), std::chrono::ceil<std::chrono::microseconds>(elapsed).count());
    TEST_ASSERT_GREATER_OR_EQUAL(1, ticks);
}

TEST_CASE("delay() never returns before the requested duration", "[idfxx][sched]") {
    // A spread of scheduled delays, including ones that are not whole ticks
    for (const auto requested : {tick, tick + tick / 2, 3 * tick, std::chrono::microseconds(50ms),
             std::chrono::microseconds(55ms)}) {
        auto [elapsed, ticks] = measure([&] { idfxx::delay(requested); });
        TEST_ASSERT_GREATER_OR_EQUAL(requested.count(), std::chrono::ceil<std::chrono::microseconds>(elapsed).count());
    }
}

TEST_CASE("delay() overshoots by at most one tick", "[idfxx][sched][hw]") {
    // Note: Requires precise hardware timing - QEMU timing is not accurate enough
    auto [elapsed, ticks] = measure([] { idfxx::delay(50ms); });
    const auto limit = 50ms + tick;
    TEST_ASSERT_LESS_OR_EQUAL(limit.count(), std::chrono::ceil<std::chrono::microseconds>(elapsed).count());
}

TEST_CASE("delay() uses the scheduler for longer delays", "[idfxx][sched]") {
    auto [elapsed, ticks] = measure([] { idfxx::delay(50ms); });

    // Should take about pdMS_TO_TICKS(50) ticks. Allow the one-tick overshoot plus some
    // scheduling variance. This rules out a busy-wait only in the sense that the tick
    // count advanced as expected while the task was blocked
    TickType_t expected = pdMS_TO_TICKS(50);
    TEST_ASSERT_GREATER_OR_EQUAL(expected, ticks);
    TEST_ASSERT_LESS_OR_EQUAL(expected + 5, ticks);
}

TEST_CASE("delay() works with seconds", "[idfxx][sched]") {
    // 100ms expressed in a different unit
    auto [elapsed, ticks] = measure([] { idfxx::delay(std::chrono::duration<double>(0.1)); });

    TickType_t expected = pdMS_TO_TICKS(100);
    TEST_ASSERT_GREATER_OR_EQUAL(expected, ticks);
    TEST_ASSERT_LESS_OR_EQUAL(expected + 2, ticks);
}

TEST_CASE("delay() works with chrono literals", "[idfxx][sched]") {
    auto [elapsed, ticks] = measure([] { idfxx::delay(20ms); });

    TickType_t expected = pdMS_TO_TICKS(20);
    TEST_ASSERT_GREATER_OR_EQUAL(expected, ticks);
}

TEST_CASE("delay() works with duration arithmetic", "[idfxx][sched]") {
    auto duration = 15ms + 5ms; // 20ms total
    auto [elapsed, ticks] = measure([&] { idfxx::delay(duration); });

    TickType_t expected = pdMS_TO_TICKS(20);
    TEST_ASSERT_GREATER_OR_EQUAL(expected, ticks);
}

// =============================================================================
// delay_until tests
// =============================================================================

TEST_CASE("delay_until() with past time point returns immediately", "[idfxx][sched]") {
    // A time point in the past should not delay at all
    auto past = idfxx::chrono::tick_clock::now() - std::chrono::milliseconds(100);
    TEST_ASSERT_TRUE(returns_without_blocking([&] { idfxx::delay_until(past); }));
}

TEST_CASE("delay_until() with a past tick_clock deadline returns immediately", "[idfxx][sched]") {
    const auto past = idfxx::chrono::tick_clock::now() - idfxx::chrono::tick_clock::duration{5};
    TEST_ASSERT_TRUE(returns_without_blocking([&] { idfxx::delay_until(past); }));
}

TEST_CASE("delay_until() with a past steady_clock deadline returns immediately", "[idfxx][sched]") {
    const auto past = std::chrono::steady_clock::now() - 100ms;
    TEST_ASSERT_TRUE(returns_without_blocking([&] { idfxx::delay_until(past); }));
}

TEST_CASE("delay_until() with future time point delays", "[idfxx][sched]") {
    // Count ticks from before the target is computed: a tick that occurs between the two would
    // otherwise shorten the measured delay by one.
    const auto start_ticks = xTaskGetTickCount();
    auto target = idfxx::chrono::tick_clock::now() + std::chrono::milliseconds(50);
    idfxx::delay_until(target);
    const auto ticks = xTaskGetTickCount() - start_ticks;

    TickType_t expected = pdMS_TO_TICKS(50);
    TEST_ASSERT_GREATER_OR_EQUAL(expected, ticks);
    TEST_ASSERT_LESS_OR_EQUAL(expected + 5, ticks);
    TEST_ASSERT_TRUE(idfxx::chrono::tick_clock::now() >= target);
}

// QEMU can stall the guest so that extra ticks pass after the wake-up, so each of the next two
// tests passes when any attempt wakes on the target tick. An implementation that overshoots by a
// tick never does.
TEST_CASE("delay_until() with a tick_clock target wakes on the target tick", "[idfxx][sched]") {
    using idfxx::chrono::tick_clock;
    bool on_target = false;
    for (int attempt = 0; attempt < 5 && !on_target; ++attempt) {
        const auto target = tick_clock::now() + tick_clock::duration{3};
        idfxx::delay_until(target);
        const auto now = tick_clock::now();
        TEST_ASSERT_TRUE(now >= target);
        on_target = now == target;
    }
    TEST_ASSERT_TRUE(on_target);
}

TEST_CASE("delay_until() rounds a tick_clock target between ticks up to the next tick", "[idfxx][sched]") {
    using idfxx::chrono::tick_clock;
    bool on_target = false;
    for (int attempt = 0; attempt < 5 && !on_target; ++attempt) {
        // A quarter of a tick past a tick boundary, so the target falls between two ticks
        const auto target = tick_clock::now() + tick_clock::duration{2} + tick / 4;
        idfxx::delay_until(target);
        const auto now = tick_clock::now();
        TEST_ASSERT_TRUE(now >= target);
        on_target = now == std::chrono::ceil<tick_clock::duration>(target);
    }
    TEST_ASSERT_TRUE(on_target);
}

TEST_CASE("delay_until() with current time returns immediately", "[idfxx][sched]") {
    auto now = idfxx::chrono::tick_clock::now();
    TEST_ASSERT_TRUE(returns_without_blocking([&] { idfxx::delay_until(now); }));
}

// =============================================================================
// retry_for / retry_until tests
// =============================================================================

// The tick conversion rounds up, is at least one tick, and never overflows
static_assert(idfxx::detail::retry_ticks(1ns) == 1);
static_assert(idfxx::detail::retry_ticks(idfxx::chrono::tick_clock::duration{1}) == 1);
static_assert(idfxx::detail::retry_ticks(idfxx::chrono::tick_clock::duration{1} + 1ns) == 2);
static_assert(idfxx::detail::retry_ticks(idfxx::chrono::tick_clock::duration{3} - 1ns) == 3);
static_assert(idfxx::detail::retry_ticks(1s) == configTICK_RATE_HZ);
static_assert(idfxx::detail::retry_ticks(std::chrono::duration<double>(1e-9)) == 1);
static_assert(idfxx::detail::retry_ticks(std::chrono::duration<double>(1.0)) == configTICK_RATE_HZ);
static_assert(idfxx::detail::retry_ticks(std::chrono::nanoseconds::max()) == portMAX_DELAY - 1);
static_assert(idfxx::detail::retry_ticks(std::chrono::milliseconds::max()) == portMAX_DELAY - 1);
static_assert(idfxx::detail::retry_ticks(std::chrono::hours::max()) == portMAX_DELAY - 1);
static_assert(idfxx::detail::retry_ticks(std::chrono::duration<double>(1e300)) == portMAX_DELAY - 1);
// A unit of two thirds of a tick, which converts to ticks with a multiplication at any tick rate
using two_thirds_tick = std::chrono::duration<int64_t, std::ratio<2, 3 * configTICK_RATE_HZ>>;
static_assert(idfxx::detail::retry_ticks(two_thirds_tick{1}) == 1);
static_assert(idfxx::detail::retry_ticks(two_thirds_tick{3}) == 2);
static_assert(idfxx::detail::retry_ticks(two_thirds_tick{4}) == 3);
static_assert(idfxx::detail::retry_ticks(two_thirds_tick::max()) == portMAX_DELAY - 1);
static_assert(idfxx::detail::retry_ticks(std::chrono::duration<uint64_t, std::nano>::max()) == portMAX_DELAY - 1);
static_assert(idfxx::detail::retry_ticks(std::chrono::duration<double>(std::numeric_limits<double>::infinity()))
    == portMAX_DELAY - 1);
static_assert(idfxx::detail::retry_ticks(std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN()))
    == portMAX_DELAY - 1);

namespace {

// Asserts that `calls` ends with exactly one attempt of 0 ticks, and that every earlier attempt
// received at least one tick.
void assert_final_poll(const std::vector<TickType_t>& calls) {
    TEST_ASSERT_GREATER_OR_EQUAL(1, calls.size());
    TEST_ASSERT_EQUAL_UINT32(0, calls.back());
    for (size_t i = 0; i + 1 < calls.size(); ++i) {
        TEST_ASSERT_GREATER_OR_EQUAL_UINT32(1, calls[i]);
    }
}

} // namespace

TEST_CASE("retry_for() with a zero timeout makes one attempt of 0 ticks", "[idfxx][sched][retry]") {
    for (const bool done : {false, true}) {
        std::vector<TickType_t> calls;
        const bool result = idfxx::retry_for(0ms, [&](TickType_t ticks) {
            calls.push_back(ticks);
            return done;
        });
        TEST_ASSERT_EQUAL(done, result);
        TEST_ASSERT_EQUAL(1, calls.size());
        TEST_ASSERT_EQUAL_UINT32(0, calls[0]);
    }
}

TEST_CASE("retry_for() with a negative timeout makes one attempt of 0 ticks", "[idfxx][sched][retry]") {
    for (const bool done : {false, true}) {
        std::vector<TickType_t> calls;
        const bool result = idfxx::retry_for(-100ms, [&](TickType_t ticks) {
            calls.push_back(ticks);
            return done;
        });
        TEST_ASSERT_EQUAL(done, result);
        TEST_ASSERT_EQUAL(1, calls.size());
        TEST_ASSERT_EQUAL_UINT32(0, calls[0]);
    }
}

TEST_CASE("retry_for() with a NaN timeout makes one attempt of 0 ticks", "[idfxx][sched][retry]") {
    std::vector<TickType_t> calls;
    const auto timeout = std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN());
    const bool result = idfxx::retry_for(timeout, [&](TickType_t ticks) {
        calls.push_back(ticks);
        return false;
    });
    TEST_ASSERT_FALSE(result);
    TEST_ASSERT_EQUAL(1, calls.size());
    TEST_ASSERT_EQUAL_UINT32(0, calls[0]);
}

TEST_CASE("retry_until() with a passed deadline makes one attempt of 0 ticks", "[idfxx][sched][retry]") {
    using std::chrono::steady_clock;
    for (const auto deadline : {steady_clock::now() - 100ms, steady_clock::now(), steady_clock::time_point::min()}) {
        for (const bool done : {false, true}) {
            std::vector<TickType_t> calls;
            const bool result = idfxx::retry_until(deadline, [&](TickType_t ticks) {
                calls.push_back(ticks);
                return done;
            });
            TEST_ASSERT_EQUAL(done, result);
            TEST_ASSERT_EQUAL(1, calls.size());
            TEST_ASSERT_EQUAL_UINT32(0, calls[0]);
        }
    }
}

TEST_CASE("retry_for() stops when the attempt is done", "[idfxx][sched][retry]") {
    std::vector<TickType_t> calls;
    const bool result = idfxx::retry_for(100ms, [&](TickType_t ticks) {
        calls.push_back(ticks);
        return true;
    });
    TEST_ASSERT_TRUE(result);
    TEST_ASSERT_EQUAL(1, calls.size());
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(1, calls[0]);
}

TEST_CASE("retry_for() with a sub-tick timeout waits until the timeout has passed", "[idfxx][sched][retry]") {
    for (const auto timeout : {std::chrono::microseconds(1ms), std::chrono::microseconds(5ms)}) {
        std::vector<TickType_t> calls;
        bool result = true;
        const auto elapsed = measure([&] {
            result = idfxx::retry_for(timeout, [&](TickType_t ticks) {
                calls.push_back(ticks);
                vTaskDelay(ticks);
                return false;
            });
        }).first;
        TEST_ASSERT_FALSE(result);
        TEST_ASSERT_TRUE(elapsed >= timeout);
        TEST_ASSERT_TRUE(elapsed <= timeout + 2 * tick + 50ms);
        TEST_ASSERT_GREATER_OR_EQUAL(2, calls.size());
        assert_final_poll(calls);
    }
}

TEST_CASE("retry_for() tries again after an attempt that ends early", "[idfxx][sched][retry]") {
    // The first attempt returns at once, as a wait that wakes early does
    const auto timeout = 30ms;
    std::vector<TickType_t> calls;
    bool result = true;
    const auto elapsed = measure([&] {
        result = idfxx::retry_for(timeout, [&](TickType_t ticks) {
            calls.push_back(ticks);
            if (calls.size() > 1) {
                vTaskDelay(ticks);
            }
            return false;
        });
    }).first;
    TEST_ASSERT_FALSE(result);
    TEST_ASSERT_TRUE(elapsed >= timeout);
    TEST_ASSERT_TRUE(elapsed <= timeout + 2 * tick + 50ms);
    TEST_ASSERT_GREATER_OR_EQUAL(3, calls.size());
    assert_final_poll(calls);
}

TEST_CASE("retry_until() with a tick_clock deadline waits until the deadline", "[idfxx][sched][retry]") {
    using idfxx::chrono::tick_clock;
    const auto deadline = tick_clock::now() + tick_clock::duration{3};
    std::vector<TickType_t> calls;
    const bool result = idfxx::retry_until(deadline, [&](TickType_t ticks) {
        calls.push_back(ticks);
        vTaskDelay(ticks);
        return false;
    });
    TEST_ASSERT_FALSE(result);
    TEST_ASSERT_TRUE(tick_clock::now() >= deadline);
    assert_final_poll(calls);
}

TEST_CASE("retry_for() and retry_until() pass the longest finite wait for a far deadline", "[idfxx][sched][retry]") {
    std::vector<TickType_t> calls;
    auto attempt = [&](TickType_t ticks) {
        calls.push_back(ticks);
        return true;
    };

    TEST_ASSERT_TRUE(idfxx::retry_for(std::chrono::milliseconds::max(), attempt));
    TEST_ASSERT_TRUE(idfxx::retry_for(std::chrono::hours::max(), attempt));
    TEST_ASSERT_TRUE(idfxx::retry_for(std::chrono::duration<double>(1e300), attempt));
    TEST_ASSERT_TRUE(idfxx::retry_until(std::chrono::steady_clock::time_point::max(), attempt));
    TEST_ASSERT_TRUE(idfxx::retry_until(std::chrono::system_clock::time_point::max(), attempt));
    TEST_ASSERT_TRUE(idfxx::retry_until(idfxx::chrono::tick_clock::time_point::max(), attempt));

    TEST_ASSERT_EQUAL(6, calls.size());
    for (const auto ticks : calls) {
        TEST_ASSERT_EQUAL_UINT32(portMAX_DELAY - 1, ticks);
    }
}

// =============================================================================
// delay(next_tick) tests
// =============================================================================

TEST_CASE("delay(next_tick) blocks until the next tick", "[idfxx][sched]") {
    for (int i = 0; i < 5; ++i) {
        auto [elapsed, ticks] = measure([] { idfxx::delay(idfxx::next_tick); });
        // Wakes on the next tick interrupt, so the tick count always advances
        TEST_ASSERT_GREATER_OR_EQUAL(1, ticks);
    }
}

TEST_CASE("delay(next_tick) never exceeds one tick period", "[idfxx][sched][hw]") {
    // Note: Requires precise hardware timing - QEMU timing is not accurate enough
    auto [elapsed, ticks] = measure([] { idfxx::delay(idfxx::next_tick); });
    const auto limit = tick + 1ms; // tick period plus interrupt and scheduling latency
    TEST_ASSERT_LESS_OR_EQUAL(limit.count(), std::chrono::floor<std::chrono::microseconds>(elapsed).count());
}

namespace {

struct helper_state {
    volatile bool ran = false;
};

void helper_task(void* arg) {
    static_cast<helper_state*>(arg)->ran = true;
    vTaskDelete(nullptr);
}

} // namespace

TEST_CASE("delay(next_tick) lets lower-priority tasks run where yield() does not", "[idfxx][sched]") {
    helper_state state;

    // Run at a higher priority than a helper task, which itself runs above idle. The helper is
    // pinned to this core, so it can only run when this task gives up the CPU
    const auto prio = uxTaskPriorityGet(nullptr);
    vTaskPrioritySet(nullptr, prio + 2);
    const auto created = xTaskCreatePinnedToCore(helper_task, "sched_helper", 2048, &state, prio + 1, nullptr,
        xPortGetCoreID());

    idfxx::yield();
    const bool ran_after_yield = state.ran;

    idfxx::delay(idfxx::next_tick);
    const bool ran_after_delay_tick = state.ran;

    vTaskPrioritySet(nullptr, prio);
    idfxx::delay(idfxx::next_tick); // let the idle task clean up the helper before asserting

    TEST_ASSERT_EQUAL(pdPASS, created);
    TEST_ASSERT_FALSE(ran_after_yield);
    TEST_ASSERT_TRUE(ran_after_delay_tick);
}

// =============================================================================
// Yield tests
// =============================================================================

TEST_CASE("yield does not crash", "[idfxx][sched]") {
    // Just verify yield doesn't cause issues
    idfxx::yield();
    idfxx::yield();
    idfxx::yield();
    // If we get here, it worked
}

TEST_CASE("yield_from_isr with false does not crash", "[idfxx][sched]") {
    // Calling with false should be a no-op (no context switch requested)
    idfxx::yield_from_isr(false);
    // If we get here, it worked
}

TEST_CASE("yield_from_isr no-arg does not crash", "[idfxx][sched]") {
    // No-arg version unconditionally requests a context switch
    idfxx::yield_from_isr();
    // If we get here, it worked
}

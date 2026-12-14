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

// The single-wait conversion adds one tick to the rounded-up time, and never gives portMAX_DELAY
static_assert(idfxx::detail::single_wait_ticks(0ms) == 0);
static_assert(idfxx::detail::single_wait_ticks(-1ms) == 0);
static_assert(idfxx::detail::single_wait_ticks(std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN()))
    == 0);
static_assert(idfxx::detail::single_wait_ticks(1ns) == 2);
static_assert(idfxx::detail::single_wait_ticks(idfxx::chrono::tick_clock::duration{3}) == 4);
static_assert(idfxx::detail::single_wait_ticks(std::chrono::hours::max()) == portMAX_DELAY - 1);
static_assert(idfxx::detail::single_wait_ticks(std::chrono::duration<double>(1e300)) == portMAX_DELAY - 1);

TEST_CASE("deadline_after() converts timeouts to deadlines without overflow", "[idfxx][sched][retry]") {
    using clock = std::chrono::steady_clock;
    using idfxx::detail::deadline_after;
    constexpr double nan = std::numeric_limits<double>::quiet_NaN();
    constexpr double inf = std::numeric_limits<double>::infinity();

    TEST_ASSERT_TRUE(deadline_after(std::chrono::hours::max()) == clock::time_point::max());
    TEST_ASSERT_TRUE(deadline_after(std::chrono::nanoseconds::max()) == clock::time_point::max());
    TEST_ASSERT_TRUE(deadline_after(std::chrono::duration<double>(1e300)) == clock::time_point::max());
    TEST_ASSERT_TRUE(deadline_after(std::chrono::duration<double>(inf)) == clock::time_point::max());

    const auto before = clock::now();
    const auto past = deadline_after(std::chrono::milliseconds(-10));
    const auto earliest = deadline_after(std::chrono::hours::min());
    const auto nan_deadline = deadline_after(std::chrono::duration<double>(nan));
    const auto soon = deadline_after(std::chrono::milliseconds(100));
    const auto half_ms = deadline_after(std::chrono::duration<double, std::milli>(0.5));
    const auto after = clock::now();
    TEST_ASSERT_TRUE(past >= before && past <= after);
    TEST_ASSERT_TRUE(earliest >= before && earliest <= after);
    TEST_ASSERT_TRUE(nan_deadline >= before && nan_deadline <= after);
    TEST_ASSERT_TRUE(soon >= before + 100ms && soon <= after + 100ms);
    TEST_ASSERT_TRUE(half_ms >= before + 500us && half_ms <= after + 500us);
}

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
// Deadlines with a longer period than the clock's
// =============================================================================

namespace {

using steady_seconds = std::chrono::time_point<std::chrono::steady_clock, std::chrono::seconds>;
using steady_hours = std::chrono::time_point<std::chrono::steady_clock, std::chrono::hours>;
using system_hours = std::chrono::time_point<std::chrono::system_clock, std::chrono::hours>;
using tick_hours = std::chrono::time_point<idfxx::chrono::tick_clock, std::chrono::hours>;

// A period that is longer than the tick period at every supported tick rate.
using fifty_ms = std::chrono::duration<int64_t, std::ratio<1, 20>>;

// Hours with a count type too narrow to hold 100 years.
using short_hours = std::chrono::duration<int16_t, std::ratio<3600>>;
using steady_short_hours = std::chrono::time_point<std::chrono::steady_clock, short_hours>;

using steady_double = std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<double>>;
using tick_double = std::chrono::time_point<idfxx::chrono::tick_clock, std::chrono::duration<double>>;

constexpr auto steady_at(std::chrono::nanoseconds t) {
    return std::chrono::steady_clock::time_point{t};
}

} // namespace

// The helper is constexpr, so that an overflow in these cases fails to compile.
static_assert(!idfxx::detail::time_until(steady_seconds::min(), steady_at(2500ms)));
static_assert(!idfxx::detail::time_until(steady_hours::min(), steady_at(2500ms)));
static_assert(!idfxx::detail::time_until(steady_seconds{2s}, steady_at(2500ms)));
static_assert(!idfxx::detail::time_until(steady_seconds{2s}, steady_at(2s)));
static_assert(*idfxx::detail::time_until(steady_seconds{3s}, steady_at(2500ms)) == 500ms);
static_assert(*idfxx::detail::time_until(steady_seconds{5s}, steady_at(2500ms)) == 2500ms);
static_assert(*idfxx::detail::time_until(steady_seconds{5s}, steady_at(2s)) == 3s);
static_assert(*idfxx::detail::time_until(steady_seconds{1s}, steady_at(-2500ms)) == 3500ms);
static_assert(*idfxx::detail::time_until(steady_seconds::max(), steady_at(2500ms)) == idfxx::chrono::detail::max_timeout);
static_assert(*idfxx::detail::time_until(steady_hours::max(), steady_at(2500ms)) == idfxx::chrono::detail::max_timeout);
static_assert(*idfxx::detail::time_until(steady_seconds::max(), steady_at(-5s)) == idfxx::chrono::detail::max_timeout);
static_assert(*idfxx::detail::time_until(system_hours::max(), std::chrono::system_clock::time_point{}) ==
              idfxx::chrono::detail::max_timeout);
static_assert(!idfxx::detail::time_until(system_hours::min(), std::chrono::system_clock::time_point{}));
static_assert(*idfxx::detail::time_until(tick_hours::max(), idfxx::chrono::tick_clock::time_point{}) ==
              idfxx::chrono::detail::max_timeout);
static_assert(!idfxx::detail::time_until(tick_hours::min(), idfxx::chrono::tick_clock::time_point{}));

// A remaining time up to the limit is exact. A longer one gives the limit.
static_assert(*idfxx::detail::time_until(steady_hours{idfxx::chrono::detail::max_timeout}, steady_at(0s)) ==
              idfxx::chrono::detail::max_timeout);
static_assert(*idfxx::detail::time_until(steady_hours{idfxx::chrono::detail::max_timeout}, steady_at(1s)) ==
              idfxx::chrono::detail::max_timeout - 1s);
static_assert(*idfxx::detail::time_until(steady_hours{idfxx::chrono::detail::max_timeout + 1h}, steady_at(0s)) ==
              idfxx::chrono::detail::max_timeout);

// A count type that is too narrow for `now` or the limit.
static_assert(*idfxx::detail::time_until(steady_short_hours::max(), steady_at(1000h)) == 31767h);
static_assert(!idfxx::detail::time_until(steady_short_hours::max(), steady_at(100000h)));

// Deadlines that are as fine as the clock's, or finer, or floating point.
static_assert(*idfxx::detail::time_until(std::chrono::steady_clock::time_point::max(), steady_at(2500ms)) ==
              std::chrono::nanoseconds::max() - 2500ms);
static_assert(!idfxx::detail::time_until(std::chrono::steady_clock::time_point::min(), steady_at(2500ms)));
static_assert(!idfxx::detail::time_until(
    std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<double>>{
        std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN())},
    steady_at(0s)));
static_assert(*idfxx::detail::time_until(
                  std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<double>>{
                      std::chrono::duration<double>(3.5)},
                  steady_at(2500ms)) == std::chrono::duration<double>(1.0));

TEST_CASE("retry_until() passes the longest finite wait for a coarse far deadline", "[idfxx][sched][retry]") {
    std::vector<TickType_t> calls;
    auto attempt = [&](TickType_t ticks) {
        calls.push_back(ticks);
        return true;
    };

    TEST_ASSERT_TRUE(idfxx::retry_until(steady_seconds::max(), attempt));
    TEST_ASSERT_TRUE(idfxx::retry_until(steady_hours::max(), attempt));
    TEST_ASSERT_TRUE(idfxx::retry_until(system_hours::max(), attempt));
    TEST_ASSERT_TRUE(idfxx::retry_until(tick_hours::max(), attempt));
    TEST_ASSERT_TRUE(idfxx::retry_until(tick_hours{std::chrono::hours::max() / 2}, attempt));

    TEST_ASSERT_EQUAL(5, calls.size());
    for (const auto ticks : calls) {
        TEST_ASSERT_EQUAL_UINT32(portMAX_DELAY - 1, ticks);
    }
}

TEST_CASE("retry_until() with a coarse min() deadline makes one attempt of 0 ticks", "[idfxx][sched][retry]") {
    for (const bool done : {false, true}) {
        std::vector<TickType_t> calls;
        auto attempt = [&](TickType_t ticks) {
            calls.push_back(ticks);
            return done;
        };

        TEST_ASSERT_EQUAL(done, idfxx::retry_until(steady_seconds::min(), attempt));
        TEST_ASSERT_EQUAL(done, idfxx::retry_until(steady_hours::min(), attempt));
        TEST_ASSERT_EQUAL(done, idfxx::retry_until(system_hours::min(), attempt));
        TEST_ASSERT_EQUAL(done, idfxx::retry_until(tick_hours::min(), attempt));

        TEST_ASSERT_EQUAL(4, calls.size());
        for (const auto ticks : calls) {
            TEST_ASSERT_EQUAL_UINT32(0, ticks);
        }
    }
}

namespace {

// Calls retry_until() with a deadline in whole seconds, 2 to 3 seconds ahead, and an attempt that
// is done at once. Asserts that the attempt receives the exact remaining time in ticks.
template<typename Clock>
void check_coarse_deadline_ticks() {
    const auto deadline = std::chrono::floor<std::chrono::seconds>(Clock::now()) + 3s;
    const auto before = Clock::now();
    std::vector<TickType_t> calls;
    typename Clock::time_point during;
    const bool result = idfxx::retry_until(deadline, [&](TickType_t ticks) {
        during = Clock::now();
        calls.push_back(ticks);
        return true;
    });
    TEST_ASSERT_TRUE(result);
    TEST_ASSERT_EQUAL(1, calls.size());
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(idfxx::detail::retry_ticks(deadline - during), calls[0]);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(idfxx::detail::retry_ticks(deadline - before), calls[0]);
}

} // namespace

TEST_CASE("retry_until() passes the remaining time for a coarse near deadline", "[idfxx][sched][retry]") {
    check_coarse_deadline_ticks<std::chrono::steady_clock>();
    check_coarse_deadline_ticks<idfxx::chrono::tick_clock>();
}

TEST_CASE("delay_until() with a coarse min() deadline returns immediately", "[idfxx][sched]") {
    TEST_ASSERT_TRUE(returns_without_blocking([] { idfxx::delay_until(steady_seconds::min()); }));
    TEST_ASSERT_TRUE(returns_without_blocking([] { idfxx::delay_until(steady_hours::min()); }));
    TEST_ASSERT_TRUE(returns_without_blocking([] { idfxx::delay_until(tick_hours::min()); }));
}

TEST_CASE("delay_until() with a passed or NaN floating-point deadline returns immediately", "[idfxx][sched]") {
    const auto nan = std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN());
    TEST_ASSERT_TRUE(returns_without_blocking([] { idfxx::delay_until(steady_double{std::chrono::duration<double>(-1e300)}); }));
    TEST_ASSERT_TRUE(returns_without_blocking([] { idfxx::delay_until(tick_double{std::chrono::duration<double>(-1e300)}); }));
    TEST_ASSERT_TRUE(returns_without_blocking([&] { idfxx::delay_until(steady_double{nan}); }));
    TEST_ASSERT_TRUE(returns_without_blocking([&] { idfxx::delay_until(tick_double{nan}); }));
}

TEST_CASE("delay_until() with a coarse near deadline waits until the deadline", "[idfxx][sched]") {
    const auto steady_target = std::chrono::ceil<fifty_ms>(std::chrono::steady_clock::now()) + fifty_ms{1};
    idfxx::delay_until(steady_target);
    TEST_ASSERT_TRUE(std::chrono::steady_clock::now() >= steady_target);

    const auto tick_target = std::chrono::ceil<fifty_ms>(idfxx::chrono::tick_clock::now()) + fifty_ms{1};
    idfxx::delay_until(tick_target);
    TEST_ASSERT_TRUE(idfxx::chrono::tick_clock::now() >= tick_target);
}

namespace {

struct far_delay_state {
    void (*call)() = nullptr;
    volatile bool returned = false;
};

void far_delay_task(void* arg) {
    auto* state = static_cast<far_delay_state*>(arg);
    state->call();
    state->returned = true;
    vTaskSuspend(nullptr);
}

// Asserts that `call`, run in a helper task, has not returned after 100 ms.
void assert_does_not_return(void (*call)()) {
    far_delay_state state{.call = call};
    TaskHandle_t handle = nullptr;
    const auto created = xTaskCreate(far_delay_task, "far_delay", 3072, &state, uxTaskPriorityGet(nullptr), &handle);
    TEST_ASSERT_EQUAL(pdPASS, created);
    idfxx::delay(100ms);
    const bool returned = state.returned;
    vTaskDelete(handle);
    idfxx::delay(idfxx::next_tick); // let the idle task clean up the helper
    TEST_ASSERT_FALSE(returned);
}

} // namespace

TEST_CASE("delay_until() with a coarse or floating-point far deadline does not return", "[idfxx][sched]") {
    assert_does_not_return([] { idfxx::delay_until(steady_seconds::max()); });
    assert_does_not_return([] { idfxx::delay_until(tick_hours::max()); });
    assert_does_not_return([] { idfxx::delay_until(steady_double{std::chrono::duration<double>(1e300)}); });
    assert_does_not_return([] { idfxx::delay_until(tick_double{std::chrono::duration<double>(1e300)}); });
}

// delay() converts a duration to microseconds without overflow
static_assert(idfxx::detail::delay_microseconds(1500ns) == 2us);
static_assert(idfxx::detail::delay_microseconds(3ms) == 3000us);
static_assert(idfxx::detail::delay_microseconds(0s) == 0us);
static_assert(idfxx::detail::delay_microseconds(-5s) == 0us);
static_assert(idfxx::detail::delay_microseconds(std::chrono::hours::min()) == 0us);
static_assert(idfxx::detail::delay_microseconds(std::chrono::duration<double>(-1e300)) == 0us);
static_assert(idfxx::detail::delay_microseconds(std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN())) ==
              0us);
static_assert(idfxx::detail::delay_microseconds(std::chrono::duration<double>(0.0000015)) == 2us);
static_assert(idfxx::detail::delay_microseconds(idfxx::chrono::detail::max_timeout) ==
              idfxx::chrono::detail::max_timeout);
static_assert(idfxx::detail::delay_microseconds(idfxx::chrono::detail::max_timeout - 1h) ==
              idfxx::chrono::detail::max_timeout - 1h);
static_assert(idfxx::detail::delay_microseconds(idfxx::chrono::detail::max_timeout + 1h) ==
              idfxx::chrono::detail::max_timeout);
static_assert(idfxx::detail::delay_microseconds(std::chrono::hours::max()) == idfxx::chrono::detail::max_timeout);
static_assert(idfxx::detail::delay_microseconds(std::chrono::seconds::max()) == idfxx::chrono::detail::max_timeout);
static_assert(idfxx::detail::delay_microseconds(std::chrono::microseconds::max()) == idfxx::chrono::detail::max_timeout);
static_assert(idfxx::detail::delay_microseconds(std::chrono::nanoseconds::max()) == idfxx::chrono::detail::max_timeout);
static_assert(idfxx::detail::delay_microseconds(short_hours::max()) == short_hours::max());
static_assert(idfxx::detail::delay_microseconds(std::chrono::duration<double>(1e300)) ==
              idfxx::chrono::detail::max_timeout);
static_assert(idfxx::detail::delay_microseconds(std::chrono::duration<double>(std::numeric_limits<double>::infinity())) ==
              idfxx::chrono::detail::max_timeout);
// An unsigned count above the range of std::chrono::microseconds, and a floating-point count that
// overflows when converted to microseconds, are as long as the longest delay
static_assert(idfxx::detail::delay_microseconds(std::chrono::duration<uint64_t, std::micro>::max()) ==
              idfxx::chrono::detail::max_timeout);
static_assert(idfxx::detail::delay_microseconds(std::chrono::duration<uint64_t, std::micro>(1ULL << 63)) ==
              idfxx::chrono::detail::max_timeout);
static_assert(idfxx::detail::delay_microseconds(std::chrono::duration<double, std::ratio<3600>>(1e300)) ==
              idfxx::chrono::detail::max_timeout);
static_assert(idfxx::detail::delay_microseconds(std::chrono::duration<float, std::milli>(3e38f)) ==
              idfxx::chrono::detail::max_timeout);

TEST_CASE("delay() with a negative or NaN duration returns immediately", "[idfxx][sched]") {
    TEST_ASSERT_TRUE(returns_without_blocking([] { idfxx::delay(std::chrono::hours::min()); }));
    TEST_ASSERT_TRUE(returns_without_blocking([] {
        idfxx::delay(std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN()));
    }));
}

TEST_CASE("delay() with a huge duration does not return", "[idfxx][sched]") {
    assert_does_not_return([] { idfxx::delay(std::chrono::hours::max()); });
    assert_does_not_return([] { idfxx::delay(std::chrono::duration<double>(1e300)); });
    assert_does_not_return([] { idfxx::delay(std::chrono::microseconds::max()); });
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

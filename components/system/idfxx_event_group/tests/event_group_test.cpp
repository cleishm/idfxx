// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx event_group
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include <idfxx/event_group>
#include <unity.h>

#include <atomic>
#include <chrono>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <tuple>
#include <idfxx/chrono>
#include <idfxx/sched>
#include <idfxx/task>
#include <type_traits>

using namespace idfxx;
using namespace std::chrono_literals;

enum class test_event : uint32_t {
    event_a = 1u << 0,
    event_b = 1u << 1,
    event_c = 1u << 2,
    event_d = 1u << 3,
};
template<>
inline constexpr bool idfxx::enable_flags_operators<test_event> = true;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// event_group<test_event> is not copyable
static_assert(!std::is_copy_constructible_v<event_group<test_event>>);
static_assert(!std::is_copy_assignable_v<event_group<test_event>>);

// event_group<test_event> is move-only
static_assert(std::is_move_constructible_v<event_group<test_event>>);
static_assert(std::is_move_assignable_v<event_group<test_event>>);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

// =============================================================================
// Construction tests
// =============================================================================

TEST_CASE("event_group constructor succeeds", "[idfxx][event_group]") {
    event_group<test_event> eg;
    TEST_ASSERT_NOT_NULL(eg.idf_handle());
}

// =============================================================================
// Set and get tests
// =============================================================================

TEST_CASE("event_group set and get round-trip", "[idfxx][event_group]") {
    event_group<test_event> eg;

    eg.set(test_event::event_a);
    auto bits = eg.get();
    TEST_ASSERT_TRUE(bits.contains(test_event::event_a));
    TEST_ASSERT_FALSE(bits.contains(test_event::event_b));

    eg.set(test_event::event_b);
    bits = eg.get();
    TEST_ASSERT_TRUE(bits.contains(test_event::event_a));
    TEST_ASSERT_TRUE(bits.contains(test_event::event_b));
}

TEST_CASE("event_group set returns bits at time of return", "[idfxx][event_group]") {
    event_group<test_event> eg;

    auto returned = eg.set(test_event::event_a);
    TEST_ASSERT_TRUE(returned.contains(test_event::event_a));

    returned = eg.set(test_event::event_b);
    TEST_ASSERT_TRUE(returned.contains(test_event::event_a));
    TEST_ASSERT_TRUE(returned.contains(test_event::event_b));
}

// =============================================================================
// Clear tests
// =============================================================================

TEST_CASE("event_group clear returns previous bits and clears", "[idfxx][event_group]") {
    event_group<test_event> eg;

    eg.set(test_event::event_a | test_event::event_b);

    auto prev = eg.clear(test_event::event_a);
    TEST_ASSERT_TRUE(prev.contains(test_event::event_a));
    TEST_ASSERT_TRUE(prev.contains(test_event::event_b));

    auto bits = eg.get();
    TEST_ASSERT_FALSE(bits.contains(test_event::event_a));
    TEST_ASSERT_TRUE(bits.contains(test_event::event_b));
}

// =============================================================================
// Wait tests
// =============================================================================

TEST_CASE("event_group wait any satisfied immediately", "[idfxx][event_group]") {
    event_group<test_event> eg;

    eg.set(test_event::event_a);

    auto wait_result = eg.try_wait(test_event::event_a | test_event::event_b, wait_mode::any, 0ms, false);
    TEST_ASSERT_TRUE(wait_result.has_value());
    TEST_ASSERT_TRUE(wait_result->contains(test_event::event_a));
}

TEST_CASE("event_group wait all satisfied immediately", "[idfxx][event_group]") {
    event_group<test_event> eg;

    eg.set(test_event::event_a | test_event::event_b);

    auto wait_result = eg.try_wait(test_event::event_a | test_event::event_b, wait_mode::all, 0ms, false);
    TEST_ASSERT_TRUE(wait_result.has_value());
    TEST_ASSERT_TRUE(wait_result->contains(test_event::event_a));
    TEST_ASSERT_TRUE(wait_result->contains(test_event::event_b));
}

TEST_CASE("event_group wait any times out with no bits set", "[idfxx][event_group]") {
    event_group<test_event> eg;

    auto wait_result = eg.try_wait(test_event::event_a, wait_mode::any, 10ms);
    TEST_ASSERT_FALSE(wait_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), wait_result.error().value());
}

TEST_CASE("event_group wait all times out with partial bits set", "[idfxx][event_group]") {
    event_group<test_event> eg;

    eg.set(test_event::event_a);

    auto wait_result = eg.try_wait(test_event::event_a | test_event::event_b, wait_mode::all, 10ms);
    TEST_ASSERT_FALSE(wait_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), wait_result.error().value());
}

TEST_CASE("event_group wait with clear_on_exit clears bits", "[idfxx][event_group]") {
    event_group<test_event> eg;

    eg.set(test_event::event_a | test_event::event_b);

    auto wait_result = eg.try_wait(test_event::event_a, wait_mode::any, 0ms, true);
    TEST_ASSERT_TRUE(wait_result.has_value());

    // event_a should be cleared, event_b should remain
    auto bits = eg.get();
    TEST_ASSERT_FALSE(bits.contains(test_event::event_a));
    TEST_ASSERT_TRUE(bits.contains(test_event::event_b));
}

TEST_CASE("event_group wait with clear_on_exit=false preserves bits", "[idfxx][event_group]") {
    event_group<test_event> eg;

    eg.set(test_event::event_a | test_event::event_b);

    auto wait_result = eg.try_wait(test_event::event_a, wait_mode::any, 0ms, false);
    TEST_ASSERT_TRUE(wait_result.has_value());

    // Both bits should remain set
    auto bits = eg.get();
    TEST_ASSERT_TRUE(bits.contains(test_event::event_a));
    TEST_ASSERT_TRUE(bits.contains(test_event::event_b));
}

// =============================================================================
// Blocking wait tests (multi-task)
// =============================================================================

TEST_CASE("event_group blocking wait any - other task sets bits", "[idfxx][event_group]") {
    event_group<test_event> eg;

    std::atomic<bool> received{false};

    // Waiter task: blocks waiting for event_a
    auto t = task::make(task::config{.name = "eg_wait"}, [&eg, &received](task::self&) {
        auto r = eg.try_wait(test_event::event_a, wait_mode::any, 500ms);
        if (r.has_value()) {
            received.store(true);
        }
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Let waiter block
    idfxx::delay(50ms);
    TEST_ASSERT_FALSE(received.load());

    // Set the bit
    eg.set(test_event::event_a);

    // Wait for waiter to complete
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(received.load());
}

TEST_CASE("event_group blocking wait all - two tasks set different bits", "[idfxx][event_group]") {
    event_group<test_event> eg;

    std::atomic<bool> received{false};

    // Waiter task: blocks waiting for both event_a and event_b
    auto waiter = task::make(task::config{.name = "eg_all"}, [&eg, &received](task::self&) {
        auto r = eg.try_wait(test_event::event_a | test_event::event_b, wait_mode::all, 500ms);
        if (r.has_value()) {
            received.store(true);
        }
    });
    TEST_ASSERT_TRUE(waiter.has_value());

    // Task 1 sets event_a
    auto setter1 = task::make(task::config{.name = "eg_set1"}, [&eg](task::self&) {
        idfxx::delay(50ms);
        eg.set(test_event::event_a);
    });
    TEST_ASSERT_TRUE(setter1.has_value());

    // Task 2 sets event_b
    auto setter2 = task::make(task::config{.name = "eg_set2"}, [&eg](task::self&) {
        idfxx::delay(100ms);
        eg.set(test_event::event_b);
    });
    TEST_ASSERT_TRUE(setter2.has_value());

    // Wait for all tasks to complete
    auto join1 = waiter->try_join(1000ms);
    TEST_ASSERT_TRUE(join1.has_value());
    auto join2 = setter1->try_join(1000ms);
    TEST_ASSERT_TRUE(join2.has_value());
    auto join3 = setter2->try_join(1000ms);
    TEST_ASSERT_TRUE(join3.has_value());

    TEST_ASSERT_TRUE(received.load());
}

// =============================================================================
// Deadline tests
// =============================================================================

TEST_CASE("event_group wait_until with expired deadline returns immediately", "[idfxx][event_group]") {
    event_group<test_event> eg;

    auto past = chrono::tick_clock::now() - 100ms;
    auto wait_result = eg.try_wait_until(test_event::event_a, wait_mode::any, past);
    TEST_ASSERT_FALSE(wait_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), wait_result.error().value());
}

// =============================================================================
// Sync tests
// =============================================================================

TEST_CASE("event_group sync - two tasks rendezvous", "[idfxx][event_group]") {
    event_group<test_event> eg;

    std::atomic<bool> task1_synced{false};
    std::atomic<bool> task2_synced{false};

    auto wait_bits = test_event::event_a | test_event::event_b;

    // Task 1: sets event_a, waits for both
    auto t1 = task::make({.name = "eg_sync1"}, [&eg, &task1_synced, wait_bits](task::self&) {
        auto r = eg.try_sync(test_event::event_a, wait_bits, 500ms);
        if (r.has_value()) {
            task1_synced.store(true);
        }
    });
    TEST_ASSERT_TRUE(t1.has_value());

    // Task 2: sets event_b, waits for both
    auto t2 = task::make({.name = "eg_sync2"}, [&eg, &task2_synced, wait_bits](task::self&) {
        auto r = eg.try_sync(test_event::event_b, wait_bits, 500ms);
        if (r.has_value()) {
            task2_synced.store(true);
        }
    });
    TEST_ASSERT_TRUE(t2.has_value());

    // Wait for both tasks
    auto join1 = t1->try_join(1000ms);
    TEST_ASSERT_TRUE(join1.has_value());
    auto join2 = t2->try_join(1000ms);
    TEST_ASSERT_TRUE(join2.has_value());

    TEST_ASSERT_TRUE(task1_synced.load());
    TEST_ASSERT_TRUE(task2_synced.load());
}

TEST_CASE("event_group sync times out", "[idfxx][event_group]") {
    event_group<test_event> eg;

    // Sync waiting for event_b, but nobody sets it
    auto sync_result =
        eg.try_sync(test_event::event_a, test_event::event_a | test_event::event_b, 10ms);
    TEST_ASSERT_FALSE(sync_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), sync_result.error().value());
}

TEST_CASE("event_group wait_until with a past tick_clock deadline returns at once", "[idfxx][event_group]") {
    event_group<test_event> eg;

    const auto start = xTaskGetTickCount();
    auto past = chrono::tick_clock::now() - chrono::tick_clock::duration{5};
    auto wait_result = eg.try_wait_until(test_event::event_a, wait_mode::any, past);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(wait_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), wait_result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

TEST_CASE("event_group try_sync_until with a past tick_clock deadline returns at once", "[idfxx][event_group]") {
    event_group<test_event> eg;

    const auto start = xTaskGetTickCount();
    auto past = chrono::tick_clock::now() - chrono::tick_clock::duration{5};
    auto result = eg.try_sync_until(test_event::event_a, test_event::event_a | test_event::event_b, past);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

TEST_CASE("event_group wait_until with future deadline succeeds", "[idfxx][event_group]") {
    event_group<test_event> eg;

    eg.set(test_event::event_a);

    auto deadline = chrono::tick_clock::now() + 100ms;
    auto result = eg.try_wait_until(test_event::event_a, wait_mode::any, deadline);
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_TRUE(result->contains(test_event::event_a));
}

TEST_CASE("event_group try_sync_until succeeds", "[idfxx][event_group]") {
    event_group<test_event> eg;

    auto wait_bits = test_event::event_a | test_event::event_b;

    // Task sets event_b
    auto t = task::make(task::config{.name = "sync_until"}, [&eg](task::self&) {
        idfxx::delay(50ms);
        std::ignore = eg.try_sync(test_event::event_b, test_event::event_a | test_event::event_b, 500ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    auto deadline = chrono::tick_clock::now() + 1s;
    auto result = eg.try_sync_until(test_event::event_a, wait_bits, deadline);
    TEST_ASSERT_TRUE(result.has_value());

    auto join = t->try_join(1s);
    TEST_ASSERT_TRUE(join.has_value());
}

TEST_CASE("event_group try_sync_until times out with past deadline", "[idfxx][event_group]") {
    event_group<test_event> eg;

    auto past = chrono::tick_clock::now();
    auto result = eg.try_sync_until(test_event::event_a, test_event::event_a | test_event::event_b, past);
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), result.error().value());
}

TEST_CASE("event_group try_sync_until with a coarse max() deadline succeeds at once", "[idfxx][event_group]") {
    event_group<test_event> eg;

    // The set bits contain the wait bits, so the sync completes at once
    const auto deadline = std::chrono::time_point<std::chrono::steady_clock, std::chrono::seconds>::max();
    auto result = eg.try_sync_until(test_event::event_a | test_event::event_b, test_event::event_a, deadline);
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_TRUE(result->contains(test_event::event_a));
}

TEST_CASE("event_group try_sync_until with a coarse max() deadline waits for the other task", "[idfxx][event_group]") {
    event_group<test_event> eg;

    auto wait_bits = test_event::event_a | test_event::event_b;

    // Task sets event_b
    auto t = task::make(task::config{.name = "sync_coarse"}, [&eg](task::self&) {
        idfxx::delay(50ms);
        std::ignore = eg.try_sync(test_event::event_b, test_event::event_a | test_event::event_b, 500ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    const auto deadline = std::chrono::time_point<std::chrono::steady_clock, std::chrono::hours>::max();
    auto result = eg.try_sync_until(test_event::event_a, wait_bits, deadline);
    TEST_ASSERT_TRUE(result.has_value());

    auto join = t->try_join(1s);
    TEST_ASSERT_TRUE(join.has_value());
}

TEST_CASE("event_group try_wait_until with a coarse max() deadline waits for the bits", "[idfxx][event_group]") {
    event_group<test_event> eg;

    auto t = task::make(task::config{.name = "wait_coarse"}, [&eg](task::self&) {
        idfxx::delay(50ms);
        eg.set(test_event::event_c);
    });
    TEST_ASSERT_TRUE(t.has_value());

    const auto deadline = std::chrono::time_point<std::chrono::steady_clock, std::chrono::seconds>::max();
    auto result = eg.try_wait_until(test_event::event_c, wait_mode::any, deadline);
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_TRUE(result->contains(test_event::event_c));

    auto join = t->try_join(1s);
    TEST_ASSERT_TRUE(join.has_value());
}

// =============================================================================
// Short timeout tests
// =============================================================================

TEST_CASE("event_group try_wait with a short timeout waits until the timeout has passed", "[idfxx][event_group]") {
    event_group<test_event> eg;

    // Timeouts shorter than one tick, and between two ticks
    for (const auto timeout : {1ms, 5ms, 15ms}) {
        const auto start = std::chrono::steady_clock::now();
        auto wait_result = eg.try_wait(test_event::event_a, wait_mode::any, timeout);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        TEST_ASSERT_FALSE(wait_result.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), wait_result.error().value());
        TEST_ASSERT_TRUE(elapsed >= timeout);
        TEST_ASSERT_TRUE(elapsed <= timeout + chrono::tick_clock::duration{2} + 50ms);
    }
}

TEST_CASE("event_group try_wait with mode all and a short timeout waits until the timeout has passed", "[idfxx][event_group]") {
    event_group<test_event> eg;
    eg.set(test_event::event_a);

    const auto start = std::chrono::steady_clock::now();
    auto wait_result = eg.try_wait(test_event::event_a | test_event::event_b, 5ms);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_ASSERT_FALSE(wait_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), wait_result.error().value());
    TEST_ASSERT_TRUE(elapsed >= 5ms);
    TEST_ASSERT_TRUE(elapsed <= 5ms + chrono::tick_clock::duration{2} + 50ms);
    // The timed-out wait did not clear the bit that was set
    TEST_ASSERT_TRUE(eg.get().contains(test_event::event_a));
}

TEST_CASE("event_group try_wait_until with a near steady_clock deadline waits until the deadline", "[idfxx][event_group]") {
    event_group<test_event> eg;

    const auto deadline = std::chrono::steady_clock::now() + 5ms;
    auto wait_result = eg.try_wait_until(test_event::event_a, wait_mode::any, deadline);
    const auto now = std::chrono::steady_clock::now();
    TEST_ASSERT_FALSE(wait_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), wait_result.error().value());
    TEST_ASSERT_TRUE(now >= deadline);
    TEST_ASSERT_TRUE(now <= deadline + chrono::tick_clock::duration{2} + 50ms);
}

TEST_CASE("event_group try_wait with a zero timeout returns at once", "[idfxx][event_group]") {
    event_group<test_event> eg;

    const auto start = xTaskGetTickCount();
    auto wait_result = eg.try_wait(test_event::event_a, wait_mode::any, 0ms);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(wait_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), wait_result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

TEST_CASE("event_group try_wait_until with a passed steady_clock deadline returns at once", "[idfxx][event_group]") {
    event_group<test_event> eg;

    using std::chrono::steady_clock;
    for (const auto deadline : {steady_clock::now() - 100ms, steady_clock::time_point::min()}) {
        const auto start = xTaskGetTickCount();
        auto wait_result = eg.try_wait_until(test_event::event_a, wait_mode::any, deadline);
        const auto elapsed = xTaskGetTickCount() - start;
        TEST_ASSERT_FALSE(wait_result.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), wait_result.error().value());
        TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
    }
}

TEST_CASE("event_group try_sync with a short timeout waits until the timeout has passed", "[idfxx][event_group]") {
    // Timeouts shorter than one tick, and between two ticks
    for (const auto timeout : {1ms, 5ms, 15ms}) {
        event_group<test_event> eg;
        const auto start = std::chrono::steady_clock::now();
        auto sync_result = eg.try_sync(test_event::event_a, test_event::event_a | test_event::event_b, timeout);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        TEST_ASSERT_FALSE(sync_result.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), sync_result.error().value());
        TEST_ASSERT_TRUE(elapsed >= timeout);
        TEST_ASSERT_TRUE(elapsed <= timeout + chrono::tick_clock::duration{2} + 50ms);
        // The bit that the sync set stays set after the timeout
        TEST_ASSERT_TRUE(eg.get().contains(test_event::event_a));
    }
}

TEST_CASE("event_group try_sync_until with a near steady_clock deadline waits until the deadline", "[idfxx][event_group]") {
    event_group<test_event> eg;

    const auto deadline = std::chrono::steady_clock::now() + 5ms;
    auto sync_result = eg.try_sync_until(test_event::event_a, test_event::event_a | test_event::event_b, deadline);
    const auto now = std::chrono::steady_clock::now();
    TEST_ASSERT_FALSE(sync_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), sync_result.error().value());
    TEST_ASSERT_TRUE(now >= deadline);
    TEST_ASSERT_TRUE(now <= deadline + chrono::tick_clock::duration{2} + 50ms);
}

TEST_CASE("event_group try_sync with a zero timeout returns at once", "[idfxx][event_group]") {
    event_group<test_event> eg;

    const auto start = xTaskGetTickCount();
    auto sync_result = eg.try_sync(test_event::event_a, test_event::event_a | test_event::event_b, 0ms);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(sync_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), sync_result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

TEST_CASE("event_group try_sync_until with a passed steady_clock deadline returns at once", "[idfxx][event_group]") {
    event_group<test_event> eg;

    using std::chrono::steady_clock;
    for (const auto deadline : {steady_clock::now() - 100ms, steady_clock::time_point::min()}) {
        const auto start = xTaskGetTickCount();
        auto sync_result = eg.try_sync_until(test_event::event_a, test_event::event_a | test_event::event_b, deadline);
        const auto elapsed = xTaskGetTickCount() - start;
        TEST_ASSERT_FALSE(sync_result.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), sync_result.error().value());
        TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
    }
}

// =============================================================================
// ISR operation tests
// =============================================================================

namespace {

// Flag enums with internal linkage. The members of an event group of such an enum also have
// internal linkage. Only the first test below uses sample_event, so the ISR methods of its event
// group are unused in this file.
enum class sample_event : uint32_t {
    ready = 1u << 0,
};

enum class local_event : uint32_t {
    first = 1u << 0,
    second = 1u << 1,
};

} // namespace

template<>
inline constexpr bool idfxx::enable_flags_operators<sample_event> = true;
template<>
inline constexpr bool idfxx::enable_flags_operators<local_event> = true;

// The test app builds with -Werror=unused-function. This test fails to build if the header gives a
// false "declared 'static' but never defined" warning for the ISR methods that it does not call.
TEST_CASE(
    "event_group of an internal-linkage enum builds without its ISR methods",
    "[idfxx][event_group]"
) {
    event_group<sample_event> eg;

    eg.set(sample_event::ready);
    TEST_ASSERT_TRUE(eg.get().contains(sample_event::ready));
}

// Member pointers to the ISR methods, for an enum with internal linkage and for an enum with
// external linkage. They are mutable and outside the anonymous namespace, so that the compiler
// cannot replace a call through them with a direct call. As a result, the compiler emits each ISR
// method out of line for both enums. The test below fails to build if those copies are put in one
// section ("section type conflict").
namespace event_group_isr_test {

auto local_set = &event_group<local_event>::set_from_isr;
auto local_clear = &event_group<local_event>::clear_from_isr;
auto local_get = &event_group<local_event>::get_from_isr;
auto test_set = &event_group<test_event>::set_from_isr;
auto test_clear = &event_group<test_event>::clear_from_isr;
auto test_get = &event_group<test_event>::get_from_isr;

} // namespace event_group_isr_test

TEST_CASE("event_group ISR methods work through member pointers", "[idfxx][event_group]") {
    using namespace event_group_isr_test;

    event_group<local_event> local_eg;
    event_group<test_event> test_eg;

    // The set and the clear are deferred to the timer daemon task.
    TEST_ASSERT_TRUE((local_eg.*local_set)(local_event::first | local_event::second).success);
    TEST_ASSERT_TRUE((test_eg.*test_set)(test_event::event_a | test_event::event_b).success);
    idfxx::delay(20ms);
    TEST_ASSERT_TRUE((local_eg.*local_get)().contains(local_event::first | local_event::second));
    TEST_ASSERT_TRUE((test_eg.*test_get)().contains(test_event::event_a | test_event::event_b));

    auto local_before = (local_eg.*local_clear)(local_event::first);
    TEST_ASSERT_TRUE(local_before.contains(local_event::first));
    auto test_before = (test_eg.*test_clear)(test_event::event_a);
    TEST_ASSERT_TRUE(test_before.contains(test_event::event_a));
    idfxx::delay(20ms);
    TEST_ASSERT_FALSE((local_eg.*local_get)().contains(local_event::first));
    TEST_ASSERT_TRUE((local_eg.*local_get)().contains(local_event::second));
    TEST_ASSERT_FALSE((test_eg.*test_get)().contains(test_event::event_a));
    TEST_ASSERT_TRUE((test_eg.*test_get)().contains(test_event::event_b));
}

// =============================================================================
// Destructor test
// =============================================================================

TEST_CASE("event_group destructor cleans up", "[idfxx][event_group]") {
    {
        event_group<test_event> eg;

        eg.set(test_event::event_a | test_event::event_b);

        // Event group goes out of scope with bits still set
    }

    // If we get here without crashing, cleanup worked
    idfxx::delay(10ms);
}

// =============================================================================
// Exception-based API tests
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS

TEST_CASE("event_group wait succeeds via exception API", "[idfxx][event_group]") {
    event_group<test_event> eg;

    eg.set(test_event::event_a);

    auto bits = eg.wait(test_event::event_a, wait_mode::any, 0ms);
    TEST_ASSERT_TRUE(bits.contains(test_event::event_a));
}

TEST_CASE("event_group wait throws on timeout", "[idfxx][event_group]") {
    event_group<test_event> eg;

    bool threw = false;
    try {
        eg.wait(test_event::event_a, wait_mode::any, 0ms);
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);
}

TEST_CASE("event_group wait_until succeeds via exception API", "[idfxx][event_group]") {
    event_group<test_event> eg;

    eg.set(test_event::event_b);

    auto deadline = idfxx::chrono::tick_clock::now() + 100ms;
    auto bits = eg.wait_until(test_event::event_b, wait_mode::any, deadline);
    TEST_ASSERT_TRUE(bits.contains(test_event::event_b));
}

TEST_CASE("event_group wait_until throws on deadline", "[idfxx][event_group]") {
    event_group<test_event> eg;

    bool threw = false;
    try {
        auto deadline = idfxx::chrono::tick_clock::now(); // already past
        eg.wait_until(test_event::event_a, wait_mode::any, deadline);
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);
}

#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

// =============================================================================
// Moved-from state tests
// =============================================================================

TEST_CASE("moved-from event_group returns defaults", "[idfxx][event_group]") {
    event_group<test_event> eg;
    eg.set(test_event::event_a);

    auto moved = std::move(eg);

    // moved-from object: simple operations return default values
    TEST_ASSERT_NULL(eg.idf_handle());
    TEST_ASSERT_TRUE(eg.get().empty());
    TEST_ASSERT_TRUE(eg.set(test_event::event_b).empty());
    TEST_ASSERT_TRUE(eg.clear(test_event::event_a).empty());

    // result-based wait on moved-from returns invalid_state
    auto wait_result = eg.try_wait(test_event::event_a, wait_mode::any, 0ms);
    TEST_ASSERT_FALSE(wait_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), wait_result.error().value());

    // Moved-to object should work normally
    TEST_ASSERT_NOT_NULL(moved.idf_handle());
    TEST_ASSERT_FALSE(moved.get().empty());
}

TEST_CASE("event_group move assignment cleans up target", "[idfxx][event_group]") {
    event_group<test_event> eg1;
    event_group<test_event> eg2;

    eg1.set(test_event::event_a);
    eg2.set(test_event::event_b);

    // Move assignment should clean up target
    eg1 = std::move(eg2);

    TEST_ASSERT_NOT_NULL(eg1.idf_handle());
    TEST_ASSERT_NULL(eg2.idf_handle());
    TEST_ASSERT_TRUE(eg1.get().contains(test_event::event_b));
}

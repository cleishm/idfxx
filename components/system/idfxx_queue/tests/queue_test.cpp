// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx queue
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include <idfxx/queue>
#include <unity.h>

#include <atomic>
#include <chrono>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <idfxx/chrono>
#include <idfxx/memory>
#include <idfxx/sched>
#include <idfxx/task>
#include <string>
#include <type_traits>

using namespace idfxx;
using namespace std::chrono_literals;

struct point {
    int x;
    int y;
};

struct sensor_data {
    uint32_t id;
    float value;
};

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// queue<int> is not default constructible
static_assert(!std::is_default_constructible_v<queue<int>>);

// queue<int> is not copyable
static_assert(!std::is_copy_constructible_v<queue<int>>);
static_assert(!std::is_copy_assignable_v<queue<int>>);

// queue<int> is move-only
static_assert(std::is_move_constructible_v<queue<int>>);
static_assert(std::is_move_assignable_v<queue<int>>);

// queue<std::string> is rejected at compile time (not trivially copyable)
static_assert(!std::is_trivially_copyable_v<std::string>);
// Note: queue<std::string> would fail the requires clause

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

// =============================================================================
// Construction tests
// =============================================================================

TEST_CASE("queue::make succeeds", "[idfxx][queue]") {
    auto result = queue<int>::make(10);
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_NOT_NULL(result->idf_handle());
}

TEST_CASE("queue::make with length 0 returns invalid_arg", "[idfxx][queue]") {
    auto result = queue<int>::make(0);
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), result.error().value());
}

TEST_CASE("queue::make with struct type", "[idfxx][queue]") {
    static_assert(std::is_trivially_copyable_v<point>);

    auto result = queue<point>::make(5);
    TEST_ASSERT_TRUE(result.has_value());
}

// =============================================================================
// Send and receive tests
// =============================================================================

TEST_CASE("queue send and receive round-trip", "[idfxx][queue]") {
    auto result = queue<int>::make(10);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    auto send_result = q.try_send(42);
    TEST_ASSERT_TRUE(send_result.has_value());

    auto recv_result = q.try_receive(0ms);
    TEST_ASSERT_TRUE(recv_result.has_value());
    TEST_ASSERT_EQUAL(42, *recv_result);
}

TEST_CASE("queue maintains FIFO order", "[idfxx][queue]") {
    auto result = queue<int>::make(10);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    TEST_ASSERT_TRUE(q.try_send(1).has_value());
    TEST_ASSERT_TRUE(q.try_send(2).has_value());
    TEST_ASSERT_TRUE(q.try_send(3).has_value());

    TEST_ASSERT_EQUAL(1, q.try_receive(0ms).value());
    TEST_ASSERT_EQUAL(2, q.try_receive(0ms).value());
    TEST_ASSERT_EQUAL(3, q.try_receive(0ms).value());
}

TEST_CASE("queue send_to_front puts item at front", "[idfxx][queue]") {
    auto result = queue<int>::make(10);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    TEST_ASSERT_TRUE(q.try_send(1).has_value());
    TEST_ASSERT_TRUE(q.try_send(2).has_value());
    TEST_ASSERT_TRUE(q.try_send_to_front(99).has_value());

    TEST_ASSERT_EQUAL(99, q.try_receive(0ms).value());
    TEST_ASSERT_EQUAL(1, q.try_receive(0ms).value());
    TEST_ASSERT_EQUAL(2, q.try_receive(0ms).value());
}

TEST_CASE("queue send to full queue times out", "[idfxx][queue]") {
    auto result = queue<int>::make(2);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    TEST_ASSERT_TRUE(q.try_send(1).has_value());
    TEST_ASSERT_TRUE(q.try_send(2).has_value());

    auto send_result = q.try_send(3, 10ms);
    TEST_ASSERT_FALSE(send_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), send_result.error().value());
}

TEST_CASE("queue receive from empty queue times out", "[idfxx][queue]") {
    auto result = queue<int>::make(10);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    auto recv_result = q.try_receive(10ms);
    TEST_ASSERT_FALSE(recv_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), recv_result.error().value());
}

TEST_CASE("queue receive with a negative timeout returns at once", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    const auto start = xTaskGetTickCount();
    auto recv_result = q.try_receive(-1s);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(recv_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), recv_result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

TEST_CASE("queue send and receive struct type", "[idfxx][queue]") {
    auto result = queue<sensor_data>::make(5);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    TEST_ASSERT_TRUE(q.try_send({.id = 1, .value = 3.14f}).has_value());
    TEST_ASSERT_TRUE(q.try_send({.id = 2, .value = 2.72f}).has_value());

    auto item1 = q.try_receive(0ms);
    TEST_ASSERT_TRUE(item1.has_value());
    TEST_ASSERT_EQUAL(1, item1->id);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 3.14f, item1->value);

    auto item2 = q.try_receive(0ms);
    TEST_ASSERT_TRUE(item2.has_value());
    TEST_ASSERT_EQUAL(2, item2->id);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 2.72f, item2->value);
}

// =============================================================================
// Peek tests
// =============================================================================

TEST_CASE("queue peek returns item without removing", "[idfxx][queue]") {
    auto result = queue<int>::make(10);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    TEST_ASSERT_TRUE(q.try_send(42).has_value());

    auto peek_result = q.try_peek(0ms);
    TEST_ASSERT_TRUE(peek_result.has_value());
    TEST_ASSERT_EQUAL(42, *peek_result);

    // Item should still be in the queue
    TEST_ASSERT_EQUAL(1, q.size());

    auto recv_result = q.try_receive(0ms);
    TEST_ASSERT_TRUE(recv_result.has_value());
    TEST_ASSERT_EQUAL(42, *recv_result);
}

TEST_CASE("queue peek on empty queue times out", "[idfxx][queue]") {
    auto result = queue<int>::make(10);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    auto peek_result = q.try_peek(10ms);
    TEST_ASSERT_FALSE(peek_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), peek_result.error().value());
}

// =============================================================================
// Overwrite tests
// =============================================================================

TEST_CASE("queue overwrite on single-item queue", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    q.overwrite(10);
    TEST_ASSERT_EQUAL(1, q.size());

    q.overwrite(20);
    TEST_ASSERT_EQUAL(1, q.size());

    q.overwrite(30);
    TEST_ASSERT_EQUAL(1, q.size());

    auto recv_result = q.try_receive(0ms);
    TEST_ASSERT_TRUE(recv_result.has_value());
    TEST_ASSERT_EQUAL(30, *recv_result);
}

// =============================================================================
// Query and reset tests
// =============================================================================

TEST_CASE("queue size/available/empty/full track state", "[idfxx][queue]") {
    auto result = queue<int>::make(3);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    // Initially empty
    TEST_ASSERT_EQUAL(0, q.size());
    TEST_ASSERT_EQUAL(3, q.available());
    TEST_ASSERT_TRUE(q.empty());
    TEST_ASSERT_FALSE(q.full());

    // Add one item
    TEST_ASSERT_TRUE(q.try_send(1).has_value());
    TEST_ASSERT_EQUAL(1, q.size());
    TEST_ASSERT_EQUAL(2, q.available());
    TEST_ASSERT_FALSE(q.empty());
    TEST_ASSERT_FALSE(q.full());

    // Fill up
    TEST_ASSERT_TRUE(q.try_send(2).has_value());
    TEST_ASSERT_TRUE(q.try_send(3).has_value());
    TEST_ASSERT_EQUAL(3, q.size());
    TEST_ASSERT_EQUAL(0, q.available());
    TEST_ASSERT_FALSE(q.empty());
    TEST_ASSERT_TRUE(q.full());

    // Remove one
    TEST_ASSERT_TRUE(q.try_receive(0ms).has_value());
    TEST_ASSERT_EQUAL(2, q.size());
    TEST_ASSERT_EQUAL(1, q.available());
    TEST_ASSERT_FALSE(q.empty());
    TEST_ASSERT_FALSE(q.full());
}

TEST_CASE("queue reset empties the queue", "[idfxx][queue]") {
    auto result = queue<int>::make(10);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    TEST_ASSERT_TRUE(q.try_send(1).has_value());
    TEST_ASSERT_TRUE(q.try_send(2).has_value());
    TEST_ASSERT_TRUE(q.try_send(3).has_value());
    TEST_ASSERT_EQUAL(3, q.size());

    q.reset();
    TEST_ASSERT_EQUAL(0, q.size());
    TEST_ASSERT_TRUE(q.empty());

    // Should be able to receive nothing
    auto recv_result = q.try_receive(0ms);
    TEST_ASSERT_FALSE(recv_result.has_value());
}

// =============================================================================
// Timeout and deadline tests
// =============================================================================

TEST_CASE("queue blocking send succeeds when consumer frees space", "[idfxx][queue]") {
    auto q_result = queue<int>::make(1);
    TEST_ASSERT_TRUE(q_result.has_value());
    auto& q = *q_result;

    // Fill the queue
    TEST_ASSERT_TRUE(q.try_send(1).has_value());

    std::atomic<bool> sent{false};

    // Producer task: blocks trying to send to a full queue
    auto t = task::make(task::config{.name = "q_producer"}, [&q, &sent](task::self&) {
        auto r = q.try_send(2, 500ms);
        if (r.has_value()) {
            sent.store(true);
        }
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Let producer block
    idfxx::delay(50ms);
    TEST_ASSERT_FALSE(sent.load());

    // Consume item to free space
    auto recv = q.try_receive(0ms);
    TEST_ASSERT_TRUE(recv.has_value());
    TEST_ASSERT_EQUAL(1, *recv);

    // Wait for producer to complete
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(sent.load());

    // Receive the item that the producer sent
    auto recv2 = q.try_receive(0ms);
    TEST_ASSERT_TRUE(recv2.has_value());
    TEST_ASSERT_EQUAL(2, *recv2);
}

TEST_CASE("queue blocking receive succeeds when producer sends", "[idfxx][queue]") {
    auto q_result = queue<int>::make(10);
    TEST_ASSERT_TRUE(q_result.has_value());
    auto& q = *q_result;

    std::atomic<int> received{0};

    // Consumer task: blocks trying to receive from an empty queue
    auto t = task::make(task::config{.name = "q_consumer"}, [&q, &received](task::self&) {
        auto r = q.try_receive(500ms);
        if (r.has_value()) {
            received.store(*r);
        }
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Let consumer block
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(0, received.load());

    // Send an item
    TEST_ASSERT_TRUE(q.try_send(99).has_value());

    // Wait for consumer to receive
    idfxx::delay(100ms);
    TEST_ASSERT_EQUAL(99, received.load());
}

TEST_CASE("queue send_until with expired deadline returns immediately", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    // Fill the queue
    TEST_ASSERT_TRUE(q.try_send(1).has_value());

    // Use a deadline in the past
    auto past = chrono::tick_clock::now() - 100ms;
    auto send_result = q.try_send_until(2, past);
    TEST_ASSERT_FALSE(send_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), send_result.error().value());
}

TEST_CASE("queue receive_until with expired deadline returns immediately", "[idfxx][queue]") {
    auto result = queue<int>::make(10);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    auto past = chrono::tick_clock::now() - 100ms;
    auto recv_result = q.try_receive_until(past);
    TEST_ASSERT_FALSE(recv_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), recv_result.error().value());
}

TEST_CASE("queue send_to_front_until with expired deadline returns immediately", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    TEST_ASSERT_TRUE(q.try_send(1).has_value());

    auto past = chrono::tick_clock::now() - 100ms;
    auto send_result = q.try_send_to_front_until(2, past);
    TEST_ASSERT_FALSE(send_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), send_result.error().value());
}

TEST_CASE("queue peek_until with expired deadline returns immediately", "[idfxx][queue]") {
    auto result = queue<int>::make(10);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    auto past = chrono::tick_clock::now() - 100ms;
    auto peek_result = q.try_peek_until(past);
    TEST_ASSERT_FALSE(peek_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), peek_result.error().value());
}

// =============================================================================
// Multi-task producer-consumer tests
// =============================================================================

TEST_CASE("queue producer-consumer across tasks", "[idfxx][queue]") {
    auto q_result = queue<int>::make(5);
    TEST_ASSERT_TRUE(q_result.has_value());
    auto& q = *q_result;

    constexpr int num_items = 20;
    std::atomic<int> sum{0};

    // Producer task
    auto producer = task::make(task::config{.name = "q_prod"}, [&q](task::self&) {
        for (int i = 1; i <= num_items; ++i) {
            auto r = q.try_send(i, 500ms);
            (void)r;
        }
    });
    TEST_ASSERT_TRUE(producer.has_value());

    // Consumer task
    auto consumer = task::make(task::config{.name = "q_cons"}, [&q, &sum](task::self& self) {
        for (int i = 0; i < num_items; ++i) {
            auto r = q.try_receive(500ms);
            if (r.has_value()) {
                sum.fetch_add(*r);
            }
        }
    });
    TEST_ASSERT_TRUE(consumer.has_value());

    // Wait for both tasks to finish
    auto join1 = producer->try_join(5000ms);
    TEST_ASSERT_TRUE(join1.has_value());

    auto join2 = consumer->try_join(5000ms);
    TEST_ASSERT_TRUE(join2.has_value());

    // Sum of 1..20 = 210
    TEST_ASSERT_EQUAL(210, sum.load());
}

// =============================================================================
// Destructor test
// =============================================================================

TEST_CASE("queue destructor cleans up with items in queue", "[idfxx][queue]") {
    {
        auto result = queue<int>::make(10);
        TEST_ASSERT_TRUE(result.has_value());
        auto& q = *result;

        TEST_ASSERT_TRUE(q.try_send(1).has_value());
        TEST_ASSERT_TRUE(q.try_send(2).has_value());
        TEST_ASSERT_TRUE(q.try_send(3).has_value());

        // Queue goes out of scope with items still in it
    }

    // If we get here without crashing, cleanup worked
    idfxx::delay(10ms);
}

// =============================================================================
// Storage memory tests
// =============================================================================

TEST_CASE("queue::make with explicit internal storage", "[idfxx][queue]") {
    auto result = queue<int>::make(10, memory::capabilities::dram);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;
    TEST_ASSERT_TRUE(q.try_send(42).has_value());
    auto recv = q.try_receive(0ms);
    TEST_ASSERT_TRUE(recv.has_value());
    TEST_ASSERT_EQUAL(42, *recv);
}

#if CONFIG_SPIRAM

// The esp32s3 test app enables PSRAM, but the module may have no PSRAM fitted
// (and QEMU emulates none). Boot then continues without it. PSRAM-backed
// tests are skipped in that case, because allocation failure aborts.
static bool psram_available() {
    return heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
}

TEST_CASE("queue::make with spiram storage", "[idfxx][queue]") {
    if (!psram_available()) {
        TEST_IGNORE_MESSAGE("no PSRAM available");
    }

    auto result = queue<int>::make(10, memory::capabilities::spiram);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    // Verify basic send/receive works with PSRAM-backed queue
    TEST_ASSERT_TRUE(q.try_send(42).has_value());
    TEST_ASSERT_TRUE(q.try_send(99).has_value());

    auto recv1 = q.try_receive(0ms);
    TEST_ASSERT_TRUE(recv1.has_value());
    TEST_ASSERT_EQUAL(42, *recv1);

    auto recv2 = q.try_receive(0ms);
    TEST_ASSERT_TRUE(recv2.has_value());
    TEST_ASSERT_EQUAL(99, *recv2);
}

#endif // CONFIG_SPIRAM

// =============================================================================
// Deadline-based operation tests
// =============================================================================

TEST_CASE("queue send_until with a past tick_clock deadline returns at once", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;
    TEST_ASSERT_TRUE(q.try_send(1).has_value());

    const auto start = xTaskGetTickCount();
    auto past = chrono::tick_clock::now() - chrono::tick_clock::duration{5};
    auto op_result = q.try_send_until(2, past);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(op_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), op_result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

TEST_CASE("queue send_to_front_until with a past tick_clock deadline returns at once", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;
    TEST_ASSERT_TRUE(q.try_send(1).has_value());

    const auto start = xTaskGetTickCount();
    auto past = chrono::tick_clock::now() - chrono::tick_clock::duration{5};
    auto op_result = q.try_send_to_front_until(2, past);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(op_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), op_result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

TEST_CASE("queue receive_until with a past tick_clock deadline returns at once", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    const auto start = xTaskGetTickCount();
    auto past = chrono::tick_clock::now() - chrono::tick_clock::duration{5};
    auto op_result = q.try_receive_until(past);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(op_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), op_result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

TEST_CASE("queue peek_until with a past tick_clock deadline returns at once", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    const auto start = xTaskGetTickCount();
    auto past = chrono::tick_clock::now() - chrono::tick_clock::duration{5};
    auto op_result = q.try_peek_until(past);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(op_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), op_result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

TEST_CASE("try_send_until with future deadline succeeds", "[idfxx][queue]") {
    auto result = queue<int>::make(5);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    auto deadline = idfxx::chrono::tick_clock::now() + 100ms;
    auto send_result = q.try_send_until(42, deadline);
    TEST_ASSERT_TRUE(send_result.has_value());

    auto recv_result = q.try_receive(0ms);
    TEST_ASSERT_TRUE(recv_result.has_value());
    TEST_ASSERT_EQUAL(42, *recv_result);
}

TEST_CASE("try_receive_until with future deadline succeeds", "[idfxx][queue]") {
    auto result = queue<int>::make(5);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    TEST_ASSERT_TRUE(q.try_send(99, 0ms).has_value());

    auto deadline = idfxx::chrono::tick_clock::now() + 100ms;
    auto recv_result = q.try_receive_until(deadline);
    TEST_ASSERT_TRUE(recv_result.has_value());
    TEST_ASSERT_EQUAL(99, *recv_result);
}

TEST_CASE("try_receive_until with past deadline returns timeout", "[idfxx][queue]") {
    auto result = queue<int>::make(5);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    auto deadline = idfxx::chrono::tick_clock::now(); // already past
    auto recv_result = q.try_receive_until(deadline);
    TEST_ASSERT_FALSE(recv_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), recv_result.error().value());
}

TEST_CASE("try_send_until on full queue with past deadline returns timeout", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    TEST_ASSERT_TRUE(q.try_send(1, 0ms).has_value());

    auto deadline = idfxx::chrono::tick_clock::now(); // already past
    auto send_result = q.try_send_until(2, deadline);
    TEST_ASSERT_FALSE(send_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), send_result.error().value());
}

// =============================================================================
// Short timeout tests
// =============================================================================

TEST_CASE("queue try_receive with a short timeout waits until the timeout has passed", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    // Timeouts shorter than one tick, and between two ticks
    for (const auto timeout : {1ms, 5ms, 15ms}) {
        const auto start = std::chrono::steady_clock::now();
        auto op_result = q.try_receive(timeout);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        TEST_ASSERT_FALSE(op_result.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), op_result.error().value());
        TEST_ASSERT_TRUE(elapsed >= timeout);
    }
}

TEST_CASE("queue try_receive_until with a near steady_clock deadline waits until the deadline", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    const auto deadline = std::chrono::steady_clock::now() + 5ms;
    auto op_result = q.try_receive_until(deadline);
    TEST_ASSERT_FALSE(op_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), op_result.error().value());
    TEST_ASSERT_TRUE(std::chrono::steady_clock::now() >= deadline);
}

TEST_CASE("queue try_send with a short timeout on a full queue waits until the timeout has passed", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;
    TEST_ASSERT_TRUE(q.try_send(1).has_value());

    const auto start = std::chrono::steady_clock::now();
    auto op_result = q.try_send(2, 5ms);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_ASSERT_FALSE(op_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), op_result.error().value());
    TEST_ASSERT_TRUE(elapsed >= 5ms);
}

TEST_CASE("queue try_send_to_front with a short timeout on a full queue waits until the timeout has passed", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;
    TEST_ASSERT_TRUE(q.try_send(1).has_value());

    const auto start = std::chrono::steady_clock::now();
    auto op_result = q.try_send_to_front(2, 5ms);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_ASSERT_FALSE(op_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), op_result.error().value());
    TEST_ASSERT_TRUE(elapsed >= 5ms);
}

TEST_CASE("queue try_peek with a short timeout waits until the timeout has passed", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    const auto start = std::chrono::steady_clock::now();
    auto op_result = q.try_peek(5ms);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_ASSERT_FALSE(op_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), op_result.error().value());
    TEST_ASSERT_TRUE(elapsed >= 5ms);
}

TEST_CASE("queue try_receive with a zero timeout returns at once", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    const auto start = xTaskGetTickCount();
    auto op_result = q.try_receive(0ms);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(op_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), op_result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

TEST_CASE("queue try_receive_until with a passed steady_clock deadline returns at once", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    using std::chrono::steady_clock;
    for (const auto deadline : {steady_clock::now() - 100ms, steady_clock::time_point::min()}) {
        const auto start = xTaskGetTickCount();
        auto op_result = q.try_receive_until(deadline);
        const auto elapsed = xTaskGetTickCount() - start;
        TEST_ASSERT_FALSE(op_result.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), op_result.error().value());
        TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
    }
}

TEST_CASE("queue try_receive_until with tick_clock::time_point::min() returns at once", "[idfxx][queue]") {
    auto result = queue<int>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    const auto start = xTaskGetTickCount();
    auto op_result = q.try_receive_until(chrono::tick_clock::time_point::min());
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(op_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), op_result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

// =============================================================================
// Item types without a copy assignment
// =============================================================================

// A trivially copyable type with a const member. It has no copy assignment.
struct const_member_msg {
    const int id = 0;
};

static_assert(std::is_trivially_copyable_v<const_member_msg>);
static_assert(std::is_default_constructible_v<const_member_msg>);
static_assert(!std::is_copy_assignable_v<const_member_msg>);

TEST_CASE("queue of a type without copy assignment uses timeouts and deadlines", "[idfxx][queue]") {
    auto result = queue<const_member_msg>::make(4);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;
    const auto deadline = std::chrono::steady_clock::now() + 1s;

    // The queue holds 0, 1, 2, 3 after these sends
    TEST_ASSERT_TRUE(q.try_send(const_member_msg{2}, 10ms).has_value());
    TEST_ASSERT_TRUE(q.try_send_until(const_member_msg{3}, deadline).has_value());
    TEST_ASSERT_TRUE(q.try_send_to_front(const_member_msg{1}, 10ms).has_value());
    TEST_ASSERT_TRUE(q.try_send_to_front_until(const_member_msg{0}, deadline).has_value());

    auto peeked = q.try_peek(10ms);
    TEST_ASSERT_TRUE(peeked.has_value());
    TEST_ASSERT_EQUAL(0, peeked->id);
    auto peeked_until = q.try_peek_until(deadline);
    TEST_ASSERT_TRUE(peeked_until.has_value());
    TEST_ASSERT_EQUAL(0, peeked_until->id);

    for (int expected = 0; expected < 4; expected += 2) {
        auto received = q.try_receive(10ms);
        TEST_ASSERT_TRUE(received.has_value());
        TEST_ASSERT_EQUAL(expected, received->id);
        auto received_until = q.try_receive_until(deadline);
        TEST_ASSERT_TRUE(received_until.has_value());
        TEST_ASSERT_EQUAL(expected + 1, received_until->id);
    }

    // An empty queue times out
    const auto near = std::chrono::steady_clock::now() + 10ms;
    const auto timeouts = {q.try_receive(10ms), q.try_receive_until(near), q.try_peek(10ms), q.try_peek_until(near)};
    for (const auto& timed_out : timeouts) {
        TEST_ASSERT_FALSE(timed_out.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), timed_out.error().value());
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    q.send(const_member_msg{4}, 10ms);
    q.send_until(const_member_msg{5}, deadline);
    q.send_to_front(const_member_msg{6}, 10ms);
    q.send_to_front_until(const_member_msg{7}, deadline);
    TEST_ASSERT_EQUAL(7, q.peek(10ms).id);
    TEST_ASSERT_EQUAL(7, q.peek_until(deadline).id);
    TEST_ASSERT_EQUAL(7, q.receive(10ms).id);
    TEST_ASSERT_EQUAL(6, q.receive_until(deadline).id);
#endif
}

// =============================================================================
// ISR operation tests
// =============================================================================

namespace {

// Message types with internal linkage. The members of a queue of such a type also have internal
// linkage. Only the first test below uses local_sample, so the ISR methods of its queue are unused
// in this file.
struct local_sample {
    int value;
};

struct local_point {
    int x;
    int y;
};

} // namespace

// The test app builds with -Werror=unused-function. This test fails to build if the header gives a
// false "declared 'static' but never defined" warning for the ISR methods that it does not call.
TEST_CASE("queue of an internal-linkage type builds without its ISR methods", "[idfxx][queue]") {
    auto result = queue<local_sample>::make(1);
    TEST_ASSERT_TRUE(result.has_value());
    auto& q = *result;

    TEST_ASSERT_TRUE(q.try_send(local_sample{7}).has_value());
    auto recv_result = q.try_receive(0ms);
    TEST_ASSERT_TRUE(recv_result.has_value());
    TEST_ASSERT_EQUAL(7, recv_result->value);
}

// Member pointers to the ISR methods, for a type with internal linkage and for a type with
// external linkage. They are mutable and outside the anonymous namespace, so that the compiler
// cannot replace a call through them with a direct call. As a result, the compiler emits each ISR
// method out of line for both types. The test below fails to build if those copies are put in one
// section ("section type conflict").
namespace queue_isr_test {

auto local_send = &queue<local_point>::send_from_isr;
auto local_send_to_front = &queue<local_point>::send_to_front_from_isr;
auto local_overwrite = &queue<local_point>::overwrite_from_isr;
auto local_receive = &queue<local_point>::receive_from_isr;
auto local_peek = &queue<local_point>::peek_from_isr;
auto point_send = &queue<point>::send_from_isr;
auto point_send_to_front = &queue<point>::send_to_front_from_isr;
auto point_overwrite = &queue<point>::overwrite_from_isr;
auto point_receive = &queue<point>::receive_from_isr;
auto point_peek = &queue<point>::peek_from_isr;

} // namespace queue_isr_test

TEST_CASE("queue ISR methods work through member pointers", "[idfxx][queue]") {
    using namespace queue_isr_test;

    auto local_result = queue<local_point>::make(1);
    TEST_ASSERT_TRUE(local_result.has_value());
    auto& local_q = *local_result;
    auto point_result = queue<point>::make(2);
    TEST_ASSERT_TRUE(point_result.has_value());
    auto& point_q = *point_result;

    TEST_ASSERT_TRUE((local_q.*local_send)(local_point{1, 1}).success);
    TEST_ASSERT_FALSE((local_q.*local_send_to_front)(local_point{2, 2}).success);
    (local_q.*local_overwrite)(local_point{3, 3});
    auto local_peeked = (local_q.*local_peek)();
    TEST_ASSERT_TRUE(local_peeked.has_value());
    TEST_ASSERT_EQUAL(3, local_peeked->x);
    auto local_received = (local_q.*local_receive)();
    TEST_ASSERT_TRUE(local_received.item.has_value());
    TEST_ASSERT_EQUAL(3, local_received.item->x);
    TEST_ASSERT_FALSE((local_q.*local_receive)().item.has_value());

    TEST_ASSERT_TRUE((point_q.*point_send)(point{1, 1}).success);
    TEST_ASSERT_TRUE((point_q.*point_send_to_front)(point{2, 2}).success);
    auto point_peeked = (point_q.*point_peek)();
    TEST_ASSERT_TRUE(point_peeked.has_value());
    TEST_ASSERT_EQUAL(2, point_peeked->x);
    auto point_received = (point_q.*point_receive)();
    TEST_ASSERT_TRUE(point_received.item.has_value());
    TEST_ASSERT_EQUAL(2, point_received.item->x);
    point_received = (point_q.*point_receive)();
    TEST_ASSERT_TRUE(point_received.item.has_value());
    TEST_ASSERT_EQUAL(1, point_received.item->x);

    auto single_result = queue<point>::make(1);
    TEST_ASSERT_TRUE(single_result.has_value());
    auto& single_q = *single_result;
    (single_q.*point_overwrite)(point{4, 4});
    (single_q.*point_overwrite)(point{5, 5});
    TEST_ASSERT_EQUAL(1, single_q.size());
    auto single_received = (single_q.*point_receive)();
    TEST_ASSERT_TRUE(single_received.item.has_value());
    TEST_ASSERT_EQUAL(5, single_received.item->x);
}

// =============================================================================
// Exception-based API tests
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS

TEST_CASE("queue constructor succeeds", "[idfxx][queue]") {
    queue<int> q(5);
    TEST_ASSERT_NOT_NULL(q.idf_handle());
    TEST_ASSERT_EQUAL(0, q.size());
}

TEST_CASE("queue constructor throws on zero length", "[idfxx][queue]") {
    bool threw = false;
    try {
        queue<int> q(0);
        (void)q;
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);
}

TEST_CASE("queue send and receive via exception API", "[idfxx][queue]") {
    queue<int> q(5);

    q.send(42);
    q.send(99);

    TEST_ASSERT_EQUAL(42, q.receive(0ms));
    TEST_ASSERT_EQUAL(99, q.receive(0ms));
}

TEST_CASE("queue receive throws on empty with timeout", "[idfxx][queue]") {
    queue<int> q(5);

    bool threw = false;
    try {
        q.receive(0ms);
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);
}

TEST_CASE("queue send_to_front via exception API", "[idfxx][queue]") {
    queue<int> q(5);

    q.send(1);
    q.send(2);
    q.send_to_front(0);

    TEST_ASSERT_EQUAL(0, q.receive(0ms));
    TEST_ASSERT_EQUAL(1, q.receive(0ms));
    TEST_ASSERT_EQUAL(2, q.receive(0ms));
}

TEST_CASE("queue send with timeout via exception API", "[idfxx][queue]") {
    queue<int> q(2);
    q.send(1);
    q.send(2);

    // Queue is full - send with zero timeout should throw
    bool threw = false;
    try {
        q.send(3, 0ms);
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

TEST_CASE("moved-from queue returns invalid_state", "[idfxx][queue]") {
    auto result = queue<int>::make(5);
    TEST_ASSERT_TRUE(result.has_value());

    auto moved = std::move(*result);

    // moved-from object should return invalid_state
    auto send_result = result->try_send(42, 0ms);
    TEST_ASSERT_FALSE(send_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), send_result.error().value());

    auto recv_result = result->try_receive(0ms);
    TEST_ASSERT_FALSE(recv_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), recv_result.error().value());

    // Simple accessors return defaults
    TEST_ASSERT_EQUAL(0, result->size());
    TEST_ASSERT_EQUAL(0, result->available());
    TEST_ASSERT_TRUE(result->empty());
    TEST_ASSERT_FALSE(result->full());
    TEST_ASSERT_NULL(result->idf_handle());

    // Moved-to object should work normally
    TEST_ASSERT_NOT_NULL(moved.idf_handle());
    TEST_ASSERT_TRUE(moved.try_send(42, 0ms).has_value());
}

TEST_CASE("queue move assignment cleans up target", "[idfxx][queue]") {
    auto r1 = queue<int>::make(5);
    TEST_ASSERT_TRUE(r1.has_value());

    auto r2 = queue<int>::make(3);
    TEST_ASSERT_TRUE(r2.has_value());

    // Move assignment should clean up target and transfer source
    *r1 = std::move(*r2);

    TEST_ASSERT_NOT_NULL(r1->idf_handle());
    TEST_ASSERT_NULL(r2->idf_handle());
}

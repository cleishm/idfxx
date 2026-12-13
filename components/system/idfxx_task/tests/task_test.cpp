// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx task
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include <idfxx/task>
#include <unity.h>

#include <atomic>
#include <chrono>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <idfxx/chrono>
#include <idfxx/memory>
#include <idfxx/sched>
#include <stdexcept>
#include <system_error>
#include <type_traits>

using namespace idfxx;
using namespace std::chrono_literals;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// task is not default constructible
static_assert(!std::is_default_constructible_v<task>);

// task is not copyable
static_assert(!std::is_copy_constructible_v<task>);
static_assert(!std::is_copy_assignable_v<task>);

// task is move-only
static_assert(std::is_move_constructible_v<task>);
static_assert(std::is_move_assignable_v<task>);

// task::self is not default constructible
static_assert(!std::is_default_constructible_v<task::self>);

// task::self is not copyable
static_assert(!std::is_copy_constructible_v<task::self>);
static_assert(!std::is_copy_assignable_v<task::self>);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

TEST_CASE("task::make with functional callback succeeds", "[idfxx][task]") {
    std::atomic<bool> running{false};
    auto t = task::make(task::config{.name = "test_task"}, [&running](task::self& self) {
        running.store(true);
        // Keep running so we can check state
        while (running.load()) {
            idfxx::delay(10ms);
        }
    });
    TEST_ASSERT_TRUE(t.has_value());

    TEST_ASSERT_NOT_NULL(t->idf_handle());
    TEST_ASSERT_EQUAL_STRING("test_task", t->name().c_str());

    // Wait for task to start
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(running.load());

    // Signal task to stop
    running.store(false);
    idfxx::delay(50ms);
}

TEST_CASE("task::config default values", "[idfxx][task]") {
    task::config cfg{};
    auto s = std::string{cfg.name};
    TEST_ASSERT_EQUAL_STRING("task", s.c_str());
    TEST_ASSERT_EQUAL(4096, cfg.stack_size);
    TEST_ASSERT_EQUAL(5, cfg.priority.value());
    TEST_ASSERT_FALSE(cfg.core_affinity.has_value());
    TEST_ASSERT_TRUE(cfg.stack_mem == memory::capabilities::dram);
}

TEST_CASE("task name is stored correctly", "[idfxx][task]") {
    auto t = task::make(
        task::config{.name = "my_custom_task"}, [](task::self& self) { idfxx::delay(100ms); }
    );
    TEST_ASSERT_TRUE(t.has_value());

    TEST_ASSERT_EQUAL_STRING("my_custom_task", t->name().c_str());
}

TEST_CASE("task priority can be retrieved", "[idfxx][task]") {
    auto t = task::make(
        task::config{.name = "priority_test", .priority = 7}, [](task::self& self) { idfxx::delay(100ms); }
    );
    TEST_ASSERT_TRUE(t.has_value());

    TEST_ASSERT_EQUAL(7, t->priority().value());
}

TEST_CASE("task stack_high_water_mark returns sensible value", "[idfxx][task]") {
    constexpr size_t stack_size = 4096;
    auto t = task::make(
        task::config{.name = "hwm_test", .stack_size = stack_size}, [](task::self& self) { idfxx::delay(10s); }
    );
    TEST_ASSERT_TRUE(t.has_value());

    idfxx::delay(50ms);
    size_t hwm = t->stack_high_water_mark();
    TEST_ASSERT_GREATER_THAN(0, hwm);
    TEST_ASSERT_LESS_THAN(stack_size, hwm);
}

TEST_CASE("task priority can be changed", "[idfxx][task]") {
    auto t = task::make(
        task::config{.name = "set_priority_test", .priority = 5}, [](task::self& self) { idfxx::delay(100ms); }
    );
    TEST_ASSERT_TRUE(t.has_value());

    TEST_ASSERT_EQUAL(5, t->priority().value());

    auto set_result = t->try_set_priority(10);
    TEST_ASSERT_TRUE(set_result.has_value());
    TEST_ASSERT_EQUAL(10, t->priority().value());
}

TEST_CASE("task try_set_priority rejects out-of-range priority", "[idfxx][task]") {
    task::config cfg{.name = "set_prio_bad", .priority = 5};
    auto t = task::make(cfg, [](task::self&) { idfxx::delay(100ms); });
    TEST_ASSERT_TRUE(t.has_value());

    auto r = t->try_set_priority(configMAX_PRIORITIES);
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), r.error().value());
    TEST_ASSERT_EQUAL_INT32(5, t->priority().value());

    TEST_ASSERT_TRUE(t->try_set_priority(configMAX_PRIORITIES - 1).has_value());
    TEST_ASSERT_EQUAL_INT32(configMAX_PRIORITIES - 1, t->priority().value());
}

TEST_CASE("task try_set_priority checks the priority before the task state", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "set_prio_done"}, [](task::self&) {});
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_detach().has_value());

    auto r = t->try_set_priority(configMAX_PRIORITIES);
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), r.error().value());
}

// =============================================================================
// Config validation tests
// =============================================================================

TEST_CASE("task::make rejects priority of configMAX_PRIORITIES", "[idfxx][task][config]") {
    std::atomic<bool> ran{false};
    auto t = task::make(
        task::config{.name = "bad_prio", .priority = configMAX_PRIORITIES},
        [&ran](task::self&) { ran.store(true); }
    );
    TEST_ASSERT_FALSE(t.has_value());
    TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), t.error().value());

    idfxx::delay(20ms);
    TEST_ASSERT_FALSE(ran.load());
}

TEST_CASE("task::make accepts priority of configMAX_PRIORITIES - 1", "[idfxx][task][config]") {
    std::atomic<unsigned int> prio{0};
    auto t = task::make(
        task::config{.name = "max_prio", .priority = configMAX_PRIORITIES - 1},
        [&prio](task::self& self) { prio.store(self.priority().value()); }
    );
    TEST_ASSERT_TRUE(t.has_value());

    TEST_ASSERT_TRUE(t->try_join(1s).has_value());
    TEST_ASSERT_EQUAL_INT32(configMAX_PRIORITIES - 1, prio.load());
}

TEST_CASE("task::make rejects stack below configMINIMAL_STACK_SIZE", "[idfxx][task][config]") {
    task::config cfg{.name = "small_stack", .stack_size = configMINIMAL_STACK_SIZE - 1};
    auto t = task::make(cfg, [](task::self&) {});
    TEST_ASSERT_FALSE(t.has_value());
    TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), t.error().value());
}

TEST_CASE("task::make accepts stack of configMINIMAL_STACK_SIZE", "[idfxx][task][config]") {
    // The body stays empty so the minimal stack cannot overflow.
    task::config cfg{.name = "min_stack", .stack_size = configMINIMAL_STACK_SIZE};
    auto t = task::make(cfg, [](task::self&) {});
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_join(1s).has_value());
}

TEST_CASE("task::make rejects a core FreeRTOS does not run on", "[idfxx][task][config]") {
    // One past the last core that FreeRTOS schedules on (core_1 when CONFIG_FREERTOS_UNICORE is
    // set)
    auto missing = static_cast<core_id>(configNUMBER_OF_CORES);
    auto t = task::make({.name = "bad_core", .core_affinity = missing}, [](task::self&) {});
    TEST_ASSERT_FALSE(t.has_value());
    TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), t.error().value());
}

TEST_CASE("task::make accepts the last core FreeRTOS runs on", "[idfxx][task][config]") {
    auto last = static_cast<core_id>(configNUMBER_OF_CORES - 1);
    auto t = task::make({.name = "last_core", .core_affinity = last}, [](task::self&) {});
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_join(1s).has_value());
}

TEST_CASE("task::make success runs the function and joins", "[idfxx][task][config]") {
    std::atomic<bool> ran{false};
    auto t = task::make({.name = "make_join"}, [&ran](task::self&) { ran.store(true); });
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->joinable());

    TEST_ASSERT_TRUE(t->try_join(1s).has_value());
    TEST_ASSERT_TRUE(ran.load());
    TEST_ASSERT_FALSE(t->joinable());
}

TEST_CASE("task::try_spawn rejects an invalid config", "[idfxx][task][config]") {
    static std::atomic<bool> ran{false};
    ran.store(false);

    task::config bad{.name = "spawn_bad", .priority = configMAX_PRIORITIES};
    auto r = task::try_spawn(bad, [](task::self&) { ran.store(true); });
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), r.error().value());

    task::config small{.name = "spawn_small", .stack_size = configMINIMAL_STACK_SIZE - 1};
    auto r2 = task::try_spawn(small, [](task::self&) { ran.store(true); });
    TEST_ASSERT_FALSE(r2.has_value());
    TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), r2.error().value());

    idfxx::delay(20ms);
    TEST_ASSERT_FALSE(ran.load());
}

TEST_CASE("task suspend and resume", "[idfxx][task][hw]") {
    std::atomic<int> counter{0};
    std::atomic<bool> running{true};

    auto t = task::make({.name = "suspend_test"}, [&counter, &running](task::self& self) {
        while (running.load()) {
            counter.fetch_add(1);
            idfxx::delay(10ms);
        }
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Let task run
    idfxx::delay(50ms);
    TEST_ASSERT_GREATER_THAN(0, counter.load());

    // Suspend
    auto suspend_result = t->try_suspend();
    TEST_ASSERT_TRUE(suspend_result.has_value());

    // Allow suspend to take effect, then verify counter doesn't increase
    idfxx::delay(50ms);
    int count_after_suspend = counter.load();
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(count_after_suspend, counter.load());

    // Resume
    auto resume_result = t->try_resume();
    TEST_ASSERT_TRUE(resume_result.has_value());

    // Wait and check counter increases again
    idfxx::delay(50ms);
    int count_after_resume = counter.load();
    TEST_ASSERT_GREATER_THAN(count_after_suspend, count_after_resume);

    // Cleanup
    running.store(false);
    idfxx::delay(50ms);
}

TEST_CASE("task is_completed returns true after function returns", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "complete_test"}, [](task::self& self) {
        // Do some brief work and return
        idfxx::delay(10ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Initially should not be completed
    TEST_ASSERT_FALSE(t->is_completed());

    // Wait for task to complete
    idfxx::delay(100ms);

    // Now should be completed
    TEST_ASSERT_TRUE(t->is_completed());
}

TEST_CASE("task joinable returns correct state", "[idfxx][task]") {
    auto t = task::make(
        task::config{.name = "joinable_test"}, [](task::self& self) { idfxx::delay(100ms); }
    );
    TEST_ASSERT_TRUE(t.has_value());

    // Should be joinable
    TEST_ASSERT_TRUE(t->joinable());
}

TEST_CASE("task::try_spawn creates fire-and-forget task", "[idfxx][task]") {
    static std::atomic<bool> executed{false};
    executed.store(false);

    auto r = task::try_spawn({.name = "spawn_test"}, [](task::self&) {
        executed.store(true);
        // Task cleans up automatically after returning
    });
    TEST_ASSERT_TRUE(r.has_value());

    // Wait for task to execute and complete
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(executed.load());
}

TEST_CASE("task detach releases ownership", "[idfxx][task]") {
    static std::atomic<bool> completed{false};
    completed.store(false);

    auto t = task::make(task::config{.name = "detach_test"}, [](task::self& self) {
        idfxx::delay(50ms);
        completed.store(true);
    });
    TEST_ASSERT_TRUE(t.has_value());

    TEST_ASSERT_TRUE(t->joinable());

    // Detach
    auto detach_result = t->try_detach();
    TEST_ASSERT_TRUE(detach_result.has_value());

    // Should no longer be joinable
    TEST_ASSERT_FALSE(t->joinable());
    TEST_ASSERT_NULL(t->idf_handle());

    // Wait for task to complete (it cleans up automatically)
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(completed.load());
}

TEST_CASE("task is_completed returns false after detach", "[idfxx][task]") {
    auto t = task::make(
        task::config{.name = "complete_detach"}, [](task::self& self) { idfxx::delay(100ms); }
    );
    TEST_ASSERT_TRUE(t.has_value());

    // Detach the task
    auto detach_result = t->try_detach();
    TEST_ASSERT_TRUE(detach_result.has_value());

    // is_completed should return false (not crash) after detach
    TEST_ASSERT_FALSE(t->is_completed());
}

TEST_CASE("task detach after completion succeeds and clears state", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "detach_after"}, [](task::self&) {
        // Return immediately
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to complete
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(t->is_completed());

    // Detach after completion should succeed
    auto detach_result = t->try_detach();
    TEST_ASSERT_TRUE(detach_result.has_value());
    TEST_ASSERT_FALSE(t->joinable());

    // is_completed should return false after detach (handle is nullptr)
    TEST_ASSERT_FALSE(t->is_completed());
}

TEST_CASE("task detach on already detached task fails", "[idfxx][task]") {
    auto t = task::make(
        task::config{.name = "double_detach"}, [](task::self& self) { idfxx::delay(100ms); }
    );
    TEST_ASSERT_TRUE(t.has_value());

    // First detach should succeed
    auto detach_result = t->try_detach();
    TEST_ASSERT_TRUE(detach_result.has_value());

    // Second detach should fail
    auto second_detach = t->try_detach();
    TEST_ASSERT_FALSE(second_detach.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), second_detach.error().value());
}

TEST_CASE("task operations fail after detach", "[idfxx][task]") {
    auto t = task::make(
        task::config{.name = "ops_after_detach"}, [](task::self& self) { idfxx::delay(100ms); }
    );
    TEST_ASSERT_TRUE(t.has_value());

    // Detach
    auto detach_result = t->try_detach();
    TEST_ASSERT_TRUE(detach_result.has_value());

    // Operations should fail
    TEST_ASSERT_FALSE(t->try_suspend().has_value());
    TEST_ASSERT_FALSE(t->try_resume().has_value());
    TEST_ASSERT_FALSE(t->try_set_priority(5).has_value());
}

TEST_CASE("task operations fail after completion", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "ops_after_complete"}, [](task::self& self) {
        // Return immediately
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to complete
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(t->is_completed());

    // Operations should fail with invalid_state
    auto suspend_result = t->try_suspend();
    TEST_ASSERT_FALSE(suspend_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), suspend_result.error().value());

    auto resume_result = t->try_resume();
    TEST_ASSERT_FALSE(resume_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), resume_result.error().value());

    auto priority_result = t->try_set_priority(5);
    TEST_ASSERT_FALSE(priority_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), priority_result.error().value());

    // priority() should return 0
    TEST_ASSERT_EQUAL(0, t->priority().value());

    // resume_from_isr should return false
    TEST_ASSERT_FALSE(t->resume_from_isr());
}

TEST_CASE("task detach succeeds after completion", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "detach_complete"}, [](task::self& self) {
        // Return immediately
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to complete
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(t->is_completed());

    // Detach should succeed even after completion
    auto detach_result = t->try_detach();
    TEST_ASSERT_TRUE(detach_result.has_value());
    TEST_ASSERT_FALSE(t->joinable());
}

// =============================================================================
// Join tests
// =============================================================================

TEST_CASE("try_join on completed task succeeds immediately", "[idfxx][task][join]") {
    auto t = task::make(task::config{.name = "join_completed"}, [](task::self&) {
        idfxx::delay(10ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to complete
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(t->is_completed());

    // Join on already-completed task should succeed immediately
    auto join_result = t->try_join();
    TEST_ASSERT_TRUE(join_result.has_value());
    TEST_ASSERT_FALSE(t->joinable());
}

TEST_CASE("try_join blocks until completion", "[idfxx][task][join]") {
    std::atomic<bool> completed{false};

    auto t = task::make(task::config{.name = "join_block"}, [&completed](task::self&) {
        idfxx::delay(100ms);
        completed.store(true);
    });
    TEST_ASSERT_TRUE(t.has_value());

    TEST_ASSERT_FALSE(completed.load());

    // Join should block until task completes
    auto join_result = t->try_join();
    TEST_ASSERT_TRUE(join_result.has_value());
    TEST_ASSERT_TRUE(completed.load());
    TEST_ASSERT_FALSE(t->joinable());
}

TEST_CASE("try_join with timeout succeeds", "[idfxx][task][join]") {
    auto t = task::make(task::config{.name = "join_timeout_ok"}, [](task::self&) {
        idfxx::delay(50ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Join with generous timeout should succeed
    auto join_result = t->try_join(500ms);
    TEST_ASSERT_TRUE(join_result.has_value());
    TEST_ASSERT_FALSE(t->joinable());
}

TEST_CASE("try_join with timeout expires", "[idfxx][task][join]") {
    auto t = task::make(task::config{.name = "join_timeout_fail"}, [](task::self&) {
        idfxx::delay(5000ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Join with short timeout should fail
    auto join_result = t->try_join(50ms);
    TEST_ASSERT_FALSE(join_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), join_result.error().value());

    // Task should remain joinable after timeout
    TEST_ASSERT_TRUE(t->joinable());

    // Detach to avoid blocking in destructor
    auto detach_result = t->try_detach();
    TEST_ASSERT_TRUE(detach_result.has_value());
}

TEST_CASE("try_join on detached task fails", "[idfxx][task][join]") {
    auto t = task::make(task::config{.name = "join_detached"}, [](task::self&) {
        idfxx::delay(100ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Detach first
    auto detach_result = t->try_detach();
    TEST_ASSERT_TRUE(detach_result.has_value());

    // Join should fail
    auto join_result = t->try_join();
    TEST_ASSERT_FALSE(join_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), join_result.error().value());
}

TEST_CASE("double try_join fails", "[idfxx][task][join]") {
    auto t = task::make(task::config{.name = "double_join"}, [](task::self&) {
        idfxx::delay(10ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // First join should succeed
    auto join_result = t->try_join();
    TEST_ASSERT_TRUE(join_result.has_value());
    TEST_ASSERT_FALSE(t->joinable());

    // Second join should fail
    auto second_join = t->try_join();
    TEST_ASSERT_FALSE(second_join.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), second_join.error().value());
}

TEST_CASE("destructor auto-joins task", "[idfxx][task][join]") {
    std::atomic<bool> completed{false};

    {
        auto t = task::make(task::config{.name = "dtor_join"}, [&completed](task::self&) {
            idfxx::delay(100ms);
            completed.store(true);
        });
        TEST_ASSERT_TRUE(t.has_value());

        // Destructor should block until task completes
    }

    // After block exits (destructor joined), task should have completed
    TEST_ASSERT_TRUE(completed.load());
}

TEST_CASE("try_join timeout then detach", "[idfxx][task][join]") {
    auto t = task::make(task::config{.name = "join_then_detach"}, [](task::self&) {
        idfxx::delay(5000ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Join with short timeout should fail
    auto join_result = t->try_join(10ms);
    TEST_ASSERT_FALSE(join_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), join_result.error().value());

    // Detach should succeed
    auto detach_result = t->try_detach();
    TEST_ASSERT_TRUE(detach_result.has_value());
    TEST_ASSERT_FALSE(t->joinable());
}

// =============================================================================
// Stop signaling tests
// =============================================================================

TEST_CASE("stop_requested initially false", "[idfxx][task][stop]") {
    std::atomic<bool> self_stop{true};

    auto t = task::make(task::config{.name = "stop_init"}, [&self_stop](task::self& self) {
        self_stop.store(self.stop_requested());
        idfxx::delay(100ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    idfxx::delay(50ms);
    TEST_ASSERT_FALSE(t->stop_requested());
    TEST_ASSERT_FALSE(self_stop.load());
}

TEST_CASE("request_stop sets flag and returns true", "[idfxx][task][stop]") {
    auto t = task::make(task::config{.name = "stop_set"}, [](task::self&) { idfxx::delay(500ms); });
    TEST_ASSERT_TRUE(t.has_value());

    TEST_ASSERT_FALSE(t->stop_requested());

    bool was_new = t->request_stop();
    TEST_ASSERT_TRUE(was_new);
    TEST_ASSERT_TRUE(t->stop_requested());
}

TEST_CASE("request_stop is idempotent", "[idfxx][task][stop]") {
    auto t = task::make(
        task::config{.name = "stop_idem"}, [](task::self&) { idfxx::delay(500ms); }
    );
    TEST_ASSERT_TRUE(t.has_value());

    bool first = t->request_stop();
    TEST_ASSERT_TRUE(first);

    bool second = t->request_stop();
    TEST_ASSERT_FALSE(second);

    TEST_ASSERT_TRUE(t->stop_requested());
}

TEST_CASE("request_stop on detached task returns false", "[idfxx][task][stop]") {
    auto t = task::make(
        task::config{.name = "stop_detach"}, [](task::self&) { idfxx::delay(100ms); }
    );
    TEST_ASSERT_TRUE(t.has_value());

    auto detach_result = t->try_detach();
    TEST_ASSERT_TRUE(detach_result.has_value());

    TEST_ASSERT_FALSE(t->request_stop());
    TEST_ASSERT_FALSE(t->stop_requested());
}

TEST_CASE("self::stop_requested reflects external request", "[idfxx][task][stop]") {
    std::atomic<bool> self_stop_before{true};
    std::atomic<bool> self_stop_after{false};

    auto t = task::make(task::config{.name = "stop_self"}, [&](task::self& self) {
        self_stop_before.store(self.stop_requested());
        // Wait for external request_stop (generous delay for QEMU timing imprecision)
        idfxx::delay(200ms);
        self_stop_after.store(self.stop_requested());
        idfxx::delay(200ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    idfxx::delay(50ms);
    TEST_ASSERT_FALSE(self_stop_before.load());

    t->request_stop();

    idfxx::delay(250ms);
    TEST_ASSERT_TRUE(self_stop_after.load());
}

TEST_CASE("task loop exits on stop_requested", "[idfxx][task][stop]") {
    std::atomic<int> iterations{0};

    auto t = task::make(task::config{.name = "stop_loop"}, [&iterations](task::self& self) {
        while (!self.stop_requested()) {
            iterations.fetch_add(1);
            idfxx::delay(10ms);
        }
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Let it run a bit
    idfxx::delay(50ms);
    TEST_ASSERT_GREATER_THAN(0, iterations.load());

    // Request stop and join
    t->request_stop();
    auto join_result = t->try_join(500ms);
    TEST_ASSERT_TRUE(join_result.has_value());
}

TEST_CASE("destructor requests stop before joining", "[idfxx][task][stop]") {
    std::atomic<bool> exited{false};

    {
        auto t = task::make(task::config{.name = "stop_dtor"}, [&exited](task::self& self) {
            while (!self.stop_requested()) {
                idfxx::delay(10ms);
            }
            exited.store(true);
        });
        TEST_ASSERT_TRUE(t.has_value());

        // Let the task start running
        idfxx::delay(50ms);
        TEST_ASSERT_FALSE(exited.load());

        // The destructor runs here. It should request_stop() then join
    }

    TEST_ASSERT_TRUE(exited.load());
}

// =============================================================================
// Static utility method tests
// =============================================================================

TEST_CASE("task::current_handle returns valid handle", "[idfxx][task]") {
    TaskHandle_t handle = task::current_handle();
    TEST_ASSERT_NOT_NULL(handle);
}

TEST_CASE("task::current_name returns non-empty", "[idfxx][task]") {
    std::string name{task::current_name()};
    TEST_ASSERT_FALSE(name.empty());
}

TEST_CASE("delay_until provides periodic timing", "[idfxx][task]") {
    auto next = idfxx::chrono::tick_clock::now() + 20ms;
    int iterations = 0;

    // Run for a few iterations
    while (iterations < 5) {
        idfxx::delay_until(next);
        next += 20ms;
        iterations++;
    }

    // If we get here without issues, delay_until is working
    TEST_ASSERT_EQUAL(5, iterations);
}

TEST_CASE("task destructor cleans up properly", "[idfxx][task]") {
    // This test mainly verifies no crashes/leaks occur
    {
        auto t = task::make(
            task::config{.name = "destructor_test"}, [](task::self& self) { idfxx::delay(100ms); }
        );
        TEST_ASSERT_TRUE(t.has_value());

        // Task goes out of scope and should be deleted
    }

    // Small delay to let cleanup complete
    idfxx::delay(50ms);

    // If we get here without crashing, cleanup worked
}

TEST_CASE("task with core affinity", "[idfxx][task]") {
    std::atomic<bool> executed{false};

    auto t = task::make(
        task::config{.name = "core_affinity_test", .core_affinity = core_id::core_0},
        [&executed](task::self& self) {
            executed.store(true);
            idfxx::delay(50ms);
        }
    );
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for execution
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(executed.load());
}

TEST_CASE("task with explicit internal stack memory", "[idfxx][task]") {
    std::atomic<bool> executed{false};

    auto t = task::make(
        task::config{.name = "internal_stack", .stack_mem = memory::capabilities::dram},
        [&executed](task::self&) {
            executed.store(true);
            idfxx::delay(50ms);
        }
    );
    TEST_ASSERT_TRUE(t.has_value());

    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(executed.load());
}

#if CONFIG_SPIRAM

// The esp32s3 test app enables PSRAM, but the module may have no PSRAM fitted
// (and QEMU emulates none). Boot then continues without it. PSRAM-backed
// tests are skipped in that case, because allocation failure aborts.
static bool psram_available() {
    return heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
}

TEST_CASE("task with spiram stack memory", "[idfxx][task]") {
    if (!psram_available()) {
        TEST_IGNORE_MESSAGE("no PSRAM available");
    }

    std::atomic<bool> executed{false};

    auto t = task::make(
        task::config{.name = "spiram_stack", .stack_size = 8192, .stack_mem = memory::capabilities::spiram},
        [&executed](task::self&) {
            executed.store(true);
            idfxx::delay(50ms);
        }
    );
    TEST_ASSERT_TRUE(t.has_value());

    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(executed.load());
}
#endif

// =============================================================================
// task::self tests
// =============================================================================

TEST_CASE("task::self suspend and resume from another task", "[idfxx][task][self]") {
    std::atomic<bool> suspended{false};
    std::atomic<bool> resumed{false};

    auto t = task::make({.name = "self_suspend"}, [&suspended, &resumed](task::self& self) {
        suspended.store(true);
        self.suspend();
        // After resume, we get here
        resumed.store(true);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to suspend itself
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(suspended.load());
    TEST_ASSERT_FALSE(resumed.load());

    // Resume the task
    auto resume_result = t->try_resume();
    TEST_ASSERT_TRUE(resume_result.has_value());

    // Wait for task to continue
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(resumed.load());
}

TEST_CASE("task::self priority round-trip", "[idfxx][task][self]") {
    std::atomic<unsigned int> initial_prio{0};
    std::atomic<unsigned int> changed_prio{0};
    std::atomic<bool> set_ok{false};

    auto t = task::make(task::config{.name = "self_prio", .priority = 7}, [&](task::self& self) {
        initial_prio.store(self.priority().value());
        set_ok.store(self.try_set_priority(12).has_value());
        changed_prio.store(self.priority().value());
        idfxx::delay(100ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to complete its priority operations
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(7, initial_prio.load());
    TEST_ASSERT_TRUE(set_ok.load());
    TEST_ASSERT_EQUAL(12, changed_prio.load());
}

TEST_CASE("task::self try_set_priority rejects out-of-range priority", "[idfxx][task][self]") {
    std::atomic<bool> done{false};
    std::atomic<int> err{0};
    std::atomic<unsigned int> prio_after{0};

    auto t = task::make({.name = "self_prio_bad", .priority = 7}, [&](task::self& self) {
        auto r = self.try_set_priority(configMAX_PRIORITIES);
        err.store(r.has_value() ? 0 : r.error().value());
        prio_after.store(self.priority().value());
        done.store(true);
    });
    TEST_ASSERT_TRUE(t.has_value());

    TEST_ASSERT_TRUE(t->try_join(1s).has_value());
    TEST_ASSERT_TRUE(done.load());
    TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), err.load());
    TEST_ASSERT_EQUAL_INT32(7, prio_after.load());
}

TEST_CASE("task::self stack_high_water_mark returns sensible value", "[idfxx][task][self]") {
    std::atomic<size_t> hwm{0};

    auto t = task::make(task::config{.name = "self_hwm"}, [&hwm](task::self& self) {
        hwm.store(self.stack_high_water_mark());
        idfxx::delay(100ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    idfxx::delay(50ms);
    TEST_ASSERT_GREATER_THAN(0, hwm.load());
}

TEST_CASE("task::self name matches configured name", "[idfxx][task][self]") {
    static std::string observed_name;

    auto t = task::make(task::config{.name = "self_name_test"}, [](task::self& self) {
        observed_name = self.name();
        idfxx::delay(100ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to read its name
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL_STRING("self_name_test", observed_name.c_str());
}

TEST_CASE("task::self delay works", "[idfxx][task][self]") {
    std::atomic<bool> completed{false};

    auto t = task::make(task::config{.name = "self_delay"}, [&completed](task::self& self) {
        idfxx::delay(50ms);
        completed.store(true);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to complete
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(completed.load());
}

TEST_CASE("task::self idf_handle is non-null", "[idfxx][task][self]") {
    static TaskHandle_t observed_handle = nullptr;

    auto t = task::make(task::config{.name = "self_handle"}, [](task::self& self) {
        observed_handle = self.idf_handle();
        idfxx::delay(100ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to read its handle
    idfxx::delay(50ms);
    TEST_ASSERT_NOT_NULL(observed_handle);

    // The handle from self should match the task object's handle
    TEST_ASSERT_EQUAL_PTR(t->idf_handle(), observed_handle);
}

TEST_CASE("yield does not crash", "[idfxx][task][self]") {
    std::atomic<bool> completed{false};

    auto t = task::make(task::config{.name = "self_yield"}, [&completed](task::self&) {
        yield();
        yield();
        yield();
        completed.store(true);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to complete
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(completed.load());
}

TEST_CASE("task::self delay_until provides periodic timing", "[idfxx][task][self]") {
    std::atomic<int> iterations{0};

    auto t = task::make(task::config{.name = "self_delay_until"}, [&iterations](task::self&) {
        auto next = idfxx::chrono::tick_clock::now() + 20ms;
        for (int i = 0; i < 5; ++i) {
            idfxx::delay_until(next);
            next += 20ms;
            iterations.fetch_add(1);
        }
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to complete all iterations
    idfxx::delay(200ms);
    TEST_ASSERT_EQUAL(5, iterations.load());
}

TEST_CASE("task::self is_detached returns false for owned task", "[idfxx][task][self]") {
    std::atomic<bool> detached{false};
    std::atomic<bool> checked{false};

    auto t = task::make({.name = "self_not_detached"}, [&detached, &checked](task::self& self) {
        detached.store(self.is_detached());
        checked.store(true);
        idfxx::delay(100ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to check
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(checked.load());
    TEST_ASSERT_FALSE(detached.load());
}

TEST_CASE("task::self is_detached returns true after detach", "[idfxx][task][self]") {
    std::atomic<bool> detached_before{true};
    std::atomic<bool> detached_after{false};

    auto t = task::make(
        task::config{.name = "self_detached"},
        [&detached_before, &detached_after](task::self& self) {
            detached_before.store(self.is_detached());
            // Wait for detach to happen (generous delay for QEMU timing imprecision)
            idfxx::delay(300ms);
            detached_after.store(self.is_detached());
        }
    );
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to check initial state
    idfxx::delay(50ms);
    TEST_ASSERT_FALSE(detached_before.load());

    // Detach the task
    auto detach_result = t->try_detach();
    TEST_ASSERT_TRUE(detach_result.has_value());

    // Wait for task to check again after detach
    idfxx::delay(350ms);
    TEST_ASSERT_TRUE(detached_after.load());
}

TEST_CASE("task::self is_detached returns true for spawned task", "[idfxx][task][self]") {
    static std::atomic<bool> detached{false};
    static std::atomic<bool> checked{false};
    detached.store(false);
    checked.store(false);

    auto r = task::try_spawn({.name = "self_spawn_detach"}, [](task::self& self) {
        detached.store(self.is_detached());
        checked.store(true);
    });
    TEST_ASSERT_TRUE(r.has_value());

    // Wait for task to execute
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(checked.load());
    TEST_ASSERT_TRUE(detached.load());
}

// =============================================================================
// Notification tests (wait/notify)
// =============================================================================

TEST_CASE("wait/notify wakes a waiting task", "[idfxx][task][notify]") {
    std::atomic<bool> waiting{false};
    std::atomic<bool> woke{false};

    auto t = task::make(task::config{.name = "wait_notify"}, [&waiting, &woke](task::self& self) {
        waiting.store(true);
        self.wait();
        woke.store(true);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to enter wait()
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(waiting.load());
    TEST_ASSERT_FALSE(woke.load());

    // Notify the task
    auto notify_result = t->try_notify();
    TEST_ASSERT_TRUE(notify_result.has_value());

    // Wait for task to wake
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(woke.load());
}

TEST_CASE("take returns accumulated notification count", "[idfxx][task][notify]") {
    std::atomic<bool> ready{false};
    std::atomic<uint32_t> count{0};

    auto t = task::make(task::config{.name = "take_count"}, [&ready, &count](task::self& self) {
        ready.store(true);
        count.store(self.take());
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to signal ready
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(ready.load());

    // Send multiple notifications before the task takes them
    t->try_notify();
    t->try_notify();
    t->try_notify();

    // Wait for task to take and complete
    idfxx::delay(50ms);
    TEST_ASSERT_GREATER_OR_EQUAL(1, count.load());
}

TEST_CASE("wait_for returns false on timeout", "[idfxx][task][notify]") {
    std::atomic<bool> timed_out{false};

    auto t = task::make(task::config{.name = "wait_for_to"}, [&timed_out](task::self& self) {
        bool got = self.wait_for(50ms);
        timed_out.store(!got);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Don't send any notification. Let it time out
    idfxx::delay(200ms);
    TEST_ASSERT_TRUE(timed_out.load());
}

TEST_CASE("wait_for returns true on notification", "[idfxx][task][notify]") {
    std::atomic<bool> ready{false};
    std::atomic<bool> got_notification{false};

    auto t = task::make({.name = "wait_for_ok"}, [&ready, &got_notification](task::self& self) {
        ready.store(true);
        bool got = self.wait_for(500ms);
        got_notification.store(got);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to start waiting
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(ready.load());

    // Send notification
    t->try_notify();

    // Wait for task to process
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(got_notification.load());
}

TEST_CASE("take_for returns 0 on timeout", "[idfxx][task][notify]") {
    std::atomic<uint32_t> count{99};

    auto t = task::make(task::config{.name = "take_for_to"}, [&count](task::self& self) {
        count.store(self.take_for(50ms));
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Don't send any notification. Let it time out
    idfxx::delay(200ms);
    TEST_ASSERT_EQUAL(0, count.load());
}

TEST_CASE("take_for returns count on notification", "[idfxx][task][notify]") {
    std::atomic<bool> ready{false};
    std::atomic<uint32_t> count{0};

    auto t = task::make(task::config{.name = "take_for_ok"}, [&ready, &count](task::self& self) {
        ready.store(true);
        count.store(self.take_for(500ms));
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to start waiting
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(ready.load());

    // Send multiple notifications
    t->try_notify();
    t->try_notify();

    // Wait for task to process
    idfxx::delay(50ms);
    TEST_ASSERT_GREATER_OR_EQUAL(1, count.load());
}

TEST_CASE("wait_until with a past tick_clock deadline returns at once", "[idfxx][task][notify]") {
    std::atomic<bool> got{true};
    std::atomic<TickType_t> elapsed{999};

    auto t = task::make(task::config{.name = "wait_until_tick"}, [&](task::self& self) {
        const auto start = xTaskGetTickCount();
        auto past = idfxx::chrono::tick_clock::now() - idfxx::chrono::tick_clock::duration{5};
        got.store(self.wait_until(past));
        elapsed.store(xTaskGetTickCount() - start);
    });
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_join().has_value());

    TEST_ASSERT_FALSE(got.load());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed.load());
}

TEST_CASE("wait_until with a past steady_clock deadline returns at once", "[idfxx][task][notify]") {
    std::atomic<bool> got{true};
    std::atomic<TickType_t> elapsed{999};

    auto t = task::make(task::config{.name = "wait_until_steady"}, [&](task::self& self) {
        const auto start = xTaskGetTickCount();
        got.store(self.wait_until(std::chrono::steady_clock::now() - 100ms));
        elapsed.store(xTaskGetTickCount() - start);
    });
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_join().has_value());

    TEST_ASSERT_FALSE(got.load());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed.load());
}

TEST_CASE("take_until with a past tick_clock deadline returns at once", "[idfxx][task][notify]") {
    std::atomic<uint32_t> count{99};
    std::atomic<TickType_t> elapsed{999};

    auto t = task::make(task::config{.name = "take_until_tick"}, [&](task::self& self) {
        const auto start = xTaskGetTickCount();
        auto past = idfxx::chrono::tick_clock::now() - idfxx::chrono::tick_clock::duration{5};
        count.store(self.take_until(past));
        elapsed.store(xTaskGetTickCount() - start);
    });
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_join().has_value());

    TEST_ASSERT_EQUAL(0, count.load());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed.load());
}

TEST_CASE("take_until with a past steady_clock deadline returns at once", "[idfxx][task][notify]") {
    std::atomic<uint32_t> count{99};
    std::atomic<TickType_t> elapsed{999};

    auto t = task::make(task::config{.name = "take_until_steady"}, [&](task::self& self) {
        const auto start = xTaskGetTickCount();
        count.store(self.take_until(std::chrono::steady_clock::now() - 100ms));
        elapsed.store(xTaskGetTickCount() - start);
    });
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_join().has_value());

    TEST_ASSERT_EQUAL(0, count.load());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed.load());
}

TEST_CASE("wait_for with a short timeout waits until the timeout has passed", "[idfxx][task][notify]") {
    std::atomic<bool> got{true};
    std::atomic<bool> long_enough{false};
    std::atomic<bool> short_enough{false};

    auto t = task::make(task::config{.name = "wait_for_short"}, [&](task::self& self) {
        bool any = false;
        bool all_long = true;
        bool all_short = true;
        // Timeouts shorter than one tick, and between two ticks
        for (const auto timeout : {1ms, 5ms, 15ms}) {
            const auto start = std::chrono::steady_clock::now();
            any = any || self.wait_for(timeout);
            const auto elapsed = std::chrono::steady_clock::now() - start;
            all_long = all_long && elapsed >= timeout;
            all_short = all_short && elapsed <= timeout + idfxx::chrono::tick_clock::duration{2} + 50ms;
        }
        got.store(any);
        long_enough.store(all_long);
        short_enough.store(all_short);
    });
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_join().has_value());

    TEST_ASSERT_FALSE(got.load());
    TEST_ASSERT_TRUE(long_enough.load());
    TEST_ASSERT_TRUE(short_enough.load());
}

TEST_CASE("take_for with a short timeout waits until the timeout has passed", "[idfxx][task][notify]") {
    std::atomic<uint32_t> count{99};
    std::atomic<bool> long_enough{false};
    std::atomic<bool> short_enough{false};

    auto t = task::make(task::config{.name = "take_for_short"}, [&](task::self& self) {
        const auto start = std::chrono::steady_clock::now();
        count.store(self.take_for(5ms));
        const auto elapsed = std::chrono::steady_clock::now() - start;
        long_enough.store(elapsed >= 5ms);
        short_enough.store(elapsed <= 5ms + idfxx::chrono::tick_clock::duration{2} + 50ms);
    });
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_join().has_value());

    TEST_ASSERT_EQUAL(0, count.load());
    TEST_ASSERT_TRUE(long_enough.load());
    TEST_ASSERT_TRUE(short_enough.load());
}

TEST_CASE("wait_until with a near steady_clock deadline waits until the deadline", "[idfxx][task][notify]") {
    std::atomic<bool> got{true};
    std::atomic<bool> long_enough{false};

    auto t = task::make(task::config{.name = "wait_until_near"}, [&](task::self& self) {
        const auto deadline = std::chrono::steady_clock::now() + 5ms;
        got.store(self.wait_until(deadline));
        long_enough.store(std::chrono::steady_clock::now() >= deadline);
    });
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_join().has_value());

    TEST_ASSERT_FALSE(got.load());
    TEST_ASSERT_TRUE(long_enough.load());
}

TEST_CASE("take_until with a near steady_clock deadline waits until the deadline", "[idfxx][task][notify]") {
    std::atomic<uint32_t> count{99};
    std::atomic<bool> long_enough{false};

    auto t = task::make(task::config{.name = "take_until_near"}, [&](task::self& self) {
        const auto deadline = std::chrono::steady_clock::now() + 5ms;
        count.store(self.take_until(deadline));
        long_enough.store(std::chrono::steady_clock::now() >= deadline);
    });
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_join().has_value());

    TEST_ASSERT_EQUAL(0, count.load());
    TEST_ASSERT_TRUE(long_enough.load());
}

TEST_CASE("wait_for and take_for with a zero timeout return at once", "[idfxx][task][notify]") {
    std::atomic<bool> got{true};
    std::atomic<uint32_t> count{99};
    std::atomic<TickType_t> elapsed{999};

    auto t = task::make(task::config{.name = "wait_for_zero"}, [&](task::self& self) {
        const auto start = xTaskGetTickCount();
        got.store(self.wait_for(0ms));
        count.store(self.take_for(0ms));
        elapsed.store(xTaskGetTickCount() - start);
    });
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_join().has_value());

    TEST_ASSERT_FALSE(got.load());
    TEST_ASSERT_EQUAL(0, count.load());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed.load());
}

TEST_CASE("wait_until and take_until with steady_clock::time_point::min() return at once", "[idfxx][task][notify]") {
    std::atomic<bool> got{true};
    std::atomic<uint32_t> count{99};
    std::atomic<TickType_t> elapsed{999};

    auto t = task::make(task::config{.name = "wait_until_min"}, [&](task::self& self) {
        const auto start = xTaskGetTickCount();
        got.store(self.wait_until(std::chrono::steady_clock::time_point::min()));
        count.store(self.take_until(std::chrono::steady_clock::time_point::min()));
        elapsed.store(xTaskGetTickCount() - start);
    });
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(t->try_join().has_value());

    TEST_ASSERT_FALSE(got.load());
    TEST_ASSERT_EQUAL(0, count.load());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed.load());
}

TEST_CASE("timed waits return at once after a stop request", "[idfxx][task][notify]") {
    std::atomic<bool> got{true};
    std::atomic<uint32_t> count{99};
    std::atomic<TickType_t> elapsed{999};

    auto t = task::make(task::config{.name = "wait_for_stop"}, [&](task::self& self) {
        while (!self.stop_requested()) {
            idfxx::delay(1ms);
        }
        const auto start = xTaskGetTickCount();
        bool any = self.wait_for(10s);
        any = self.wait_until(std::chrono::steady_clock::now() + 10s) || any;
        uint32_t taken = self.take_for(10s);
        taken += self.take_until(std::chrono::steady_clock::now() + 10s);
        elapsed.store(xTaskGetTickCount() - start);
        got.store(any);
        count.store(taken);
    });
    TEST_ASSERT_TRUE(t.has_value());

    TEST_ASSERT_TRUE(t->request_stop());
    TEST_ASSERT_TRUE(t->try_join(5s).has_value());

    TEST_ASSERT_FALSE(got.load());
    TEST_ASSERT_EQUAL(0, count.load());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed.load());
}

TEST_CASE("destructor wakes a task blocked in wait", "[idfxx][task][notify]") {
    std::atomic<bool> exited{false};

    {
        auto t = task::make(task::config{.name = "dtor_wait"}, [&exited](task::self& self) {
            while (!self.stop_requested()) {
                self.wait();
            }
            exited.store(true);
        });
        TEST_ASSERT_TRUE(t.has_value());

        // Let the task start and enter wait()
        idfxx::delay(50ms);
        TEST_ASSERT_FALSE(exited.load());

        // The destructor runs here. It should request_stop(), notify the task to wake it, and join
    }

    TEST_ASSERT_TRUE(exited.load());
}

TEST_CASE("notify fails on detached task", "[idfxx][task][notify]") {
    auto t = task::make(
        task::config{.name = "notify_detach"}, [](task::self&) { idfxx::delay(100ms); }
    );
    TEST_ASSERT_TRUE(t.has_value());

    auto detach_result = t->try_detach();
    TEST_ASSERT_TRUE(detach_result.has_value());

    auto notify_result = t->try_notify();
    TEST_ASSERT_FALSE(notify_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), notify_result.error().value());
}

TEST_CASE("notify fails on completed task", "[idfxx][task][notify]") {
    auto t = task::make(task::config{.name = "notify_complete"}, [](task::self&) {
        // Return immediately
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to complete
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(t->is_completed());

    auto notify_result = t->try_notify();
    TEST_ASSERT_FALSE(notify_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), notify_result.error().value());
}

TEST_CASE("wait returns immediately when stop requested", "[idfxx][task][notify]") {
    std::atomic<bool> wait_returned{false};

    auto t = task::make(task::config{.name = "wait_stop"}, [&wait_returned](task::self& self) {
        // Wait for stop to be requested before calling wait
        while (!self.stop_requested()) {
            idfxx::delay(10ms);
        }
        // This should return immediately since stop is already requested
        self.wait();
        wait_returned.store(true);
    });
    TEST_ASSERT_TRUE(t.has_value());

    idfxx::delay(50ms);
    t->request_stop();

    // Wait for task to complete
    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(wait_returned.load());
}

// =============================================================================
// kill tests
// =============================================================================

TEST_CASE("try_kill terminates a running task", "[idfxx][task]") {
    std::atomic<bool> running{false};
    auto t = task::make(task::config{.name = "kill_test"}, [&running](task::self&) {
        running.store(true);
        idfxx::delay(5000ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to start
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(running.load());

    auto result = t->try_kill();
    TEST_ASSERT_TRUE(result.has_value());

    // Task should no longer be joinable after kill
    TEST_ASSERT_FALSE(t->joinable());
}

TEST_CASE("try_kill on detached task returns invalid_state", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "kill_detached"}, [](task::self&) {
        idfxx::delay(5000ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    idfxx::delay(20ms);
    TEST_ASSERT_TRUE(t->try_detach().has_value());

    auto result = t->try_kill();
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), result.error().value());
}

TEST_CASE("try_kill on already-completed task succeeds", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "kill_done"}, [](task::self&) {
        // Returns immediately
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Wait for task to finish
    idfxx::delay(50ms);

    auto result = t->try_kill();
    TEST_ASSERT_TRUE(result.has_value());
}

// =============================================================================
// join_until deadline tests
// =============================================================================

TEST_CASE("try_join_until with future deadline succeeds", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "join_until"}, [](task::self&) {
        idfxx::delay(10ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    auto deadline = idfxx::chrono::tick_clock::now() + 1s;
    auto result = t->try_join_until(deadline);
    TEST_ASSERT_TRUE(result.has_value());
}

TEST_CASE("try_join_until with past deadline returns timeout", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "join_past"}, [](task::self&) {
        idfxx::delay(5000ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    idfxx::delay(20ms);

    auto deadline = idfxx::chrono::tick_clock::now(); // already past
    auto result = t->try_join_until(deadline);
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), result.error().value());

    // Clean up
    TEST_ASSERT_TRUE(t->try_detach().has_value());
}

TEST_CASE("try_join_until with a past tick_clock deadline returns timeout at once", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "join_past_tick"}, [](task::self&) {
        idfxx::delay(5000ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    idfxx::delay(20ms);

    const auto start = xTaskGetTickCount();
    auto deadline = idfxx::chrono::tick_clock::now() - idfxx::chrono::tick_clock::duration{5};
    auto result = t->try_join_until(deadline);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);

    // Clean up
    TEST_ASSERT_TRUE(t->try_detach().has_value());
}

TEST_CASE("try_join with a short timeout waits until the timeout has passed", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "join_short"}, [](task::self&) {
        idfxx::delay(5000ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    // Timeouts shorter than one tick, and between two ticks
    for (const auto timeout : {1ms, 5ms, 15ms}) {
        const auto start = std::chrono::steady_clock::now();
        auto result = t->try_join(timeout);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        TEST_ASSERT_FALSE(result.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), result.error().value());
        TEST_ASSERT_TRUE(elapsed >= timeout);
        TEST_ASSERT_TRUE(elapsed <= timeout + idfxx::chrono::tick_clock::duration{2} + 50ms);
    }

    // Clean up
    TEST_ASSERT_TRUE(t->try_detach().has_value());
}

TEST_CASE("try_join_until with a near steady_clock deadline waits until the deadline", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "join_near"}, [](task::self&) {
        idfxx::delay(5000ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    const auto deadline = std::chrono::steady_clock::now() + 5ms;
    auto result = t->try_join_until(deadline);
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), result.error().value());
    TEST_ASSERT_TRUE(std::chrono::steady_clock::now() >= deadline);

    // Clean up
    TEST_ASSERT_TRUE(t->try_detach().has_value());
}

TEST_CASE("try_join with a zero timeout returns timeout at once", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "join_zero"}, [](task::self&) {
        idfxx::delay(5000ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    const auto start = xTaskGetTickCount();
    auto result = t->try_join(0ms);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);

    // Clean up
    TEST_ASSERT_TRUE(t->try_detach().has_value());
}

TEST_CASE("try_join_until with a passed steady_clock deadline returns timeout at once", "[idfxx][task]") {
    auto t = task::make(task::config{.name = "join_past_std"}, [](task::self&) {
        idfxx::delay(5000ms);
    });
    TEST_ASSERT_TRUE(t.has_value());

    using std::chrono::steady_clock;
    for (const auto deadline : {steady_clock::now() - 100ms, steady_clock::time_point::min()}) {
        const auto start = xTaskGetTickCount();
        auto result = t->try_join_until(deadline);
        const auto elapsed = xTaskGetTickCount() - start;
        TEST_ASSERT_FALSE(result.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), result.error().value());
        TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
    }

    // Clean up
    TEST_ASSERT_TRUE(t->try_detach().has_value());
}

// =============================================================================
// Exception-based API tests
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS

TEST_CASE("task join succeeds via exception API", "[idfxx][task]") {
    auto t = std::make_unique<task>(task::config{.name = "exc_join"}, [](task::self&) {
        idfxx::delay(10ms);
    });

    idfxx::delay(50ms);
    t->join(1s);
    // If we get here, join succeeded
}

TEST_CASE("task join throws on timeout", "[idfxx][task]") {
    auto t = std::make_unique<task>(task::config{.name = "exc_join_to"}, [](task::self& self) {
        while (!self.stop_requested()) {
            idfxx::delay(10ms);
        }
    });

    bool threw = false;
    try {
        t->join(10ms);
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);

    t->request_stop();
    t->join(1s);
}

TEST_CASE("task kill succeeds via exception API", "[idfxx][task]") {
    auto t = std::make_unique<task>(task::config{.name = "exc_kill"}, [](task::self& self) {
        while (!self.stop_requested()) {
            idfxx::delay(10ms);
        }
    });

    idfxx::delay(20ms);
    t->kill();
    // If we get here, kill succeeded. Task is now non-joinable.
}

TEST_CASE("task suspend and resume via exception API", "[idfxx][task][hw]") {
    std::atomic<int> counter{0};
    auto t = std::make_unique<task>(task::config{.name = "exc_suspend"}, [&counter](task::self& self) {
        while (!self.stop_requested()) {
            counter.fetch_add(1);
            idfxx::delay(10ms);
        }
    });

    idfxx::delay(30ms);
    t->suspend();
    auto count_at_suspend = counter.load();
    idfxx::delay(50ms);
    // Counter should not have increased while suspended
    TEST_ASSERT_EQUAL(count_at_suspend, counter.load());

    t->resume();
    idfxx::delay(30ms);
    TEST_ASSERT_GREATER_THAN(count_at_suspend, counter.load());

    t->request_stop();
    t->join(1s);
}

TEST_CASE("task constructor throws invalid_arg on an invalid config", "[idfxx][task][config]") {
    std::atomic<bool> ran{false};
    bool threw = false;
    try {
        task t({.name = "exc_bad_prio", .priority = configMAX_PRIORITIES}, [&ran](task::self&) {
            ran.store(true);
        });
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);

    threw = false;
    try {
        task::config cfg{.name = "exc_small", .stack_size = configMINIMAL_STACK_SIZE - 1};
        task t(cfg, [&ran](task::self&) { ran.store(true); });
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);

    idfxx::delay(20ms);
    TEST_ASSERT_FALSE(ran.load());
}

TEST_CASE("task::spawn throws invalid_arg on an invalid config", "[idfxx][task][config]") {
    static std::atomic<bool> ran{false};
    ran.store(false);

    bool threw = false;
    try {
        task::config cfg{.name = "exc_spawn_bad", .priority = configMAX_PRIORITIES};
        task::spawn(cfg, [](task::self&) { ran.store(true); });
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);

    idfxx::delay(20ms);
    TEST_ASSERT_FALSE(ran.load());
}

TEST_CASE("task::spawn runs a valid config", "[idfxx][task]") {
    static std::atomic<bool> ran{false};
    ran.store(false);

    task::spawn({.name = "exc_spawn_ok"}, [](task::self&) { ran.store(true); });

    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(ran.load());
}

TEST_CASE("set_priority throws invalid_arg on an out-of-range priority", "[idfxx][task]") {
    std::atomic<bool> self_threw{false};
    std::atomic<int> self_err{0};
    task t({.name = "exc_set_prio", .priority = 5}, [&](task::self& self) {
        try {
            self.set_priority(configMAX_PRIORITIES);
        } catch (const std::system_error& e) {
            self_threw.store(true);
            self_err.store(e.code().value());
        }
        while (!self.stop_requested()) {
            idfxx::delay(10ms);
        }
    });

    bool threw = false;
    try {
        t.set_priority(configMAX_PRIORITIES);
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);
    TEST_ASSERT_EQUAL_INT32(5, t.priority().value());

    t.request_stop();
    t.join(1s);
    TEST_ASSERT_TRUE(self_threw.load());
    TEST_ASSERT_EQUAL_INT32(std::to_underlying(errc::invalid_arg), self_err.load());
}

#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

// =============================================================================
// Moved-from state tests
// =============================================================================

TEST_CASE("moved-from task returns invalid_state", "[idfxx][task]") {
    std::atomic<bool> done{false};
    auto t = task::make(task::config{.name = "move_src"}, [&done](task::self& self) {
        while (!self.stop_requested()) {
            idfxx::delay(10ms);
        }
        done.store(true);
    });
    TEST_ASSERT_TRUE(t.has_value());

    idfxx::delay(20ms); // let task start

    // Move the task
    auto moved = std::move(*t);

    // moved-from object should return invalid_state
    TEST_ASSERT_NULL(t->idf_handle());

    auto join_result = t->try_join(0ms);
    TEST_ASSERT_FALSE(join_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), join_result.error().value());

    auto suspend_result = t->try_suspend();
    TEST_ASSERT_FALSE(suspend_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), suspend_result.error().value());

    // Moved-to object should work normally
    TEST_ASSERT_NOT_NULL(moved.idf_handle());
    moved.request_stop();
    TEST_ASSERT_TRUE(moved.try_join(1s).has_value());
    TEST_ASSERT_TRUE(done.load());
}

// =============================================================================
// Exceptions thrown by task functions
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS

TEST_CASE("task completes and joins when its function throws", "[idfxx][task][exceptions]") {
    std::atomic<int> started{0};

    task t1(task::config{.name = "throw_syserr"}, [&started](task::self&) {
        started.fetch_add(1);
        throw std::system_error(make_error_code(errc::invalid_state));
    });
    task t2(task::config{.name = "throw_exc"}, [&started](task::self&) {
        started.fetch_add(1);
        throw std::runtime_error("boom");
    });
    task t3(task::config{.name = "throw_int"}, [&started](task::self&) {
        started.fetch_add(1);
        throw 42;
    });

    TEST_ASSERT_TRUE(t1.try_join(1s).has_value());
    TEST_ASSERT_TRUE(t2.try_join(1s).has_value());
    TEST_ASSERT_TRUE(t3.try_join(1s).has_value());
    TEST_ASSERT_EQUAL(3, started.load());
}

TEST_CASE("task is_completed after its function throws", "[idfxx][task][exceptions]") {
    task t(task::config{.name = "throw_complete"}, [](task::self&) { throw std::runtime_error("boom"); });

    idfxx::delay(100ms);
    TEST_ASSERT_TRUE(t.is_completed());
}

TEST_CASE("detached and spawned tasks clean up when their function throws", "[idfxx][task][exceptions]") {
    static std::atomic<int> started{0};
    started.store(0);

    // Let any tasks deleted by earlier tests finish cleaning up
    idfxx::delay(100ms);
    UBaseType_t baseline = uxTaskGetNumberOfTasks();

    task::spawn({.name = "spawn_throw"}, [](task::self&) {
        started.fetch_add(1);
        throw std::runtime_error("boom");
    });
    task::spawn({.name = "spawn_throw_int"}, [](task::self&) {
        started.fetch_add(1);
        throw 42;
    });
    {
        task t(task::config{.name = "detach_throw"}, [](task::self&) {
            idfxx::delay(20ms);
            started.fetch_add(1);
            throw std::system_error(make_error_code(errc::invalid_state));
        });
        TEST_ASSERT_TRUE(t.try_detach().has_value());
    }

    idfxx::delay(300ms);
    TEST_ASSERT_EQUAL(3, started.load());
    TEST_ASSERT_EQUAL(baseline, uxTaskGetNumberOfTasks());
}

#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

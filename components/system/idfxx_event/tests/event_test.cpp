// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx event
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "idfxx/event"
#include "unity.h"

#include <idfxx/chrono>
#include <idfxx/sched>

#include <atomic>
#include <chrono>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <limits>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>

using namespace std::chrono_literals;

using namespace idfxx;

// =============================================================================
// Test event definitions
// =============================================================================

enum class test_event_id {
    event_a = 0,
    event_b = 1,
    event_c = 2,
};

IDFXX_EVENT_DEFINE_BASE(test_events, test_event_id);

struct test_event_data {
    int value;
};

inline constexpr event<test_event_id, test_event_data> test_data_event{test_event_id::event_a};
inline constexpr event<test_event_id> test_void_event_b{test_event_id::event_b};
inline constexpr event<test_event_id> test_void_event_c{test_event_id::event_c};

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// event_base is trivially copyable (just a pointer)
static_assert(std::is_trivially_copyable_v<event_base<test_event_id>>);

// event_base can be constructed from esp_event_base_t
static_assert(std::is_constructible_v<event_base<test_event_id>, esp_event_base_t>);

// event_base is NOT constructible from string types (no more string API)
static_assert(!std::is_constructible_v<event_base<test_event_id>, std::string>);
static_assert(!std::is_constructible_v<event_base<test_event_id>, std::string_view>);

// Verify macro-defined base works
static_assert(test_events.idf_base() != nullptr);

// test_event_data is trivially copyable
static_assert(std::is_trivially_copyable_v<test_event_data>);

// event is constexpr constructible
static_assert(test_data_event.id == test_event_id::event_a);
static_assert(test_void_event_b.id == test_event_id::event_b);

// ADL base lookup works
static_assert(event_base_lookup<test_event_id>().idf_base() == test_events.idf_base());

// event data concepts
static_assert(receivable_event_data<test_event_data>);
static_assert(event_data<test_event_data>);

// A plain trivially copyable struct satisfies both concepts without from_opaque
struct plain_data {
    int x;
    float y;
};
static_assert(receivable_event_data<plain_data>);
static_assert(event_data<plain_data>);

// from_opaque is preferred over static_cast for trivially copyable types
struct trivially_copyable_with_from_opaque {
    int value;
    static trivially_copyable_with_from_opaque from_opaque(const void* data) {
        return {*static_cast<const int*>(data) + 1};
    }
};
static_assert(std::is_trivially_copyable_v<trivially_copyable_with_from_opaque>);
static_assert(receivable_event_data<trivially_copyable_with_from_opaque>);

// listener_handle is default constructible
static_assert(std::is_default_constructible_v<event_loop::listener_handle>);

// unique_listener_handle is move-only
static_assert(std::is_move_constructible_v<event_loop::unique_listener_handle>);
static_assert(std::is_move_assignable_v<event_loop::unique_listener_handle>);
static_assert(!std::is_copy_constructible_v<event_loop::unique_listener_handle>);
static_assert(!std::is_copy_assignable_v<event_loop::unique_listener_handle>);

// event_loop is move-only
static_assert(!std::is_copy_constructible_v<event_loop>);
static_assert(!std::is_copy_assignable_v<event_loop>);
static_assert(std::is_move_constructible_v<event_loop>);
static_assert(std::is_move_assignable_v<event_loop>);

// user_event_loop is move-only
static_assert(!std::is_copy_constructible_v<user_event_loop>);
static_assert(!std::is_copy_assignable_v<user_event_loop>);
static_assert(std::is_move_constructible_v<user_event_loop>);
static_assert(std::is_move_assignable_v<user_event_loop>);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

TEST_CASE("user_event_loop::make creates loop successfully", "[idfxx][event]") {
    auto result = user_event_loop::make();
    TEST_ASSERT_TRUE(result);
    TEST_ASSERT_NOT_NULL(result.value().idf_handle());
}

TEST_CASE("event_loop::make with task creates loop", "[idfxx][event]") {
    auto result = event_loop::make({.name = "test_events", .stack_size = 2048, .priority = 5}, 16);
    TEST_ASSERT_TRUE(result);
    TEST_ASSERT_NOT_NULL(result.value().idf_handle());

    // Give task time to start
    idfxx::delay(10ms);
}

TEST_CASE("event loop make rejects a queue size larger than INT32_MAX", "[idfxx][event]") {
    constexpr size_t too_large = static_cast<size_t>(std::numeric_limits<int32_t>::max()) + 1;

    auto user = user_event_loop::make(too_large);
    TEST_ASSERT_FALSE(user.has_value());
    TEST_ASSERT_TRUE(user.error() == idfxx::errc::invalid_arg);

    auto with_task = event_loop::make({.name = "test_big_queue"}, too_large);
    TEST_ASSERT_FALSE(with_task.has_value());
    TEST_ASSERT_TRUE(with_task.error() == idfxx::errc::invalid_arg);
}

TEST_CASE("user_event_loop posts and receives typed events", "[idfxx][event]") {
    auto loop = event_loop::make({.name = "test_loop"}).value();
    std::atomic<int> counter{0};

    auto handle_result = loop.try_listener_add(test_void_event_b, [&counter]() { counter++; });
    TEST_ASSERT_TRUE(handle_result);

    // Post event
    auto post_result = loop.try_post(test_void_event_b);
    TEST_ASSERT_TRUE(post_result);

    // Wait for event to be processed
    idfxx::delay(50ms);

    TEST_ASSERT_EQUAL(1, counter.load());
}

TEST_CASE("user_event_loop listener receives any event from base", "[idfxx][event]") {
    auto loop = event_loop::make({.name = "test_loop"}).value();

    std::atomic<int> counter{0};

    // Register for any event from test_events base
    auto handle_result =
        loop.try_listener_add(test_events, [&counter](event_base<test_event_id>, test_event_id id, void*) {
            counter++;
        });
    TEST_ASSERT_TRUE(handle_result);

    // Post different events
    TEST_ASSERT_TRUE(loop.try_post(test_data_event, test_event_data{0}));
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_c));

    idfxx::delay(50ms);

    TEST_ASSERT_EQUAL(3, counter.load());
}

TEST_CASE("user_event_loop typed event with data", "[idfxx][event]") {
    auto loop = event_loop::make({.name = "test_loop"}).value();

    std::atomic<int> received_value{0};

    auto handle_result =
        loop.try_listener_add(test_data_event, [&received_value](const test_event_data& data) {
            received_value = data.value;
        });
    TEST_ASSERT_TRUE(handle_result);

    TEST_ASSERT_TRUE(loop.try_post(test_data_event, test_event_data{42}));

    idfxx::delay(50ms);

    TEST_ASSERT_EQUAL(42, received_value.load());
}

TEST_CASE("user_event_loop listener removal", "[idfxx][event]") {
    auto loop = event_loop::make({.name = "test_loop"}).value();

    std::atomic<int> counter{0};

    auto handle = loop.try_listener_add(test_void_event_b, [&counter]() { counter++; }).value();

    // Post and verify
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(1, counter.load());

    // Remove listener
    auto remove_result = loop.try_listener_remove(handle);
    TEST_ASSERT_TRUE(remove_result);

    // Post again - should not increment
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(1, counter.load());
}

namespace {

// Sets a flag when its last copy is destroyed. A listener captures it to show when the listener's
// callback is destroyed.
std::shared_ptr<void> flag_on_destroy(std::atomic<bool>& destroyed) {
    return {nullptr, [&destroyed](void*) { destroyed = true; }};
}

} // namespace

TEST_CASE(
    "listener that removes itself is destroyed after its callback returns",
    "[idfxx][event]"
) {
    auto loop = user_event_loop::make(16).value();

    int calls = 0;
    std::atomic<bool> destroyed{false};
    bool removed = false;
    bool destroyed_in_callback = true;
    event_loop::listener_handle handle;
    handle = loop.try_listener_add(
                     test_void_event_b, [&, guard = flag_on_destroy(destroyed)]() {
                         ++calls;
                         removed = loop.try_listener_remove(handle).has_value();
                         destroyed_in_callback = destroyed;
                     }
    ).value();

    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    TEST_ASSERT_TRUE(loop.try_run(50ms));

    TEST_ASSERT_TRUE(removed);
    TEST_ASSERT_FALSE(destroyed_in_callback);
    TEST_ASSERT_TRUE(destroyed);
    TEST_ASSERT_EQUAL(1, calls);
}

TEST_CASE("listener that removes itself on a loop with a task", "[idfxx][event]") {
    auto loop = event_loop::make({.name = "test_loop"}).value();

    std::atomic<int> calls{0};
    std::atomic<bool> destroyed{false};
    std::atomic<bool> destroyed_in_callback{true};
    event_loop::listener_handle handle;
    handle = loop.try_listener_add(
                     test_void_event_b, [&, guard = flag_on_destroy(destroyed)]() {
                         std::ignore = loop.try_listener_remove(handle);
                         destroyed_in_callback = destroyed.load();
                         ++calls;
                     }
    ).value();

    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    idfxx::delay(50ms);

    TEST_ASSERT_EQUAL(1, calls.load());
    TEST_ASSERT_FALSE(destroyed_in_callback.load());
    TEST_ASSERT_TRUE(destroyed.load());
}

TEST_CASE(
    "destroying an event loop destroys the callbacks of its listeners only",
    "[idfxx][event]"
) {
    std::atomic<bool> destroyed{false};
    std::atomic<bool> other_destroyed{false};
    int other_calls = 0;
    auto other = user_event_loop::make(16).value();
    TEST_ASSERT_TRUE(other.try_listener_add(
        test_void_event_b, [&, guard = flag_on_destroy(other_destroyed)]() { ++other_calls; }
    ));

    {
        auto loop = user_event_loop::make(16).value();
        TEST_ASSERT_TRUE(
            loop.try_listener_add(test_void_event_b, [guard = flag_on_destroy(destroyed)]() {})
        );
        TEST_ASSERT_FALSE(destroyed);
    }

    TEST_ASSERT_TRUE(destroyed);
    TEST_ASSERT_FALSE(other_destroyed);
    TEST_ASSERT_TRUE(other.try_post(test_void_event_b));
    TEST_ASSERT_TRUE(other.try_run(50ms));
    TEST_ASSERT_EQUAL(1, other_calls);
}

TEST_CASE("destroying an event loop destroys a callback that removes another listener of the loop", "[idfxx][event]") {
    auto other = user_event_loop::make(16).value();
    std::atomic<bool> destroyed{false};
    std::error_code removal_error;
    {
        auto loop = user_event_loop::make(16).value();
        auto owned = loop.try_listener_add(test_void_event_c, [guard = flag_on_destroy(destroyed)]() {}).value();
        TEST_ASSERT_TRUE(loop.try_listener_add(
            test_void_event_b, [handle = event_loop::unique_listener_handle{owned}]() {}
        ));

        // The ESP-IDF loop is already deleted when this callback is destroyed
        auto removed = loop.try_listener_add(test_void_event_c, []() {}).value();
        std::shared_ptr<void> remover{nullptr, [&, removed](void*) {
                                          auto result = other.try_listener_remove(removed);
                                          removal_error = result ? std::error_code{} : result.error();
                                      }};
        TEST_ASSERT_TRUE(loop.try_listener_add(test_void_event_b, [remover]() {}));
        remover.reset();
        TEST_ASSERT_FALSE(removal_error);
    }
    TEST_ASSERT_TRUE(destroyed);
    TEST_ASSERT_TRUE(removal_error == errc::not_found);
    TEST_ASSERT_TRUE(heap_caps_check_integrity_all(true));
}

TEST_CASE("removing a listener twice does not affect later listeners", "[idfxx][event]") {
    auto loop = user_event_loop::make(16).value();
    int calls_a = 0;
    int calls_b = 0;

    auto a = loop.try_listener_add(test_void_event_b, [&]() { ++calls_a; }).value();
    TEST_ASSERT_TRUE(loop.try_listener_remove(a));

    // ESP-IDF can give one of these listeners the instance pointer that the first listener had
    constexpr int later_listeners = 16;
    for (int i = 0; i < later_listeners; ++i) {
        TEST_ASSERT_TRUE(loop.try_listener_add(test_void_event_b, [&]() { ++calls_b; }));
    }
    auto second = loop.try_listener_remove(a);

    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    TEST_ASSERT_TRUE(loop.try_run(50ms));
    TEST_ASSERT_EQUAL(0, calls_a);
    TEST_ASSERT_EQUAL(later_listeners, calls_b);
    TEST_ASSERT_FALSE(second);
    TEST_ASSERT_TRUE(second.error() == errc::not_found);
}

TEST_CASE("removing a listener after its loop was destroyed returns not_found", "[idfxx][event]") {
    auto other = user_event_loop::make(16).value();
    event_loop::listener_handle handle;
    {
        auto loop = user_event_loop::make(16).value();
        handle = loop.try_listener_add(test_void_event_b, []() {}).value();
    }
    auto result = other.try_listener_remove(handle);
    TEST_ASSERT_FALSE(result);
    TEST_ASSERT_TRUE(result.error() == errc::not_found);
}

TEST_CASE("removing an invalid listener handle returns invalid_arg", "[idfxx][event]") {
    auto loop = user_event_loop::make(16).value();
    auto result = loop.try_listener_remove(event_loop::listener_handle{});
    TEST_ASSERT_FALSE(result);
    TEST_ASSERT_TRUE(result.error() == errc::invalid_arg);
}

TEST_CASE("listener removes itself while the event queue is full", "[idfxx][event]") {
    auto loop = user_event_loop::make(1).value();
    int calls = 0;
    std::atomic<bool> destroyed{false};
    bool filled = false;
    bool removed = false;
    event_loop::listener_handle handle;
    handle = loop.try_listener_add(
                     test_void_event_b, [&, guard = flag_on_destroy(destroyed)]() {
                         ++calls;
                         // The queue holds one event, so this post fills it
                         filled = loop.try_post(test_void_event_c, 0ms).has_value();
                         removed = loop.try_listener_remove(handle).has_value();
                     }
    ).value();

    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    TEST_ASSERT_TRUE(loop.try_run(50ms));
    TEST_ASSERT_TRUE(filled);
    TEST_ASSERT_TRUE(removed);
    TEST_ASSERT_TRUE(destroyed);

    // The listener is not called again
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    TEST_ASSERT_TRUE(loop.try_run(50ms));
    TEST_ASSERT_EQUAL(1, calls);
}

TEST_CASE("destroying the system loop destroys the callbacks of its listeners", "[idfxx][event]") {
    std::atomic<bool> destroyed{false};
    TEST_ASSERT_TRUE(event_loop::try_create_system());
    TEST_ASSERT_TRUE(
        event_loop::system().try_listener_add(
            test_void_event_b, [guard = flag_on_destroy(destroyed)]() {}
        )
    );
    TEST_ASSERT_FALSE(destroyed);

    TEST_ASSERT_TRUE(event_loop::try_destroy_system());
    TEST_ASSERT_TRUE(destroyed);
}

TEST_CASE("unique_listener_handle RAII cleanup", "[idfxx][event]") {
    auto loop = event_loop::make({.name = "test_loop"}).value();

    std::atomic<int> counter{0};

    {
        event_loop::unique_listener_handle unique_handle{
            loop.try_listener_add(test_void_event_b, [&counter]() { counter++; }).value()};

        TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
        idfxx::delay(50ms);
        TEST_ASSERT_EQUAL(1, counter.load());

        // unique_handle goes out of scope here, removing listener
    }

    // Post again - should not increment since listener was removed
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(1, counter.load());
}

TEST_CASE("unique_listener_handle move semantics", "[idfxx][event]") {
    auto loop = event_loop::make({.name = "test_loop"}).value();

    std::atomic<int> counter{0};

    event_loop::unique_listener_handle handle1{
        loop.try_listener_add(test_void_event_b, [&counter]() { counter++; }).value()};

    // Move to new handle
    event_loop::unique_listener_handle handle2 = std::move(handle1);

    // Original should be empty
    TEST_ASSERT_FALSE(static_cast<bool>(handle1));
    TEST_ASSERT_TRUE(static_cast<bool>(handle2));

    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(1, counter.load());
}

TEST_CASE("unique_listener_handle release", "[idfxx][event]") {
    auto loop = event_loop::make({.name = "test_loop"}).value();

    std::atomic<int> counter{0};

    event_loop::listener_handle raw_handle;

    {
        event_loop::unique_listener_handle unique_handle{
            loop.try_listener_add(test_void_event_b, [&counter]() { counter++; }).value()};

        raw_handle = unique_handle.release();
        TEST_ASSERT_FALSE(static_cast<bool>(unique_handle));
    }

    // Listener should still be active after unique_handle destroyed
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(1, counter.load());

    // Clean up manually
    std::ignore = loop.try_listener_remove(raw_handle);
}

TEST_CASE("user_event_loop manual dispatch without task", "[idfxx][event]") {
    // Create loop without dedicated task
    auto loop = user_event_loop::make(16).value();

    std::atomic<int> counter{0};

    auto handle_result = loop.try_listener_add(test_void_event_b, [&counter]() { counter++; });
    TEST_ASSERT_TRUE(handle_result);

    // Post event
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));

    // Counter should still be 0 since no dispatch yet
    TEST_ASSERT_EQUAL(0, counter.load());

    // Manually dispatch
    TEST_ASSERT_TRUE(loop.try_run(100ms));

    TEST_ASSERT_EQUAL(1, counter.load());
}

TEST_CASE("event_loop::system create and destroy", "[idfxx][event]") {
    auto create_result = event_loop::try_create_system();
    TEST_ASSERT_TRUE(create_result);

    auto destroy_result = event_loop::try_destroy_system();
    TEST_ASSERT_TRUE(destroy_result);
}

TEST_CASE("event_loop::system posts and receives events", "[idfxx][event]") {
    auto create_result = event_loop::try_create_system();
    TEST_ASSERT_TRUE(create_result);

    std::atomic<int> counter{0};

    event_loop& sys = event_loop::system();
    auto handle_result = sys.try_listener_add(test_void_event_b, [&counter]() { counter++; });
    TEST_ASSERT_TRUE(handle_result);

    TEST_ASSERT_TRUE(sys.try_post(test_void_event_b));
    idfxx::delay(50ms);

    TEST_ASSERT_EQUAL(1, counter.load());

    std::ignore = sys.try_listener_remove(handle_result.value());
    std::ignore = event_loop::try_destroy_system();
}

TEST_CASE("multiple listeners for same event", "[idfxx][event]") {
    auto loop = event_loop::make({.name = "test_loop"}, 32).value();

    std::atomic<int> counter1{0};
    std::atomic<int> counter2{0};

    event_loop::unique_listener_handle handle1{
        loop.try_listener_add(test_void_event_b, [&counter1]() { counter1++; }).value()};

    event_loop::unique_listener_handle handle2{
        loop.try_listener_add(test_void_event_b, [&counter2]() { counter2++; }).value()};

    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    idfxx::delay(50ms);

    TEST_ASSERT_EQUAL(1, counter1.load());
    TEST_ASSERT_EQUAL(1, counter2.load());
}

TEST_CASE("event_loop::task_config default values", "[idfxx][event]") {
    event_loop::task_config task_cfg{.name = "test"};
    TEST_ASSERT_EQUAL(2048, task_cfg.stack_size);
    TEST_ASSERT_EQUAL(5u, task_cfg.priority.value());
    TEST_ASSERT_FALSE(task_cfg.core_affinity.has_value());
}

TEST_CASE("generic function works with both loop types", "[idfxx][event]") {
    // A function that accepts event_loop& should work with both system and user loops

    auto post_and_count = [](event_loop& loop) -> int {
        std::atomic<int> counter{0};

        auto handle = loop.try_listener_add(test_void_event_b, [&counter]() { counter++; }).value();

        std::ignore = loop.try_post(test_void_event_b);
        idfxx::delay(50ms);

        auto result = counter.load();
        std::ignore = loop.try_listener_remove(handle);
        return result;
    };

    // Test with user-created loop
    auto user_loop = event_loop::make({.name = "test_loop"}).value();
    int user_count = post_and_count(user_loop);
    TEST_ASSERT_EQUAL(1, user_count);

    // Test with system loop
    TEST_ASSERT_TRUE(event_loop::try_create_system());
    int system_count = post_and_count(event_loop::system());
    TEST_ASSERT_EQUAL(1, system_count);
    std::ignore = event_loop::try_destroy_system();
}

TEST_CASE("moved-from event_loop returns invalid_state", "[idfxx][event]") {
    auto loop = event_loop::make({.name = "test"}).value();
    auto moved = std::move(loop);
    auto result = loop.try_post(test_void_event_b);
    TEST_ASSERT_FALSE(result);
}

#ifdef CONFIG_ESP_EVENT_POST_FROM_ISR
// An event base that wraps an ESP-IDF event base variable, like the Wi-Fi and IP event bases.
ESP_EVENT_DECLARE_BASE(RUNTIME_TEST_EVENT);
enum class runtime_event_id { event_a };

inline event_base<runtime_event_id> idfxx_get_event_base(runtime_event_id*) {
    return event_base<runtime_event_id>{RUNTIME_TEST_EVENT};
}

static_assert(constant_event_base<test_event_id>);
static_assert(!constant_event_base<runtime_event_id>);

// post_from_isr accepts data of at most 4 bytes, the most that the loop copies from an ISR.
template<typename DataType>
concept isr_postable = requires(event_loop& loop, event<test_event_id, DataType> evt, DataType data) {
    loop.post_from_isr(evt, data);
};
static_assert(isr_postable<test_event_data>);
static_assert(!isr_postable<plain_data>);

// post_from_isr accepts only events whose base is a compile-time constant.
template<typename IdEnum>
concept isr_postable_id =
    requires(event_loop& loop, event<IdEnum> evt, event<IdEnum, test_event_data> data_evt, test_event_data data) {
        loop.post_from_isr(evt);
        loop.post_from_isr(data_evt, data);
    };
template<typename IdEnum>
concept isr_postable_id_any = requires(event_loop& loop, event<IdEnum> evt) { loop.post_from_isr(evt); } ||
    requires(event_loop& loop, event<IdEnum, test_event_data> evt, test_event_data data) { loop.post_from_isr(evt, data); };
static_assert(isr_postable_id<test_event_id>);
static_assert(!isr_postable_id_any<runtime_event_id>);

// The ISR methods run here in task context, as the queue's ISR methods do in their tests.
TEST_CASE("user_event_loop post_from_isr delivers events with and without data", "[idfxx][event]") {
    auto loop = event_loop::make({.name = "test_loop"}).value();
    std::atomic<int> counter{0};
    std::atomic<int> received_value{0};

    auto void_handle = loop.try_listener_add(test_void_event_b, [&counter]() { counter++; });
    TEST_ASSERT_TRUE(void_handle);
    auto data_handle = loop.try_listener_add(test_data_event, [&received_value](const test_event_data& data) {
        received_value = data.value;
    });
    TEST_ASSERT_TRUE(data_handle);

    TEST_ASSERT_TRUE(loop.post_from_isr(test_void_event_b).success);
    TEST_ASSERT_TRUE(loop.post_from_isr(test_data_event, test_event_data{42}).success);
    idfxx::delay(50ms);

    TEST_ASSERT_EQUAL(1, counter.load());
    TEST_ASSERT_EQUAL(42, received_value.load());
}

TEST_CASE("event_loop::system post_from_isr delivers events", "[idfxx][event]") {
    TEST_ASSERT_TRUE(event_loop::try_create_system());
    std::atomic<int> counter{0};

    event_loop& sys = event_loop::system();
    auto handle_result = sys.try_listener_add(test_void_event_b, [&counter]() { counter++; });
    TEST_ASSERT_TRUE(handle_result);

    TEST_ASSERT_TRUE(sys.post_from_isr(test_void_event_b).success);
    idfxx::delay(50ms);

    TEST_ASSERT_EQUAL(1, counter.load());

    std::ignore = sys.try_listener_remove(handle_result.value());
    std::ignore = event_loop::try_destroy_system();
}

TEST_CASE("user_event_loop post_from_isr on a full queue fails", "[idfxx][event]") {
    auto loop = user_event_loop::make(1).value();
    TEST_ASSERT_TRUE(loop.post_from_isr(test_void_event_b).success);
    TEST_ASSERT_FALSE(loop.post_from_isr(test_void_event_c).success);
}

TEST_CASE("moved-from event_loop post_from_isr fails", "[idfxx][event]") {
    auto loop = event_loop::make({.name = "test"}).value();
    auto moved = std::move(loop);
    TEST_ASSERT_FALSE(loop.post_from_isr(test_void_event_b).success);
}
#endif

TEST_CASE("from_opaque_data prefers from_opaque over static_cast", "[idfxx][event]") {
    // trivially_copyable_with_from_opaque::from_opaque adds 1 to the value,
    // so if from_opaque is called the result differs from a plain static_cast
    int source = 42;
    auto result = from_opaque_data<trivially_copyable_with_from_opaque>(&source);
    TEST_ASSERT_EQUAL(43, result.value);
}

// =============================================================================
// Short timeout tests
// =============================================================================

TEST_CASE("user_event_loop try_post with a short timeout on a full queue waits until the timeout has passed", "[idfxx][event]") {
    auto loop = user_event_loop::make(1).value();
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));

    // Timeouts shorter than one tick, and between two ticks
    for (const auto timeout : {1ms, 5ms, 15ms}) {
        const auto start = std::chrono::steady_clock::now();
        auto result = loop.try_post(test_void_event_c, timeout);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        TEST_ASSERT_FALSE(result);
        TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), result.error().value());
        TEST_ASSERT_TRUE(elapsed >= timeout);
        TEST_ASSERT_TRUE(elapsed <= timeout + chrono::tick_clock::duration{2} + 50ms);
    }
}

TEST_CASE("user_event_loop try_post with data and a short timeout on a full queue waits until the timeout has passed", "[idfxx][event]") {
    auto loop = user_event_loop::make(1).value();
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));

    const auto start = std::chrono::steady_clock::now();
    auto result = loop.try_post(test_data_event, test_event_data{42}, 5ms);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_ASSERT_FALSE(result);
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), result.error().value());
    TEST_ASSERT_TRUE(elapsed >= 5ms);
    TEST_ASSERT_TRUE(elapsed <= 5ms + chrono::tick_clock::duration{2} + 50ms);
}

TEST_CASE("user_event_loop try_post with a zero timeout on a full queue returns at once", "[idfxx][event]") {
    auto loop = user_event_loop::make(1).value();
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));

    const auto start = xTaskGetTickCount();
    auto result = loop.try_post(test_void_event_c, 0ms);
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_FALSE(result);
    TEST_ASSERT_EQUAL(std::to_underlying(errc::timeout), result.error().value());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

TEST_CASE("listener post with a timeout to its own full loop returns at once", "[idfxx][event]") {
    auto loop = user_event_loop::make(1).value();
    std::atomic<bool> fill_ok{false};
    std::atomic<bool> timed_out{false};
    std::atomic<TickType_t> elapsed{999};

    auto handle_result = loop.try_listener_add(test_void_event_b, [&]() {
        // The trigger left the queue, so this post fills it
        fill_ok.store(static_cast<bool>(loop.try_post(test_void_event_c, 0ms)));
        // Only this task can make space, so the post does not wait
        const auto start = xTaskGetTickCount();
        auto result = loop.try_post(test_void_event_c, 1s);
        elapsed.store(xTaskGetTickCount() - start);
        timed_out.store(!result && result.error() == errc::timeout);
    });
    TEST_ASSERT_TRUE(handle_result);

    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    TEST_ASSERT_TRUE(loop.try_run(50ms));

    TEST_ASSERT_TRUE(fill_ok.load());
    TEST_ASSERT_TRUE(timed_out.load());
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed.load());
}

TEST_CASE("user_event_loop try_run with a short duration runs until the duration has passed", "[idfxx][event]") {
    auto loop = user_event_loop::make(16).value();

    // Durations shorter than one tick, and between two ticks
    for (const auto duration : {1ms, 5ms, 15ms}) {
        const auto start = std::chrono::steady_clock::now();
        TEST_ASSERT_TRUE(loop.try_run(duration));
        const auto elapsed = std::chrono::steady_clock::now() - start;
        TEST_ASSERT_TRUE(elapsed >= duration);
        TEST_ASSERT_TRUE(elapsed <= duration + chrono::tick_clock::duration{2} + 50ms);
    }
}

TEST_CASE("user_event_loop try_run with a short duration dispatches the pending events", "[idfxx][event]") {
    auto loop = user_event_loop::make(16).value();
    std::atomic<int> counter{0};

    auto handle_result = loop.try_listener_add(test_void_event_b, [&counter]() { counter++; });
    TEST_ASSERT_TRUE(handle_result);

    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    TEST_ASSERT_TRUE(loop.try_run(5ms));
    TEST_ASSERT_EQUAL(2, counter.load());
}

TEST_CASE("user_event_loop try_run with a zero duration returns at once", "[idfxx][event]") {
    auto loop = user_event_loop::make(16).value();

    const auto start = xTaskGetTickCount();
    TEST_ASSERT_TRUE(loop.try_run(0ms));
    const auto elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_LESS_OR_EQUAL(2, elapsed);
}

// =============================================================================
// Exceptions thrown by listeners
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS

namespace {

/// Throws a std::system_error, another exception, or a non-exception type,
/// cycling through them with each call.
[[noreturn]] void throw_nth(int n) {
    switch (n % 3) {
    case 0:
        throw std::system_error(make_error_code(errc::invalid_state));
    case 1:
        throw std::runtime_error("boom");
    default:
        throw 42;
    }
}

} // namespace

TEST_CASE("event loop keeps dispatching when a listener throws", "[idfxx][event][exceptions]") {
    auto loop = event_loop::make({.name = "test_loop"}, 32).value();

    std::atomic<int> thrown{0};
    std::atomic<int> counter{0};

    event_loop::unique_listener_handle throwing{
        loop.try_listener_add(test_void_event_b, [&thrown]() { throw_nth(thrown++); }).value()};
    event_loop::unique_listener_handle counting{
        loop.try_listener_add(test_void_event_b, [&counter]() { counter++; }).value()};

    for (int i = 0; i < 3; ++i) {
        TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
    }
    idfxx::delay(100ms);

    TEST_ASSERT_EQUAL(3, thrown.load());
    TEST_ASSERT_EQUAL(3, counter.load());
}

TEST_CASE("event loop keeps dispatching when a typed or wildcard listener throws", "[idfxx][event][exceptions]") {
    auto loop = event_loop::make({.name = "test_loop"}, 32).value();

    std::atomic<int> thrown{0};
    std::atomic<int> received_value{0};

    event_loop::unique_listener_handle typed{
        loop.try_listener_add(test_data_event, [&thrown](const test_event_data&) { throw_nth(thrown++); }).value()};
    event_loop::unique_listener_handle wildcard{
        loop.try_listener_add(test_events, [&thrown](event_base<test_event_id>, test_event_id, void*) {
            throw_nth(thrown++);
        }).value()};
    event_loop::unique_listener_handle receiving{
        loop.try_listener_add(test_data_event, [&received_value](const test_event_data& data) {
            received_value = data.value;
        }).value()};

    TEST_ASSERT_TRUE(loop.try_post(test_data_event, test_event_data{1}));
    TEST_ASSERT_TRUE(loop.try_post(test_data_event, test_event_data{2}));
    idfxx::delay(100ms);

    // Two events, each received by both the typed and the wildcard listener
    TEST_ASSERT_EQUAL(4, thrown.load());
    TEST_ASSERT_EQUAL(2, received_value.load());
}

TEST_CASE("user_event_loop manual dispatch continues when a listener throws", "[idfxx][event][exceptions]") {
    auto loop = user_event_loop::make(16).value();

    std::atomic<int> thrown{0};
    std::atomic<int> counter{0};

    event_loop::unique_listener_handle throwing{
        loop.try_listener_add(test_void_event_b, [&thrown]() { throw_nth(thrown++); }).value()};
    event_loop::unique_listener_handle counting{
        loop.try_listener_add(test_void_event_b, [&counter]() { counter++; }).value()};

    for (int i = 0; i < 3; ++i) {
        TEST_ASSERT_TRUE(loop.try_post(test_void_event_b));
        TEST_ASSERT_TRUE(loop.try_run(100ms));
    }

    TEST_ASSERT_EQUAL(3, thrown.load());
    TEST_ASSERT_EQUAL(3, counter.load());
}

TEST_CASE("system event loop keeps dispatching when a listener throws", "[idfxx][event][exceptions]") {
    // Another test may have left the system event loop running
    bool created = event_loop::try_create_system().has_value();

    std::atomic<int> thrown{0};
    std::atomic<int> counter{0};

    event_loop& sys = event_loop::system();
    auto throwing = sys.try_listener_add(test_void_event_b, [&thrown]() { throw_nth(thrown++); });
    TEST_ASSERT_TRUE(throwing);
    auto counting = sys.try_listener_add(test_void_event_b, [&counter]() { counter++; });
    TEST_ASSERT_TRUE(counting);

    for (int i = 0; i < 3; ++i) {
        TEST_ASSERT_TRUE(sys.try_post(test_void_event_b));
    }
    idfxx::delay(100ms);

    TEST_ASSERT_EQUAL(3, thrown.load());
    TEST_ASSERT_EQUAL(3, counter.load());

    std::ignore = sys.try_listener_remove(throwing.value());
    std::ignore = sys.try_listener_remove(counting.value());
    if (created) {
        std::ignore = event_loop::try_destroy_system();
    }
}

#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

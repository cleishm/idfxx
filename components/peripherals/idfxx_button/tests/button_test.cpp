// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx button
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "test_cleanup.hpp"
#include <idfxx/button>
#include <unity.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <type_traits>

using namespace idfxx;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// button::config is not default constructible (pin and callback must be set)
static_assert(!std::is_default_constructible_v<button::config>);

// button::config is move-only (the callback is move-only)
static_assert(std::is_move_constructible_v<button::config>);
static_assert(!std::is_copy_constructible_v<button::config>);

// button is not copyable
static_assert(!std::is_copy_constructible_v<button>);
static_assert(!std::is_copy_assignable_v<button>);

// button is move-only
static_assert(std::is_move_constructible_v<button>);
static_assert(std::is_move_assignable_v<button>);

// Mode enum values
static_assert(std::to_underlying(button::mode::poll) == 0);
static_assert(std::to_underlying(button::mode::interrupt) == 1);

// Event type enum values
static_assert(std::to_underlying(button::event_type::pressed) == 0);
static_assert(std::to_underlying(button::event_type::released) == 1);
static_assert(std::to_underlying(button::event_type::clicked) == 2);
static_assert(std::to_underlying(button::event_type::long_press) == 3);
static_assert(std::to_underlying(button::event_type::extended_press) == 4);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

TEST_CASE("button::config default values", "[idfxx][button]") {
    button::config cfg{
        .pin = gpio_4,
        .callback = [](button::event_type) {},
    };

    TEST_ASSERT_TRUE(cfg.pin == gpio_4);
    TEST_ASSERT_EQUAL(button::mode::poll, cfg.mode);
    TEST_ASSERT_EQUAL(gpio::level::low, cfg.pressed_level);
    TEST_ASSERT_TRUE(cfg.internal_pull);
    TEST_ASSERT_FALSE(cfg.autorepeat);
    TEST_ASSERT_EQUAL(50'000, cfg.dead_time.count());
    TEST_ASSERT_EQUAL(1'000'000, cfg.long_press_time.count());
    TEST_ASSERT_EQUAL(0, cfg.extended_press_time.count());
    TEST_ASSERT_EQUAL(500'000, cfg.autorepeat_timeout.count());
    TEST_ASSERT_EQUAL(250'000, cfg.autorepeat_interval.count());
    TEST_ASSERT_EQUAL(10'000, cfg.poll_interval.count());
}

TEST_CASE("button::make with empty callback fails", "[idfxx][button]") {
    auto result = button::make({
        .pin = gpio_4,
        .callback = nullptr,
    });
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), result.error().value());
}

TEST_CASE("button::make with disconnected pin fails", "[idfxx][button]") {
    auto result = button::make({
        .pin = gpio::nc(),
        .callback = [](button::event_type) {},
    });
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), result.error().value());
}

TEST_CASE("button::make with extended press not beyond long press fails", "[idfxx][button]") {
    auto result = button::make({
        .pin = gpio_4,
        .long_press_time = std::chrono::milliseconds{1000},
        .extended_press_time = std::chrono::milliseconds{1000},
        .callback = [](button::event_type) {},
    });
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), result.error().value());
}

TEST_CASE("button::make succeeds with extended press beyond long press", "[idfxx][button][hw]") {
    auto result = button::make({
        .pin = gpio_4,
        .long_press_time = std::chrono::milliseconds{1000},
        .extended_press_time = std::chrono::milliseconds{5000},
        .callback = [](button::event_type) {},
    });
    TEST_ASSERT_TRUE(result.has_value());
}

TEST_CASE("button::make succeeds with valid config", "[idfxx][button][hw]") {
    auto result = button::make({
        .pin = gpio_4,
        .callback = [](button::event_type) {},
    });
    TEST_ASSERT_TRUE(result.has_value());
}

TEST_CASE("button move construction transfers ownership", "[idfxx][button][hw]") {
    auto result = button::make({
        .pin = gpio_4,
        .callback = [](button::event_type) {},
    });
    TEST_ASSERT_TRUE(result.has_value());

    button moved(std::move(*result));
    // Moved-to object should be valid (destructor runs cleanly)
}

TEST_CASE("button move assignment transfers ownership", "[idfxx][button][hw]") {
    auto r1 = button::make({
        .pin = gpio_4,
        .callback = [](button::event_type) {},
    });
    TEST_ASSERT_TRUE(r1.has_value());

    auto r2 = button::make({
        .pin = gpio_4,
        .callback = [](button::event_type) {},
    });
    TEST_ASSERT_TRUE(r2.has_value());

    // Move assignment should clean up target and transfer source
    *r1 = std::move(*r2);
}

TEST_CASE("button destructor cleanup", "[idfxx][button][hw]") {
    {
        auto result = button::make({
            .pin = gpio_4,
            .callback = [](button::event_type) {},
        });
        TEST_ASSERT_TRUE(result.has_value());
        // Button goes out of scope here and should be cleaned up
    }
    // If the destructor didn't work properly, we'd likely see issues in subsequent tests
}

// =============================================================================
// Pin already at the pressed level when the button is made
// =============================================================================

namespace {

// Records the events that a button reports, in order. The button calls the callback from the
// timer task, and the test reads the events from its own task.
struct event_log {
    std::array<button::event_type, 8> events{};
    std::atomic<size_t> count{0};

    void add(button::event_type event) {
        auto i = count.load();
        if (i < events.size()) {
            events[i] = event;
        }
        count.store(i + 1);
    }
};

// A failed assertion longjmps out of the test, and the test's own uninstall does not run.
// release_isr_service() runs after every test that installs the service.
bool& isr_service_installed() {
    static bool installed = false;
    return installed;
}

void release_isr_service() {
    if (isr_service_installed()) {
        isr_service_installed() = false;
        gpio::uninstall_isr_service();
    }
}

void install_isr_service() {
    idfxx::test::run_after_each_test(&release_isr_service);
    TEST_ASSERT_TRUE(gpio::try_install_isr_service().has_value());
    isr_service_installed() = true;
}

// Makes a button on a pin that its pulldown holds low, and records the events that the button
// reports in the first 300 ms. The button's long press time is 100 ms. With `pressed_level` low,
// the pin is pressed when the button is made. With `pressed_level` high, it is released.
void record_events_on_low_pin(button::mode mode, gpio::level pressed_level, event_log& log) {
    gpio pin = gpio_4;
    TEST_ASSERT_TRUE(pin.try_set_direction(gpio::mode::input).has_value());
    TEST_ASSERT_TRUE(pin.try_set_pull_mode(gpio::pull_mode::pulldown).has_value());
    vTaskDelay(pdMS_TO_TICKS(10));
    TEST_ASSERT_EQUAL(gpio::level::low, pin.get_level());

    auto btn = button::make({
        .pin = pin,
        .mode = mode,
        .pressed_level = pressed_level,
        .internal_pull = false,
        .long_press_time = std::chrono::milliseconds{100},
        .callback = [&log](button::event_type event) { log.add(event); },
    });
    TEST_ASSERT_TRUE(btn.has_value());
    vTaskDelay(pdMS_TO_TICKS(300));
}

void assert_pressed_then_long_press(const event_log& log) {
    TEST_ASSERT_EQUAL(2, log.count.load());
    TEST_ASSERT_EQUAL(button::event_type::pressed, log.events[0]);
    TEST_ASSERT_EQUAL(button::event_type::long_press, log.events[1]);
}

} // namespace

TEST_CASE("button in poll mode reports a press held when it is made", "[idfxx][button]") {
    event_log log;
    record_events_on_low_pin(button::mode::poll, gpio::level::low, log);
    assert_pressed_then_long_press(log);
}

TEST_CASE("button in interrupt mode reports a press held when it is made", "[idfxx][button]") {
    install_isr_service();
    event_log log;
    record_events_on_low_pin(button::mode::interrupt, gpio::level::low, log);
    assert_pressed_then_long_press(log);
}

TEST_CASE("button in interrupt mode reports nothing for a released pin", "[idfxx][button]") {
    install_isr_service();
    event_log log;
    record_events_on_low_pin(button::mode::interrupt, gpio::level::high, log);
    TEST_ASSERT_EQUAL(0, log.count.load());
}

TEST_CASE("button destruction waits for a running callback", "[idfxx][button]") {
    gpio pin = gpio_4;
    TEST_ASSERT_TRUE(pin.try_set_direction(gpio::mode::input).has_value());
    TEST_ASSERT_TRUE(pin.try_set_pull_mode(gpio::pull_mode::pulldown).has_value());
    vTaskDelay(pdMS_TO_TICKS(10));

    std::atomic<bool> started{false};
    std::atomic<bool> completed{false};
    {
        auto btn = button::make({
            .pin = pin,
            .mode = button::mode::poll,
            .pressed_level = gpio::level::low,
            .internal_pull = false,
            .callback =
                [&](button::event_type) {
                    started.store(true);
                    vTaskDelay(pdMS_TO_TICKS(100));
                    completed.store(true);
                },
        });
        TEST_ASSERT_TRUE(btn.has_value());
        for (int i = 0; i < 500 && !started.load(); ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    bool completed_first = completed.load();
    // Do not let the callback use the test's variables after they are gone
    vTaskDelay(pdMS_TO_TICKS(150));
    TEST_ASSERT_TRUE(started.load());
    TEST_ASSERT_TRUE(completed_first);
}

TEST_CASE("button can be destroyed from its own callback", "[idfxx][button]") {
    install_isr_service();
    gpio pin = gpio_4;
    TEST_ASSERT_TRUE(pin.try_set_direction(gpio::mode::input).has_value());
    TEST_ASSERT_TRUE(pin.try_set_pull_mode(gpio::pull_mode::pulldown).has_value());
    vTaskDelay(pdMS_TO_TICKS(10));

    for (auto mode : {button::mode::poll, button::mode::interrupt}) {
        auto count = std::make_shared<std::atomic<int>>(0);
        std::optional<button> btn;
        std::atomic<bool> ready{false};
        auto made = button::make({
            .pin = pin,
            .mode = mode,
            .pressed_level = gpio::level::low,
            .internal_pull = false,
            .long_press_time = std::chrono::milliseconds{50},
            .callback =
                [&, count](button::event_type) {
                    // The callback can run before the test has stored the button
                    while (!ready.load()) {
                        vTaskDelay(1);
                    }
                    btn.reset();
                    // The captures are still valid
                    count->fetch_add(1);
                },
        });
        TEST_ASSERT_TRUE(made.has_value());
        btn.emplace(std::move(*made));
        ready.store(true);
        vTaskDelay(pdMS_TO_TICKS(300));

        // The callback is released after it returns, and receives no more events
        TEST_ASSERT_FALSE(btn.has_value());
        TEST_ASSERT_EQUAL(1, count->load());
        TEST_ASSERT_EQUAL(1, count.use_count());
    }
}

// QEMU does not read back the level that a pin drives, so this test needs hardware.
TEST_CASE("button in interrupt mode made released reports a later press", "[idfxx][button][hw]") {
    install_isr_service();
    event_log log;
    gpio pin = gpio_4;
    TEST_ASSERT_TRUE(pin.try_set_direction(gpio::mode::input).has_value());
    TEST_ASSERT_TRUE(pin.try_set_pull_mode(gpio::pull_mode::pulldown).has_value());
    vTaskDelay(pdMS_TO_TICKS(10));

    // An assertion longjmps past destructors, so the test asserts only after the button is gone.
    bool made = false;
    size_t count_before_press = 0;
    {
        auto btn = button::make({
            .pin = pin,
            .mode = button::mode::interrupt,
            .pressed_level = gpio::level::high,
            .internal_pull = false,
            .callback = [&log](button::event_type event) { log.add(event); },
        });
        made = btn.has_value();
        vTaskDelay(pdMS_TO_TICKS(50));
        count_before_press = log.count.load();

        // Drive the pin from its own output to press and release the button.
        pin.set_level(gpio::level::low);
        TEST_ASSERT_TRUE(pin.try_set_direction(gpio::mode::input_output).has_value());
        pin.set_level(gpio::level::high);
        vTaskDelay(pdMS_TO_TICKS(150));
        pin.set_level(gpio::level::low);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    TEST_ASSERT_TRUE(pin.try_set_direction(gpio::mode::input).has_value());

    TEST_ASSERT_TRUE(made);
    TEST_ASSERT_EQUAL(0, count_before_press);
    TEST_ASSERT_EQUAL(3, log.count.load());
    TEST_ASSERT_EQUAL(button::event_type::pressed, log.events[0]);
    TEST_ASSERT_EQUAL(button::event_type::released, log.events[1]);
    TEST_ASSERT_EQUAL(button::event_type::clicked, log.events[2]);
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS

TEST_CASE("button constructor succeeds with valid config", "[idfxx][button][hw]") {
    button btn({
        .pin = gpio_4,
        .callback = [](button::event_type) {},
    });
    // If we get here without an exception, construction succeeded
}

#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

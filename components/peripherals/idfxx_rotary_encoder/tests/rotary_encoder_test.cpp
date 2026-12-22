// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx rotary_encoder
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include <idfxx/rotary_encoder>
#include <unity.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

using namespace idfxx;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// rotary_encoder::config is not default constructible (pins and callback must be set)
static_assert(!std::is_default_constructible_v<rotary_encoder::config>);

// rotary_encoder::config is move-only (the callback is move-only)
static_assert(std::is_move_constructible_v<rotary_encoder::config>);
static_assert(!std::is_copy_constructible_v<rotary_encoder::config>);

// rotary_encoder is not copyable
static_assert(!std::is_copy_constructible_v<rotary_encoder>);
static_assert(!std::is_copy_assignable_v<rotary_encoder>);

// rotary_encoder is move-only
static_assert(std::is_move_constructible_v<rotary_encoder>);
static_assert(std::is_move_assignable_v<rotary_encoder>);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// These require a real rotary encoder connected to GPIO pins.
// =============================================================================

TEST_CASE("rotary_encoder::config default values", "[idfxx][rotary_encoder]") {
    rotary_encoder::config cfg{
        .pin_a = gpio_4,
        .pin_b = gpio_5,
        .callback = [](int32_t) {},
    };

    TEST_ASSERT_TRUE(cfg.pin_a == gpio_4);
    TEST_ASSERT_TRUE(cfg.pin_b == gpio_5);
    TEST_ASSERT_TRUE(cfg.encoder_pins_pull_mode.has_value());
    TEST_ASSERT_EQUAL(gpio::pull_mode::pullup, *cfg.encoder_pins_pull_mode);
    TEST_ASSERT_EQUAL(200, cfg.acceleration_threshold.count());
    TEST_ASSERT_EQUAL(4, cfg.acceleration_cap.count());
    TEST_ASSERT_EQUAL(1'000, cfg.polling_interval.count());
}

TEST_CASE("rotary_encoder::make with empty callback fails", "[idfxx][rotary_encoder]") {
    auto result = rotary_encoder::make({
        .pin_a = gpio_4,
        .pin_b = gpio_5,
        .callback = nullptr,
    });
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), result.error().value());
}

TEST_CASE("rotary_encoder::make with disconnected pin_a fails", "[idfxx][rotary_encoder]") {
    auto result = rotary_encoder::make({
        .pin_a = gpio::nc(),
        .pin_b = gpio_5,
        .callback = [](int32_t) {},
    });
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), result.error().value());
}

TEST_CASE("rotary_encoder::make with disconnected pin_b fails", "[idfxx][rotary_encoder]") {
    auto result = rotary_encoder::make({
        .pin_a = gpio_4,
        .pin_b = gpio::nc(),
        .callback = [](int32_t) {},
    });
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), result.error().value());
}

TEST_CASE("rotary_encoder::make succeeds with valid config", "[idfxx][rotary_encoder][hw]") {
    auto result = rotary_encoder::make({
        .pin_a = gpio_4,
        .pin_b = gpio_5,
        .callback = [](int32_t) {},
    });
    TEST_ASSERT_TRUE(result.has_value());
}

TEST_CASE("rotary_encoder enable/disable acceleration", "[idfxx][rotary_encoder][hw]") {
    auto result = rotary_encoder::make({
        .pin_a = gpio_4,
        .pin_b = gpio_5,
        .callback = [](int32_t) {},
    });
    TEST_ASSERT_TRUE(result.has_value());

    result->enable_acceleration(10);
    result->disable_acceleration();
}

TEST_CASE("rotary_encoder move construction transfers ownership", "[idfxx][rotary_encoder][hw]") {
    auto result = rotary_encoder::make({
        .pin_a = gpio_4,
        .pin_b = gpio_5,
        .callback = [](int32_t) {},
    });
    TEST_ASSERT_TRUE(result.has_value());

    rotary_encoder moved(std::move(*result));

    // Moved-to object should work
    moved.enable_acceleration(10);
    moved.disable_acceleration();
}

TEST_CASE("rotary_encoder move assignment transfers ownership", "[idfxx][rotary_encoder][hw]") {
    auto r1 = rotary_encoder::make({
        .pin_a = gpio_4,
        .pin_b = gpio_5,
        .callback = [](int32_t) {},
    });
    TEST_ASSERT_TRUE(r1.has_value());

    auto r2 = rotary_encoder::make({
        .pin_a = gpio_4,
        .pin_b = gpio_5,
        .callback = [](int32_t) {},
    });
    TEST_ASSERT_TRUE(r2.has_value());

    // Move assignment should clean up target and transfer source
    *r1 = std::move(*r2);

    // r1 should work (has r2's encoder now)
    r1->enable_acceleration(10);
    r1->disable_acceleration();
}

TEST_CASE("rotary_encoder destructor cleanup", "[idfxx][rotary_encoder][hw]") {
    {
        auto result = rotary_encoder::make({
            .pin_a = gpio_4,
            .pin_b = gpio_5,
            .callback = [](int32_t) {},
        });
        TEST_ASSERT_TRUE(result.has_value());
        // Encoder goes out of scope here and should be cleaned up
    }
    // If the destructor didn't work properly, we'd likely see issues in subsequent tests
}

namespace {

// Turns an encoder on gpio_4 and gpio_5 by one full step. The pull resistors set the levels. Nothing
// must be connected to the pins. QEMU reads a pulled-up pin as low, so this needs hardware.
void turn_one_step() {
    auto set_levels = [](bool a, bool b) {
        auto pull = [](bool high) {
            return high ? gpio::pull_mode::pullup : gpio::pull_mode::pulldown;
        };
        gpio pin_a = gpio_4;
        gpio pin_b = gpio_5;
        TEST_ASSERT_TRUE(pin_a.try_set_pull_mode(pull(a)).has_value());
        TEST_ASSERT_TRUE(pin_b.try_set_pull_mode(pull(b)).has_value());
        vTaskDelay(pdMS_TO_TICKS(30));
    };
    set_levels(true, true);
    set_levels(true, false);
    set_levels(false, false);
    set_levels(false, true);
    set_levels(true, true);
}

} // namespace

TEST_CASE("rotary_encoder destruction waits for a running callback", "[idfxx][rotary_encoder][hw]") {
    std::atomic<bool> started{false};
    std::atomic<bool> completed{false};
    {
        auto encoder = rotary_encoder::make({
            .pin_a = gpio_4,
            .pin_b = gpio_5,
            .encoder_pins_pull_mode = std::nullopt,
            .callback =
                [&](int32_t) {
                    started.store(true);
                    vTaskDelay(pdMS_TO_TICKS(200));
                    completed.store(true);
                },
        });
        TEST_ASSERT_TRUE(encoder.has_value());
        turn_one_step();
    }
    bool completed_first = completed.load();
    // Do not let the callback use the test's variables after they are gone
    vTaskDelay(pdMS_TO_TICKS(250));
    TEST_ASSERT_TRUE(started.load());
    TEST_ASSERT_TRUE(completed_first);
}

TEST_CASE("rotary_encoder can be destroyed from its own callback", "[idfxx][rotary_encoder][hw]") {
    auto count = std::make_shared<std::atomic<int>>(0);
    std::optional<rotary_encoder> encoder;
    auto made = rotary_encoder::make({
        .pin_a = gpio_4,
        .pin_b = gpio_5,
        .encoder_pins_pull_mode = std::nullopt,
        .callback =
            [&encoder, count](int32_t) {
                encoder.reset();
                // The captures are still valid
                count->fetch_add(1);
            },
    });
    TEST_ASSERT_TRUE(made.has_value());
    encoder.emplace(std::move(*made));
    turn_one_step();
    turn_one_step();

    // The callback is released after it returns, and does not run again
    TEST_ASSERT_FALSE(encoder.has_value());
    TEST_ASSERT_EQUAL(1, count->load());
    TEST_ASSERT_EQUAL(1, count.use_count());
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS

TEST_CASE("rotary_encoder constructor succeeds with valid config", "[idfxx][rotary_encoder][hw]") {
    rotary_encoder enc({
        .pin_a = gpio_4,
        .pin_b = gpio_5,
        .callback = [](int32_t) {},
    });
    // If we get here without an exception, construction succeeded
}

#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

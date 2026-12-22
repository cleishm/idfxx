// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx::i2c::master_bus
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "bus_timing.hpp"
#include "idfxx/i2c/master"
#include "test_cleanup.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <concepts>
#include <cstdint>
#include <freertos/FreeRTOS.h>
#include <functional>
#include <idfxx/chrono>
#include <limits>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unity.h>
#include <utility>
#include <vector>

using namespace idfxx::i2c;
using namespace quanta::frequency_literals;

// SDA/SCL pins used by the bus-creation tests. Any two free pins work. The
// ESP32-C2 only has GPIO 0-20, so it uses a lower SDA pin than the default 21.
#ifdef CONFIG_IDF_TARGET_ESP32C2
inline constexpr auto TEST_SDA = idfxx::gpio_4;
#else
inline constexpr auto TEST_SDA = idfxx::gpio_21;
#endif
inline constexpr auto TEST_SCL = idfxx::gpio_9;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// master_bus is not default constructible
static_assert(!std::is_default_constructible_v<master_bus>);

// master_bus is non-copyable
static_assert(!std::is_copy_constructible_v<master_bus>);
static_assert(!std::is_copy_assignable_v<master_bus>);

// master_bus is move-only
static_assert(std::is_move_constructible_v<master_bus>);
static_assert(std::is_move_assignable_v<master_bus>);

// master_bus::config is an aggregate. sda, scl and frequency have no defaults
static_assert(std::is_aggregate_v<master_bus::config>);
static_assert(!std::is_default_constructible_v<master_bus::config>);

// Verify port enum values
static_assert(static_cast<int>(port::i2c0) == 0);
static_assert(std::to_underlying(port::i2c0) == 0);
#if SOC_HP_I2C_NUM >= 2
static_assert(static_cast<int>(port::i2c1) == 1);
static_assert(std::to_underlying(port::i2c1) == 1);
#endif
#if SOC_LP_I2C_NUM >= 1
static_assert(static_cast<int>(port::lp_i2c0) == 2);
static_assert(std::to_underlying(port::lp_i2c0) == 2);
#endif

// DEFAULT_TIMEOUT is accessible
static_assert(DEFAULT_TIMEOUT == std::chrono::milliseconds(50));

// master_bus satisfies TimedLockable
template<typename B>
concept timed_lockable = requires(const B& b) {
    b.lock();
    { b.try_lock() } -> std::same_as<bool>;
    { b.try_lock_for(std::chrono::milliseconds(10)) } -> std::same_as<bool>;
    { b.try_lock_until(std::chrono::steady_clock::now()) } -> std::same_as<bool>;
    b.unlock();
};
static_assert(timed_lockable<master_bus>);

// Transfers are always synchronous: there is no transfer queue to configure or wait for
template<typename C>
concept has_trans_queue_depth = requires(C& c) { c.trans_queue_depth; };
static_assert(!has_trans_queue_depth<master_bus::config>);

template<typename B>
concept has_try_wait_all_done = requires(B& b) { b.try_wait_all_done(std::chrono::milliseconds(10)); };
template<typename B>
concept has_wait_all_done = requires(B& b) { b.wait_all_done(std::chrono::milliseconds(10)); };
static_assert(!has_try_wait_all_done<master_bus>);
static_assert(!has_wait_all_done<master_bus>);

// scan_devices returns addresses of the same type that the other address parameters take
static_assert(std::is_same_v<decltype(std::declval<const master_bus&>().scan_devices()), std::vector<uint16_t>>);
static_assert(std::is_same_v<
              decltype(std::declval<const master_bus&>().scan_devices(std::chrono::milliseconds(10))),
              std::vector<uint16_t>>);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

namespace {

// Returns the error of a result, or an empty error_code on success. The result is taken by value, so a bus that was
// unexpectedly created goes out of scope before anything is asserted.
template<typename R>
std::error_code error_of(R result) {
    return result.has_value() ? std::error_code{} : result.error();
}

// A failed assertion longjmps out of the test, and destructors do not run. The bus is held here
// instead, and release_held() runs after every test, so that a failed test does not leave i2c0
// allocated for the tests after it.
std::optional<idfxx::result<master_bus>>& held_bus() {
    static std::optional<idfxx::result<master_bus>> bus;
    return bus;
}

void release_held() {
    held_bus().reset();
}

// Holds the result of creating a bus until the test ends, and returns it.
idfxx::result<master_bus>& hold_bus(idfxx::result<master_bus> bus) {
    idfxx::test::run_after_each_test(&release_held);
    return held_bus().emplace(std::move(bus));
}

} // namespace

TEST_CASE("master_bus::make with null GPIO returns error", "[idfxx][i2c][master_bus]") {
    auto ec = error_of(master_bus::make(port::i2c0, idfxx::gpio::nc(), idfxx::gpio::nc(), 100_kHz));
    TEST_ASSERT_TRUE_MESSAGE(static_cast<bool>(ec), "Bus with unconnected pins was created");
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), ec.value());
}

TEST_CASE("master_bus::make with config and null GPIO returns error", "[idfxx][i2c][master_bus]") {
    auto ec = error_of(master_bus::make(port::i2c0, {
        .sda = idfxx::gpio::nc(),
        .scl = idfxx::gpio::nc(),
        .frequency = 100_kHz,
    }));
    TEST_ASSERT_TRUE_MESSAGE(static_cast<bool>(ec), "Bus with unconnected pins was created");
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), ec.value());
}

TEST_CASE("master_bus::make with config and zero frequency returns error", "[idfxx][i2c][master_bus]") {
    auto ec = error_of(master_bus::make(port::i2c0, {
        .sda = TEST_SDA,
        .scl = TEST_SCL,
        .frequency = 0_Hz,
    }));
    TEST_ASSERT_TRUE_MESSAGE(static_cast<bool>(ec), "Bus with zero frequency was created");
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), ec.value());
}

TEST_CASE("master_bus::make rejects a frequency that is negative or too large", "[idfxx][i2c][master_bus]") {
    for (auto frequency : {quanta::frequency::hertz{-1}, quanta::frequency::hertz{int64_t{1} << 32}}) {
        auto ec = error_of(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, frequency));
        TEST_ASSERT_TRUE_MESSAGE(ec == idfxx::errc::invalid_arg, ec.message().c_str());
    }
}

TEST_CASE("master_bus::make checks the range of glitch_ignore_cnt", "[idfxx][i2c][master_bus]") {
#if CONFIG_IDF_TARGET_ESP32
    constexpr uint8_t max = 7;
#else
    constexpr uint8_t max = 15;
#endif
    auto make_with = [](uint8_t count) {
        return error_of(master_bus::make(port::i2c0, {
            .sda = TEST_SDA,
            .scl = TEST_SCL,
            .frequency = 100_kHz,
            .glitch_ignore_cnt = count,
        }));
    };
    auto accepted = make_with(max);
    TEST_ASSERT_FALSE_MESSAGE(static_cast<bool>(accepted), accepted.message().c_str());
    auto rejected = make_with(max + 1);
    TEST_ASSERT_TRUE_MESSAGE(rejected == idfxx::errc::invalid_arg, rejected.message().c_str());
}

TEST_CASE("master_bus::make with config succeeds", "[idfxx][i2c][master_bus]") {
    bool created = false;
    quanta::frequency::hertz frequency{0};
    {
        auto& result = hold_bus(master_bus::make(port::i2c0, {
            .sda = TEST_SDA,
            .scl = TEST_SCL,
            .frequency = 400_kHz,
        }));
        if (result.has_value()) {
            created = true;
            frequency = result->frequency();
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus with config");
    TEST_ASSERT_EQUAL(400000, frequency.count());
}

TEST_CASE("master_bus::make with config custom settings succeeds", "[idfxx][i2c][master_bus]") {
    bool created = false;
    quanta::frequency::hertz frequency{0};
    {
        auto& result = hold_bus(master_bus::make(port::i2c0, {
            .sda = TEST_SDA,
            .scl = TEST_SCL,
            .frequency = 100_kHz,
            .glitch_ignore_cnt = 5,
            .enable_internal_pullup = false,
        }));
        if (result.has_value()) {
            created = true;
            frequency = result->frequency();
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus with custom config");
    TEST_ASSERT_EQUAL(100000, frequency.count());
}

TEST_CASE("master_bus::make rejects a high interrupt level and leaves the port free", "[idfxx][i2c][master_bus]") {
    for (auto level : {idfxx::intr_level::level_4, idfxx::intr_level::nmi}) {
        auto ec = error_of(master_bus::make(port::i2c0, {
            .sda = TEST_SDA,
            .scl = TEST_SCL,
            .frequency = 100_kHz,
            .intr_level = level,
        }));
        TEST_ASSERT_TRUE_MESSAGE(ec == idfxx::errc::invalid_arg, ec.message().c_str());
    }

    auto& bus = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
    TEST_ASSERT_TRUE_MESSAGE(bus.has_value(), "The rejected configuration kept the port");
}

TEST_CASE("master_bus::make accepts the low and medium interrupt levels", "[idfxx][i2c][master_bus]") {
    for (auto level : {idfxx::intr_level::level_1, idfxx::intr_level::level_2, idfxx::intr_level::level_3}) {
        auto ec = error_of(master_bus::make(port::i2c0, {
            .sda = TEST_SDA,
            .scl = TEST_SCL,
            .frequency = 100_kHz,
            .intr_level = level,
        }));
        TEST_ASSERT_FALSE_MESSAGE(static_cast<bool>(ec), ec.message().c_str());
    }
}

TEST_CASE("master_bus::make on a port already in use fails with invalid_state", "[idfxx][i2c][master_bus]") {
    // The driver's error passes through rather than being reported as invalid_arg
    bool created = false;
    std::error_code ec;
    {
        auto& first = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (first.has_value()) {
            created = true;
            auto second = master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz);
            if (!second.has_value()) {
                ec = second.error();
            }
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    TEST_ASSERT_TRUE_MESSAGE(static_cast<bool>(ec), "Second bus on the same port was created");
    TEST_ASSERT_TRUE_MESSAGE(ec == idfxx::errc::invalid_state, ec.message().c_str());
}

TEST_CASE("master_bus scan_devices returns vector", "[idfxx][i2c][master_bus]") {
    bool created = false;
    size_t count = 0;
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (bus_result.has_value()) {
            created = true;
            // Scan for devices (may return empty if no devices connected)
            count = bus_result->scan_devices().size();
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus - check GPIO pins are valid for your hardware");
    TEST_ASSERT_TRUE(count <= 120); // Valid I2C addresses: 0x08-0x77
}

TEST_CASE("master_bus try_probe with invalid address returns error", "[idfxx][i2c][master_bus]") {
    bool created = false;
    bool probed = false;
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (bus_result.has_value()) {
            created = true;
            // Address 0x00 is reserved, so probing it should fail
            probed = bus_result->try_probe(0x00).has_value();
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    TEST_ASSERT_FALSE(probed);
}

TEST_CASE("master_bus try_probe of an absent device fails with not_found", "[idfxx][i2c][master_bus][hw]") {
    // Needs a real bus with pull-ups: QEMU's I2C model times out the probe on the bus instead of NACKing it
    bool created = false;
    std::error_code ec;
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (bus_result.has_value()) {
            created = true;
            auto probe_result = bus_result->try_probe(0x50);
            if (!probe_result.has_value()) {
                ec = probe_result.error();
            }
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    TEST_ASSERT_TRUE_MESSAGE(static_cast<bool>(ec), "Probe of an absent device succeeded");
    TEST_ASSERT_TRUE_MESSAGE(ec == idfxx::errc::not_found, ec.message().c_str());
}

TEST_CASE("master_bus try_probe fails with timeout while another task holds the bus", "[idfxx][i2c][master_bus]") {
    bool created = false;
    std::error_code ec;
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (bus_result.has_value()) {
            created = true;
            auto& bus = *bus_result;
            std::lock_guard<master_bus> hold(bus);
            std::thread contender([&]() {
                auto probe_result = bus.try_probe(0x50, std::chrono::milliseconds(10));
                if (!probe_result.has_value()) {
                    ec = probe_result.error();
                }
            });
            contender.join();
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    TEST_ASSERT_TRUE_MESSAGE(ec == idfxx::errc::timeout, ec.message().c_str());
}

TEST_CASE("master_bus is lockable", "[idfxx][i2c][master_bus]") {
    bool created = false;
    bool owned = false;
    bool timed_owned = false;
    bool deadline_owned = false;
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (bus_result.has_value()) {
            created = true;
            auto& bus = *bus_result;

            // Verify lock/unlock methods exist and work
            bus.lock();
            bus.unlock();

            // Verify try_lock exists
            if (bus.try_lock()) {
                bus.unlock();
            }

            // Verify works with std::lock_guard
            {
                std::lock_guard<master_bus> lock(bus);
            }

            // Verify works with std::unique_lock
            {
                std::unique_lock<master_bus> lock(bus);
                owned = lock.owns_lock();
            }

            // Verify the timed forms
            {
                std::unique_lock<master_bus> lock(bus, std::chrono::milliseconds(10));
                timed_owned = lock.owns_lock();
            }
            {
                std::unique_lock<master_bus> lock(bus, std::chrono::steady_clock::now() + std::chrono::milliseconds(10));
                deadline_owned = lock.owns_lock();
            }
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    TEST_ASSERT_TRUE(owned);
    TEST_ASSERT_TRUE(timed_owned);
    TEST_ASSERT_TRUE(deadline_owned);
}

TEST_CASE("master_bus try_lock_for times out while another task holds the bus", "[idfxx][i2c][master_bus]") {
    bool created = false;
    bool acquired = true;
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (bus_result.has_value()) {
            created = true;
            auto& bus = *bus_result;
            std::lock_guard<master_bus> hold(bus);
            std::thread contender([&]() {
                acquired = bus.try_lock_for(std::chrono::milliseconds(10));
                if (acquired) {
                    bus.unlock();
                }
            });
            contender.join();
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    TEST_ASSERT_FALSE(acquired);
}

namespace {

// The result of a call that another task makes while this task holds the bus.
struct contention {
    bool created = false;
    bool acquired = true;
    std::chrono::microseconds elapsed{};
};

// Holds the bus while another task calls attempt, and measures how long the call takes.
contention contend(const std::function<bool(master_bus&)>& attempt) {
    contention result;
    auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
    if (!bus_result.has_value()) {
        return result;
    }
    result.created = true;
    auto& bus = *bus_result;
    std::lock_guard<master_bus> hold(bus);
    std::thread contender([&]() {
        const auto start = std::chrono::steady_clock::now();
        result.acquired = attempt(bus);
        if (result.acquired) {
            bus.unlock();
        }
        result.elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
    });
    contender.join();
    return result;
}

} // namespace

TEST_CASE("master_bus try_lock_until with a past tick_clock deadline returns at once", "[idfxx][i2c][master_bus]") {
    auto r = contend([](master_bus& bus) {
        return bus.try_lock_until(idfxx::chrono::tick_clock::now() - idfxx::chrono::tick_clock::duration{5});
    });
    TEST_ASSERT_TRUE_MESSAGE(r.created, "Failed to create I2C bus");
    TEST_ASSERT_FALSE(r.acquired);
    TEST_ASSERT_LESS_OR_EQUAL_INT32(at_once_us, to_us(r.elapsed));
}

TEST_CASE("master_bus try_lock_until with a past steady_clock deadline returns at once", "[idfxx][i2c][master_bus]") {
    auto r = contend([](master_bus& bus) {
        return bus.try_lock_until(std::chrono::steady_clock::now() - std::chrono::milliseconds(100));
    });
    TEST_ASSERT_TRUE_MESSAGE(r.created, "Failed to create I2C bus");
    TEST_ASSERT_FALSE(r.acquired);
    TEST_ASSERT_LESS_OR_EQUAL_INT32(at_once_us, to_us(r.elapsed));
}

TEST_CASE("master_bus try_lock_until the earliest time point returns at once", "[idfxx][i2c][master_bus]") {
    auto r = contend([](master_bus& bus) { return bus.try_lock_until(std::chrono::steady_clock::time_point::min()); });
    TEST_ASSERT_TRUE_MESSAGE(r.created, "Failed to create I2C bus");
    TEST_ASSERT_FALSE(r.acquired);
    TEST_ASSERT_LESS_OR_EQUAL_INT32(at_once_us, to_us(r.elapsed));
}

TEST_CASE("master_bus try_lock_for with a negative timeout returns at once", "[idfxx][i2c][master_bus]") {
    auto r = contend([](master_bus& bus) { return bus.try_lock_for(std::chrono::milliseconds(-10)); });
    TEST_ASSERT_TRUE_MESSAGE(r.created, "Failed to create I2C bus");
    TEST_ASSERT_FALSE(r.acquired);
    TEST_ASSERT_LESS_OR_EQUAL_INT32(at_once_us, to_us(r.elapsed));
}

TEST_CASE("master_bus try_lock_for with a positive timeout waits for it", "[idfxx][i2c][master_bus]") {
    auto r = contend([](master_bus& bus) { return bus.try_lock_for(std::chrono::milliseconds(50)); });
    TEST_ASSERT_TRUE_MESSAGE(r.created, "Failed to create I2C bus");
    TEST_ASSERT_FALSE(r.acquired);
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(50000, to_us(r.elapsed));
    TEST_ASSERT_LESS_THAN_INT32(1000000, to_us(r.elapsed));
}

TEST_CASE("master_bus try_lock_for a timeout shorter than a tick waits for it", "[idfxx][i2c][master_bus]") {
    auto r = contend([](master_bus& bus) { return bus.try_lock_for(std::chrono::microseconds(500)); });
    TEST_ASSERT_TRUE_MESSAGE(r.created, "Failed to create I2C bus");
    TEST_ASSERT_FALSE(r.acquired);
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(500, to_us(r.elapsed));
}

TEST_CASE("master_bus try_lock_until a deadline within a tick waits until the deadline", "[idfxx][i2c][master_bus]") {
    bool waited = false;
    auto r = contend([&](master_bus& bus) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(8);
        const bool acquired = bus.try_lock_until(deadline);
        waited = std::chrono::steady_clock::now() >= deadline;
        return acquired;
    });
    TEST_ASSERT_TRUE_MESSAGE(r.created, "Failed to create I2C bus");
    TEST_ASSERT_FALSE(r.acquired);
    TEST_ASSERT_TRUE(waited);
}

TEST_CASE("master_bus lock is recursive and releases for other tasks", "[idfxx][i2c][master_bus]") {
    bool created = false;
    bool nested = false;
    bool blocked = true;
    bool acquired = false;
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (bus_result.has_value()) {
            created = true;
            auto& bus = *bus_result;
            bus.lock();
            nested = bus.try_lock_for(std::chrono::milliseconds(10));
            std::thread first([&]() { blocked = !bus.try_lock_for(std::chrono::milliseconds(10)); });
            first.join();
            if (nested) {
                bus.unlock();
            }
            bus.unlock();
            std::thread second([&]() {
                acquired = bus.try_lock_for(std::chrono::milliseconds(100));
                if (acquired) {
                    bus.unlock();
                }
            });
            second.join();
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    TEST_ASSERT_TRUE(nested);
    TEST_ASSERT_TRUE(blocked);
    TEST_ASSERT_TRUE(acquired);
}

namespace {

// The result of a call that this task makes while another task holds the bus.
struct held_call {
    bool created = false;
    std::error_code ec;
    std::chrono::microseconds elapsed{};
};

// Holds the bus in another task for the given time while this task calls attempt, and measures
// how long the call takes. The other task takes the bus before the call starts.
held_call call_while_held(std::chrono::milliseconds hold, const std::function<idfxx::result<void>(master_bus&)>& attempt) {
    held_call result;
    auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
    if (!bus_result.has_value()) {
        return result;
    }
    result.created = true;
    auto& bus = *bus_result;
    result.elapsed = time_while_held(bus, hold, [&]() { result.ec = error_of(attempt(bus)); });
    return result;
}

} // namespace

TEST_CASE("master_bus try_probe that times out waiting for the bus returns after its timeout", "[idfxx][i2c][master_bus]") {
    auto r = call_while_held(std::chrono::milliseconds(400), [](master_bus& bus) {
        return bus.try_probe(0x50, std::chrono::milliseconds(50));
    });
    TEST_ASSERT_TRUE_MESSAGE(r.created, "Failed to create I2C bus");
    TEST_ASSERT_TRUE_MESSAGE(r.ec == idfxx::errc::timeout, r.ec.message().c_str());
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(50000, to_us(r.elapsed));
    // The probe does not start after the other task releases the bus
    TEST_ASSERT_LESS_THAN_INT32(300000, to_us(r.elapsed));
}

TEST_CASE("master_bus try_probe timeout covers the wait for the bus", "[idfxx][i2c][master_bus]") {
    // The probe gets the time that is left after the wait for the bus. QEMU's I2C model times out the probe on the
    // bus, so the probe lasts until the timeout. A real bus can answer earlier.
    auto r = call_while_held(std::chrono::milliseconds(200), [](master_bus& bus) {
        return bus.try_probe(0x50, std::chrono::milliseconds(400));
    });
    TEST_ASSERT_TRUE_MESSAGE(r.created, "Failed to create I2C bus");
    TEST_ASSERT_TRUE_MESSAGE(static_cast<bool>(r.ec), "Probe of an absent device succeeded");
    if (r.ec == idfxx::errc::timeout) {
        TEST_ASSERT_GREATER_OR_EQUAL_INT32(400000, to_us(r.elapsed));
    }
    TEST_ASSERT_LESS_OR_EQUAL_INT32(400000 + after_timeout_us, to_us(r.elapsed));
}

TEST_CASE("master_bus try_probe that times out on the bus lasts at least its timeout", "[idfxx][i2c][master_bus]") {
    // QEMU's I2C model times out every probe on the bus. A real bus without a device answers with a NACK.
    // 15 ms is not a whole number of ticks at 100 Hz.
    bool created = false;
    int32_t shortest_timeout_us = INT32_MAX;
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (bus_result.has_value()) {
            created = true;
            for (int i = 0; i < 5; ++i) {
                const auto start = std::chrono::steady_clock::now();
                auto ec = error_of(bus_result->try_probe(0x50, std::chrono::milliseconds(15)));
                const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
                if (ec == idfxx::errc::timeout) {
                    shortest_timeout_us = std::min(shortest_timeout_us, to_us(elapsed));
                }
            }
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    if (shortest_timeout_us != INT32_MAX) {
        TEST_ASSERT_GREATER_OR_EQUAL_INT32(15000, shortest_timeout_us);
    }
}

TEST_CASE("master_bus try_probe with a zero or negative timeout fails at once", "[idfxx][i2c][master_bus]") {
    bool created = false;
    std::error_code zero_ec, negative_ec, negative_double_ec, nan_ec;
    std::chrono::microseconds elapsed{};
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (bus_result.has_value()) {
            created = true;
            auto& bus = *bus_result;
            const auto start = std::chrono::steady_clock::now();
            zero_ec = error_of(bus.try_probe(0x50, std::chrono::milliseconds(0)));
            negative_ec = error_of(bus.try_probe(0x50, std::chrono::milliseconds(-10)));
            negative_double_ec = error_of(bus.try_probe(0x50, std::chrono::duration<double>(-1.0)));
            nan_ec = error_of(bus.try_probe(0x50, std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN())));
            elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    TEST_ASSERT_TRUE_MESSAGE(zero_ec == idfxx::errc::timeout, zero_ec.message().c_str());
    TEST_ASSERT_TRUE_MESSAGE(negative_ec == idfxx::errc::timeout, negative_ec.message().c_str());
    TEST_ASSERT_TRUE_MESSAGE(negative_double_ec == idfxx::errc::timeout, negative_double_ec.message().c_str());
    TEST_ASSERT_TRUE_MESSAGE(nan_ec == idfxx::errc::timeout, nan_ec.message().c_str());
    TEST_ASSERT_LESS_OR_EQUAL_INT32(at_once_us, to_us(elapsed));
}

TEST_CASE("master_bus try_probe with a negative timeout while another task holds the bus fails at once", "[idfxx][i2c][master_bus]") {
    auto r = call_while_held(std::chrono::milliseconds(300), [](master_bus& bus) {
        return bus.try_probe(0x50, std::chrono::milliseconds(-10));
    });
    TEST_ASSERT_TRUE_MESSAGE(r.created, "Failed to create I2C bus");
    TEST_ASSERT_TRUE_MESSAGE(r.ec == idfxx::errc::timeout, r.ec.message().c_str());
    TEST_ASSERT_LESS_OR_EQUAL_INT32(at_once_us, to_us(r.elapsed));
}

TEST_CASE("master_bus scan_devices with a negative timeout returns at once", "[idfxx][i2c][master_bus]") {
    bool created = false;
    size_t count = 1;
    std::chrono::microseconds elapsed{};
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (bus_result.has_value()) {
            created = true;
            const auto start = std::chrono::steady_clock::now();
            count = bus_result->scan_devices(std::chrono::milliseconds(-1)).size();
            elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    TEST_ASSERT_EQUAL(0, count);
    TEST_ASSERT_LESS_OR_EQUAL_INT32(at_once_us, to_us(elapsed));
}

TEST_CASE("master_bus try_probe with a huge timeout on a free bus returns", "[idfxx][i2c][master_bus][hw]") {
    // Needs a real bus with pull-ups: QEMU's I2C model times out the probe on the bus, and a probe without a limit
    // never times out
    bool created = false;
    std::error_code hours_ec, double_ec;
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (bus_result.has_value()) {
            created = true;
            hours_ec = error_of(bus_result->try_probe(0x50, std::chrono::hours::max()));
            double_ec = error_of(bus_result->try_probe(0x50, std::chrono::duration<double>(1e300)));
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    TEST_ASSERT_TRUE_MESSAGE(hours_ec == idfxx::errc::not_found, hours_ec.message().c_str());
    TEST_ASSERT_TRUE_MESSAGE(double_ec == idfxx::errc::not_found, double_ec.message().c_str());
}

TEST_CASE("master_bus frequency accessor works", "[idfxx][i2c][master_bus]") {
    bool created = false;
    quanta::frequency::hertz frequency{0};
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 400_kHz));
        if (bus_result.has_value()) {
            created = true;
            frequency = bus_result->frequency();
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    TEST_ASSERT_EQUAL(400000, frequency.count());
}

TEST_CASE("master_bus port accessor works", "[idfxx][i2c][master_bus]") {
    bool created = false;
    port bus_port = static_cast<port>(-1);
    {
        auto& bus_result = hold_bus(master_bus::make(port::i2c0, TEST_SDA, TEST_SCL, 100_kHz));
        if (bus_result.has_value()) {
            created = true;
            bus_port = bus_result->port();
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(created, "Failed to create I2C bus");
    TEST_ASSERT_EQUAL(port::i2c0, bus_port);
    TEST_ASSERT_EQUAL(std::to_underlying(port::i2c0), std::to_underlying(bus_port));
}

// =============================================================================
// to_string tests
// =============================================================================

TEST_CASE("to_string(port) outputs correct names", "[idfxx][i2c][master_bus]") {
    auto s = idfxx::to_string(port::i2c0);
    TEST_ASSERT_EQUAL_STRING("I2C0", s.c_str());
#if SOC_HP_I2C_NUM >= 2
    s = idfxx::to_string(port::i2c1);
    TEST_ASSERT_EQUAL_STRING("I2C1", s.c_str());
#endif
#if SOC_LP_I2C_NUM >= 1
    s = idfxx::to_string(port::lp_i2c0);
    TEST_ASSERT_EQUAL_STRING("LP_I2C0", s.c_str());
#endif
}

TEST_CASE("to_string(port) handles unknown values", "[idfxx][i2c][master_bus]") {
    auto unknown = static_cast<port>(99);
    auto s = idfxx::to_string(unknown);
    TEST_ASSERT_EQUAL_STRING("unknown(99)", s.c_str());
}

// =============================================================================
// Formatter tests
// =============================================================================

#ifdef CONFIG_IDFXX_STD_FORMAT
static_assert(std::formattable<port, char>);

TEST_CASE("i2c::port formatter outputs correct names", "[idfxx][i2c][master_bus]") {
    auto s = std::format("{}", port::i2c0);
    TEST_ASSERT_EQUAL_STRING("I2C0", s.c_str());
#if SOC_HP_I2C_NUM >= 2
    s = std::format("{}", port::i2c1);
    TEST_ASSERT_EQUAL_STRING("I2C1", s.c_str());
#endif
#if SOC_LP_I2C_NUM >= 1
    s = std::format("{}", port::lp_i2c0);
    TEST_ASSERT_EQUAL_STRING("LP_I2C0", s.c_str());
#endif
}

TEST_CASE("i2c::port formatter handles unknown values", "[idfxx][i2c][master_bus]") {
    auto unknown = static_cast<port>(99);
    auto s = std::format("{}", unknown);
    TEST_ASSERT_EQUAL_STRING("unknown(99)", s.c_str());
}
#endif // CONFIG_IDFXX_STD_FORMAT

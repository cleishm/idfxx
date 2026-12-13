// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Timing helpers shared by the idfxx_i2c tests.

#pragma once

#include "idfxx/i2c/master"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <freertos/FreeRTOS.h>
#include <mutex>
#include <thread>

namespace {

// Holds the bus in another task for the given time while this task calls attempt, and returns
// how long the call takes. The other task takes the bus before the call starts.
template<typename F>
std::chrono::microseconds time_while_held(idfxx::i2c::master_bus& bus, std::chrono::milliseconds hold, F&& attempt) {
    std::atomic<bool> held = false;
    std::thread holder([&]() {
        std::lock_guard<idfxx::i2c::master_bus> lock(bus);
        held = true;
        std::this_thread::sleep_for(hold);
    });
    while (!held) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto start = std::chrono::steady_clock::now();
    attempt();
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
    holder.join();
    return elapsed;
}

inline int32_t to_us(std::chrono::microseconds d) {
    return static_cast<int32_t>(d.count());
}

// The longest time that a call that returns at once can take: two ticks.
constexpr int32_t at_once_us = 2 * 1000000 / configTICK_RATE_HZ;

// The longest time that a call can last after its timeout: two ticks, and time for the task to run.
constexpr int32_t after_timeout_us = 2 * 1000000 / configTICK_RATE_HZ + 100000;

} // namespace

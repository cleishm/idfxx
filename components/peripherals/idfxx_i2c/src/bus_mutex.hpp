// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

#include <idfxx/i2c/master>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace idfxx::i2c {

// A recursive mutex with a timeout in ticks. It has lock() and unlock(), so a std::unique_lock
// can hold it.
class master_bus::bus_mutex {
public:
    bus_mutex() noexcept
        : _handle(xSemaphoreCreateRecursiveMutexStatic(&_storage)) {}

    ~bus_mutex() { vSemaphoreDelete(_handle); }

    bus_mutex(const bus_mutex&) = delete;
    bus_mutex& operator=(const bus_mutex&) = delete;

    void lock() { (void)xSemaphoreTakeRecursive(_handle, portMAX_DELAY); }

    [[nodiscard]] bool try_lock(TickType_t ticks) {
        return xSemaphoreTakeRecursive(_handle, ticks) == pdTRUE;
    }

    void unlock() { (void)xSemaphoreGiveRecursive(_handle); }

private:
    StaticSemaphore_t _storage;
    SemaphoreHandle_t _handle;
};

} // namespace idfxx::i2c

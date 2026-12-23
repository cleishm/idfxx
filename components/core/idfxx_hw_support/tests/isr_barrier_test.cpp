// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for detail::isr_barrier

#include "idfxx/detail/isr_barrier.hpp"
#include "unity.h"

// esp_freertos_hooks.h does not compile unless FreeRTOS.h comes before it.
#include <freertos/FreeRTOS.h>

#include <atomic>
#include <esp_attr.h>
#include <esp_err.h>
#include <esp_freertos_hooks.h>
#include <esp_ipc.h>
#include <esp_rom_sys.h>
#include <freertos/task.h>

using namespace idfxx;

TEST_CASE("isr_barrier returns when no handler runs", "[idfxx][hw_support][isr_barrier]") {
    for (int i = 0; i < 100; ++i) {
        detail::isr_barrier();
    }
}

#if !CONFIG_FREERTOS_UNICORE

namespace {

constexpr TickType_t busy_time = pdMS_TO_TICKS(500);

struct busy_task {
    std::atomic<bool> running = false;
    std::atomic<bool> stop = false;
    std::atomic<bool> ended = false;
};

// Keeps its core busy until it is told to stop, or until the time is over.
void run_busy_task(void* arg) {
    auto& busy = *static_cast<busy_task*>(arg);
    const TickType_t start = xTaskGetTickCount();
    busy.running = true;
    while (!busy.stop && xTaskGetTickCount() - start < busy_time) {
    }
    busy.ended = true;
    vTaskDelete(nullptr);
}

std::atomic<bool> handler_armed = false;
std::atomic<bool> handler_running = false;
std::atomic<bool> handler_returned = false;

// Runs in the tick interrupt handler of a core. Once armed, it keeps the handler running for 20 ms.
void IRAM_ATTR slow_tick_hook() {
    if (!handler_armed.exchange(false)) {
        return;
    }
    handler_running = true;
    esp_rom_delay_us(20'000);
    handler_returned = true;
}

// Starts the slow handler on a core, and returns while it runs.
void start_slow_handler(BaseType_t core) {
    handler_running = false;
    handler_returned = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_register_freertos_tick_hook_for_cpu(&slow_tick_hook, core));
    handler_armed = true;
    while (!handler_running) {
    }
}

struct ipc_caller {
    BaseType_t core;
    std::atomic<bool> calling = false;
    std::atomic<bool> ended = false;
};

// Makes an IPC call to a core once the task is notified.
void run_ipc_caller(void* arg) {
    auto& caller = *static_cast<ipc_caller*>(arg);
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    caller.calling = true;
    esp_ipc_call_blocking(caller.core, [](void*) {}, nullptr);
    caller.ended = true;
    vTaskDelete(nullptr);
}

// Starts a busy task on a core at a priority above the test task, and returns while it runs.
void start_busy_task(busy_task& busy, BaseType_t core) {
    const UBaseType_t priority = uxTaskPriorityGet(nullptr) + 1;
    TEST_ASSERT_LESS_THAN(configMAX_PRIORITIES - 1, priority);
    const BaseType_t created =
        xTaskCreatePinnedToCore(&run_busy_task, "busy", 4096, &busy, priority, nullptr, core);
    TEST_ASSERT_EQUAL(pdPASS, created);
    while (!busy.running) {
        vTaskDelay(1);
    }
}

void stop_busy_task(busy_task& busy) {
    busy.stop = true;
    while (!busy.ended) {
        vTaskDelay(1);
    }
}

// Returns the core that the test task does not run on. The test task must be pinned to a core.
BaseType_t other_core() {
    TEST_ASSERT_NOT_EQUAL(tskNO_AFFINITY, xTaskGetCoreID(nullptr));
    return xPortGetCoreID() == 0 ? 1 : 0;
}

} // namespace

TEST_CASE(
    "isr_barrier is not delayed by a busy task of a higher priority",
    "[idfxx][hw_support][isr_barrier]"
) {
    busy_task busy;
    start_busy_task(busy, other_core());

    detail::isr_barrier();
    const bool ended = busy.ended;

    stop_busy_task(busy);
    TEST_ASSERT_FALSE_MESSAGE(ended, "the barrier waited until the busy task ended");
}

TEST_CASE(
    "isr_barrier waits for a handler that runs on another core",
    "[idfxx][hw_support][isr_barrier]"
) {
    const BaseType_t other = other_core();
    start_slow_handler(other);

    detail::isr_barrier();
    const bool returned = handler_returned;

    esp_deregister_freertos_tick_hook_for_cpu(&slow_tick_hook, other);
    TEST_ASSERT_TRUE(returned);
}

TEST_CASE(
    "isr_barrier is not delayed by an IPC call from another task",
    "[idfxx][hw_support][isr_barrier]"
) {
    const BaseType_t other = other_core();
    busy_task busy;
    start_busy_task(busy, other);
    // The caller has the priority of the test task and runs on the same core. As a result, it runs
    // when the test task waits in the barrier.
    TaskHandle_t caller_task = nullptr;
    ipc_caller caller{.core = other};
    const BaseType_t created = xTaskCreatePinnedToCore(
        &run_ipc_caller,
        "ipc_caller",
        4096,
        &caller,
        uxTaskPriorityGet(nullptr),
        &caller_task,
        xPortGetCoreID()
    );
    TEST_ASSERT_EQUAL(pdPASS, created);
    start_slow_handler(other);

    xTaskNotifyGive(caller_task);
    detail::isr_barrier();
    const bool ended = busy.ended;
    const bool called = caller.calling;

    stop_busy_task(busy);
    while (!caller.ended) {
        vTaskDelay(1);
    }
    esp_deregister_freertos_tick_hook_for_cpu(&slow_tick_hook, other);
    TEST_ASSERT_TRUE_MESSAGE(called, "the IPC call was not made while the barrier waited");
    TEST_ASSERT_FALSE_MESSAGE(ended, "the barrier waited until the busy task ended");
}

#endif // !CONFIG_FREERTOS_UNICORE

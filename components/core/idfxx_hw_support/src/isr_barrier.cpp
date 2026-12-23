// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/detail/isr_barrier.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace idfxx::detail {

#if !CONFIG_FREERTOS_UNICORE
namespace {

// A task that is pinned to a core and gives each semaphore that it receives. A task runs only when
// no interrupt handler runs on its core. The task has the highest priority, so that a busy task
// can't delay it.
//
// The IPC tasks of ESP-IDF can't do this. By default, an IPC call sets the priority of the IPC task
// to the priority of its caller. As a result, a call from another task can lower the priority while
// the barrier still waits, for example for a long interrupt handler.
class barrier_task {
public:
    void start(BaseType_t core) {
        _queue = xQueueCreateStatic(
            queue_length, sizeof(SemaphoreHandle_t), _queue_items.data(), &_queue_storage
        );
        [[maybe_unused]] const TaskHandle_t task = xTaskCreateStaticPinnedToCore(
            &run,
            "isr_barrier",
            _stack.size(),
            _queue,
            configMAX_PRIORITIES - 1,
            _stack.data(),
            &_task_storage,
            core
        );
        assert(task != nullptr);
    }

    void send(SemaphoreHandle_t sem) { xQueueSend(_queue, &sem, portMAX_DELAY); }

private:
    // Some build options, for example app trace, add to the stack use of every task, as does the
    // app's thread_local data. configMINIMAL_STACK_SIZE includes the build options and follows the
    // Kconfig option for the stack size of the idle task, which can also be less than this task
    // needs.
    static constexpr size_t stack_size =
        std::max<size_t>(configMINIMAL_STACK_SIZE, 1536 + configSTACK_OVERHEAD_TOTAL);
    static constexpr size_t queue_length = 4; // a sender waits while the queue is full

    static void run(void* arg) {
        const auto queue = static_cast<QueueHandle_t>(arg);
        while (true) {
            SemaphoreHandle_t sem = nullptr;
            if (xQueueReceive(queue, &sem, portMAX_DELAY) == pdTRUE) {
                xSemaphoreGive(sem);
            }
        }
    }

    QueueHandle_t _queue = nullptr;
    StaticQueue_t _queue_storage;
    StaticTask_t _task_storage;
    std::array<uint8_t, queue_length * sizeof(SemaphoreHandle_t)> _queue_items;
    std::array<StackType_t, stack_size> _stack;
};

using barrier_tasks = std::array<barrier_task, CONFIG_FREERTOS_NUMBER_OF_CORES>;

// Returns the barrier tasks. The first call starts them. They use static memory, so that starting
// them can't fail.
barrier_tasks& started_tasks() {
    static barrier_tasks tasks;
    [[maybe_unused]] static const bool started = [] {
        for (size_t core = 0; core < tasks.size(); ++core) {
            tasks[core].start(static_cast<BaseType_t>(core));
        }
        return true;
    }();
    return tasks;
}

} // namespace
#endif

void isr_barrier() {
#if !CONFIG_FREERTOS_UNICORE
    if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) {
        return; // no other task can run yet
    }
    barrier_tasks& tasks = started_tasks();
    StaticSemaphore_t storage;
    SemaphoreHandle_t sem = xSemaphoreCreateBinaryStatic(&storage);
    // The core is read once. If the task then moves to another core, the skipped core still had
    // no handler running when the barrier started, and the barrier waits for the core that the
    // task moved to as for any other core.
    const auto self = static_cast<size_t>(xPortGetCoreID());
    for (size_t core = 0; core < tasks.size(); ++core) {
        if (core != self) {
            tasks[core].send(sem);
            xSemaphoreTake(sem, portMAX_DELAY);
        }
    }
    vSemaphoreDelete(sem);
#endif
}

} // namespace idfxx::detail

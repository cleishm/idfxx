// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Tests of how master_device matches finished transactions to their callers. They replace the
// driver's transaction queue with a simulation, so they need no SPI hardware. A queued transaction
// finishes at once, or when the test calls finish_next() if hold_transactions is set. As in the
// driver, a finished transaction goes to whichever task asks first.

#include "idfxx/future"
#include "idfxx/spi/master"
#include "test_cleanup.hpp"
#include "unity.h"

#include <array>
#include <atomic>
#include <chrono>
#include <driver/spi_master.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <optional>
#include <thread>
#include <utility>

using namespace idfxx;
using namespace idfxx::spi;
using namespace quanta::frequency_literals;
using namespace std::chrono_literals;

extern "C" {
decltype(spi_device_queue_trans) __real_spi_device_queue_trans;
decltype(spi_device_get_trans_result) __real_spi_device_get_trans_result;
decltype(spi_device_polling_transmit) __real_spi_device_polling_transmit;
decltype(spi_device_queue_trans) __wrap_spi_device_queue_trans;
decltype(spi_device_get_trans_result) __wrap_spi_device_get_trans_result;
decltype(spi_device_polling_transmit) __wrap_spi_device_polling_transmit;
}

namespace {

// A transaction whose first transmitted byte is this value finishes with a DMA error.
constexpr uint8_t failing_byte = 0xEE;
// The driver rejects a transaction whose first transmitted byte is this value.
constexpr uint8_t rejected_byte = 0xDD;

QueueHandle_t finished = nullptr; // Not null while the driver is simulated
QueueHandle_t held = nullptr;     // Transactions that wait for finish_next()
std::atomic<bool> hold_transactions{false};
std::atomic<int> queued_count{0};
std::atomic<bool> polling{false};

std::optional<master_bus>& held_bus() {
    static std::optional<master_bus> bus;
    return bus;
}

std::optional<idfxx::result<master_device>>& held_device() {
    static std::optional<idfxx::result<master_device>> device;
    return device;
}

// Runs after every test, because a failed assertion longjmps out of the test.
void release_held() {
    held_device().reset();
    held_bus().reset();
    if (finished != nullptr) {
        vQueueDelete(finished);
        finished = nullptr;
    }
    if (held != nullptr) {
        vQueueDelete(held);
        held = nullptr;
    }
}

uint8_t first_byte(const spi_transaction_t& trans) {
    const auto* tx = static_cast<const uint8_t*>(trans.tx_buffer);
    return tx != nullptr ? tx[0] : 0;
}

// Finishes the oldest transaction that is held.
void finish_next() {
    spi_transaction_t* trans = nullptr;
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(held, &trans, pdMS_TO_TICKS(1000)));
    TEST_ASSERT_EQUAL(pdTRUE, xQueueSend(finished, &trans, 0));
}

master_device& make_simulated_device(uint16_t queue_size) {
    idfxx::test::run_after_each_test(&release_held);
    finished = xQueueCreate(queue_size, sizeof(spi_transaction_t*));
    TEST_ASSERT_NOT_NULL(finished);
    held = xQueueCreate(queue_size, sizeof(spi_transaction_t*));
    TEST_ASSERT_NOT_NULL(held);
    hold_transactions = false;
    queued_count = 0;

    bus_config bus_cfg{};
    bus_cfg.mosi = gpio_11;
    bus_cfg.miso = gpio_13;
    bus_cfg.sclk = gpio_12;
    auto bus = master_bus::make(host_device::spi2, dma_chan::disabled, bus_cfg);
    TEST_ASSERT_TRUE(bus.has_value());
    held_bus().emplace(std::move(*bus));
    auto& device = held_device().emplace(
        master_device::make(
            *held_bus(), {.clock_speed = 1000000_Hz, .cs = gpio_10, .queue_size = queue_size}
        )
    );
    TEST_ASSERT_TRUE(device.has_value());
    return *device;
}

} // namespace

extern "C" esp_err_t __wrap_spi_device_queue_trans(
    spi_device_handle_t handle,
    spi_transaction_t* trans,
    TickType_t ticks
) {
    if (finished == nullptr) {
        return __real_spi_device_queue_trans(handle, trans, ticks);
    }
    if (polling) {
        return ESP_ERR_INVALID_STATE; // As the driver does
    }
    if (first_byte(*trans) == rejected_byte) {
        return ESP_ERR_INVALID_ARG;
    }
    ++queued_count;
    // The driver would block if its queue was full. Fail instead, so that a test can detect it.
    auto queue = hold_transactions ? held : finished;
    return xQueueSend(queue, &trans, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

extern "C" esp_err_t __wrap_spi_device_get_trans_result(
    spi_device_handle_t handle,
    spi_transaction_t** trans,
    TickType_t ticks
) {
    if (finished == nullptr) {
        return __real_spi_device_get_trans_result(handle, trans, ticks);
    }
    if (xQueueReceive(finished, trans, ticks) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return first_byte(**trans) == failing_byte ? ESP_ERR_INVALID_STATE : ESP_OK;
}

// A simulated polling transaction lasts for two ticks, so that other tasks run during it.
extern "C" esp_err_t
__wrap_spi_device_polling_transmit(spi_device_handle_t handle, spi_transaction_t* trans) {
    if (finished == nullptr) {
        return __real_spi_device_polling_transmit(handle, trans);
    }
    polling = true;
    vTaskDelay(2);
    polling = false;
    return ESP_OK;
}

TEST_CASE("blocking transmit finishes while a future holds the only queue slot", "[idfxx][spi]") {
    auto& device = make_simulated_device(1);

    uint8_t data[] = {0x01};
    auto f = device.try_queue_trans(transaction{.tx_buffer = data});
    TEST_ASSERT_TRUE(f.has_value());

    // The transmit receives the future's transaction from the driver before its own
    TEST_ASSERT_TRUE(device.try_transmit({0x02}).has_value());
    TEST_ASSERT_TRUE(f->done());
    TEST_ASSERT_TRUE(f->try_wait().has_value());
    TEST_ASSERT_EQUAL(2, queued_count.load());

    // The slot is free again
    for (int i = 0; i < 4; ++i) {
        TEST_ASSERT_TRUE(device.try_transmit({0x03}).has_value());
        auto next = device.try_queue_trans(transaction{.tx_buffer = data}, 100ms);
        TEST_ASSERT_TRUE(next.has_value());
        TEST_ASSERT_TRUE(next->try_wait().has_value());
    }
}

TEST_CASE("queue_trans uses the slots of dropped futures again", "[idfxx][spi]") {
    auto& device = make_simulated_device(2);

    uint8_t data[] = {0x01};
    for (int i = 0; i < 6; ++i) {
        auto dropped = device.try_queue_trans(transaction{.tx_buffer = data}, 100ms);
        TEST_ASSERT_TRUE(dropped.has_value());
    }
    TEST_ASSERT_EQUAL(6, queued_count.load());
}

TEST_CASE("wait without blocking finds a finished transaction behind others", "[idfxx][spi]") {
    auto& device = make_simulated_device(3);

    uint8_t data[] = {0x01};
    auto first = device.try_queue_trans(transaction{.tx_buffer = data});
    auto second = device.try_queue_trans(transaction{.tx_buffer = data});
    auto third = device.try_queue_trans(transaction{.tx_buffer = data});
    TEST_ASSERT_TRUE(first && second && third);

    TEST_ASSERT_TRUE(third->try_wait_for(0ms).has_value());
    TEST_ASSERT_TRUE(first->done());
    TEST_ASSERT_TRUE(second->done());
}

TEST_CASE("done() alone finds out that a transaction has finished", "[idfxx][spi]") {
    auto& device = make_simulated_device(1);
    hold_transactions = true;

    uint8_t data[] = {0x01};
    auto f = device.try_queue_trans(transaction{.tx_buffer = data});
    TEST_ASSERT_TRUE(f.has_value());
    TEST_ASSERT_FALSE(f->done());
    finish_next();
    TEST_ASSERT_TRUE(f->done());
}

TEST_CASE("wait returns while another task keeps collecting", "[idfxx][spi]") {
    auto& device = make_simulated_device(2);
    hold_transactions = true;

    uint8_t data[] = {0x01};
    auto own = device.try_queue_trans(transaction{.tx_buffer = data});
    TEST_ASSERT_TRUE(own.has_value());
    // The other task collects both transactions. It waits in the driver for its own transaction
    // until the end of the test.
    std::atomic<bool> other_ok{false};
    std::thread other([&]() { other_ok = device.try_transmit(data).has_value(); });
    vTaskDelay(pdMS_TO_TICKS(50));

    std::atomic<bool> own_ok{false};
    std::thread waiter([&]() { own_ok = own->try_wait().has_value(); });
    vTaskDelay(pdMS_TO_TICKS(50));
    finish_next();
    vTaskDelay(pdMS_TO_TICKS(100));
    const bool returned = own_ok;

    finish_next();
    waiter.join();
    other.join();
    TEST_ASSERT_TRUE(returned);
    TEST_ASSERT_TRUE(other_ok);
}

TEST_CASE("rejected transaction frees its slot", "[idfxx][spi]") {
    auto& device = make_simulated_device(1);

    uint8_t bad[] = {rejected_byte};
    uint8_t good[] = {0x01};
    for (int i = 0; i < 3; ++i) {
        TEST_ASSERT_TRUE(device.try_transmit(bad) == idfxx::error(errc::invalid_arg));
        auto f = device.try_queue_trans(transaction{.tx_buffer = bad}, 100ms);
        TEST_ASSERT_FALSE(f.has_value());
        TEST_ASSERT_TRUE(f.error() == errc::invalid_arg);
    }
    TEST_ASSERT_TRUE(device.try_transmit(good).has_value());
    held_device().reset();
}

TEST_CASE("task with the device lock can queue behind another task's futures", "[idfxx][spi]") {
    auto& device = make_simulated_device(1);

    uint8_t data[] = {0x01};
    std::atomic<bool> queue_full{false};
    std::atomic<bool> locked{false};
    int failures = 0;
    std::thread other([&]() {
        auto held = device.try_queue_trans(transaction{.tx_buffer = data});
        queue_full = true;
        while (!locked) {
            vTaskDelay(1);
        }
        // Waits for the device lock while the held future has the only slot
        failures += device.try_transmit(data) ? 0 : 1;
        failures += held && held->try_wait() ? 0 : 1;
    });
    while (!queue_full) {
        vTaskDelay(1);
    }

    device.lock();
    locked = true;
    vTaskDelay(pdMS_TO_TICKS(50));
    auto own = device.try_queue_trans(transaction{.tx_buffer = data}, 100ms);
    const bool own_finished = own && own->try_wait();
    device.unlock();
    other.join();

    TEST_ASSERT_TRUE(own_finished);
    TEST_ASSERT_EQUAL(0, failures);
}

TEST_CASE("blocking and queued transactions from several tasks all finish", "[idfxx][spi]") {
    auto& device = make_simulated_device(2);

    std::array<int, 4> failures{};
    std::array<std::thread, 4> tasks;
    for (size_t t = 0; t < tasks.size(); ++t) {
        tasks[t] = std::thread([&device, &failed = failures[t], queue = t % 2 == 1]() {
            uint8_t data[] = {0x10, 0x20};
            for (int i = 0; i < 200; ++i) {
                if (queue) {
                    auto f = device.try_queue_trans(transaction{.tx_buffer = data});
                    failed += f && f->try_wait() ? 0 : 1;
                } else {
                    failed += device.try_transmit(data) ? 0 : 1;
                }
            }
        });
    }
    for (auto& task : tasks) {
        task.join();
    }
    for (int failed : failures) {
        TEST_ASSERT_EQUAL(0, failed);
    }
    TEST_ASSERT_EQUAL(800, queued_count.load());
}

TEST_CASE("DMA error goes to the transaction that failed and frees its slot", "[idfxx][spi]") {
    auto& device = make_simulated_device(1);

    uint8_t bad[] = {failing_byte};
    for (int i = 0; i < 3; ++i) {
        // Would time out if the slot of an earlier failed transaction was not freed
        auto f = device.try_queue_trans(transaction{.tx_buffer = bad}, 100ms);
        TEST_ASSERT_TRUE(f.has_value());

        // The transmit receives the failed transaction, but its own transaction succeeds
        TEST_ASSERT_TRUE(device.try_transmit({0x01}).has_value());
        TEST_ASSERT_TRUE(f->done());
        // Every wait reports the error
        TEST_ASSERT_TRUE(f->try_wait() == idfxx::error(errc::invalid_state));
        TEST_ASSERT_TRUE(f->try_wait() == idfxx::error(errc::invalid_state));
    }

    auto r = device.try_transmit({failing_byte});
    TEST_ASSERT_TRUE(r == idfxx::error(errc::invalid_state));
    TEST_ASSERT_TRUE(device.try_transmit({0x01}).has_value());
}

TEST_CASE("destructor takes back failed transactions and all later ones", "[idfxx][spi]") {
    auto& device = make_simulated_device(3);

    uint8_t bad[] = {failing_byte};
    uint8_t good[] = {0x01};
    auto f1 = device.try_queue_trans(transaction{.tx_buffer = bad});
    auto f2 = device.try_queue_trans(transaction{.tx_buffer = good});
    TEST_ASSERT_TRUE(f1.has_value());
    TEST_ASSERT_TRUE(f2.has_value());

    held_device().reset();
    TEST_ASSERT_EQUAL(0, uxQueueMessagesWaiting(finished));
    TEST_ASSERT_TRUE(f1->done());
    TEST_ASSERT_TRUE(f2->done());
}

TEST_CASE("blocking and queued transactions wait for a polling transaction", "[idfxx][spi]") {
    auto& device = make_simulated_device(1);

    std::atomic<bool> stop{false};
    int polling_failures = 0;
    std::thread poller([&]() {
        uint8_t data[] = {0x01};
        while (!stop) {
            polling_failures += device.try_polling_transmit(data) ? 0 : 1;
            vTaskDelay(1);
        }
    });

    int failures = 0;
    uint8_t data[] = {0x02};
    for (int i = 0; i < 20; ++i) {
        failures += device.try_transmit(data) ? 0 : 1;
        vTaskDelay(1);
        auto f = device.try_queue_trans(transaction{.tx_buffer = data});
        failures += f && f->try_wait() ? 0 : 1;
        vTaskDelay(1);
    }
    stop = true;
    poller.join();
    TEST_ASSERT_EQUAL(0, failures);
    TEST_ASSERT_EQUAL(0, polling_failures);
}

TEST_CASE("transactions of other tasks wait for the device lock", "[idfxx][spi]") {
    auto& device = make_simulated_device(1);

    std::atomic<int> finished_tasks{0};
    std::atomic<bool> timed_out{false};
    std::array<int, 2> failures{};
    uint8_t data[] = {0x01};

    device.lock();
    std::array<std::thread, 2> tasks{
        std::thread([&]() {
            failures[0] = device.try_transmit(data) ? 0 : 1;
            ++finished_tasks;
        }),
        std::thread([&]() {
            timed_out = device.try_queue_trans(transaction{.tx_buffer = data}, 20ms) ==
                idfxx::error(errc::timeout);
            auto f = device.try_queue_trans(transaction{.tx_buffer = data});
            failures[1] = f && f->try_wait() ? 0 : 1;
            ++finished_tasks;
        }),
    };
    vTaskDelay(pdMS_TO_TICKS(100));
    const int finished_while_locked = finished_tasks;

    // The waiting tasks hold no slot, so the task with the lock can use all of them
    auto own = device.try_queue_trans(transaction{.tx_buffer = data}, 100ms);
    const bool own_finished = own && own->try_wait() && device.try_transmit(data);
    device.unlock();
    for (auto& task : tasks) {
        task.join();
    }

    TEST_ASSERT_EQUAL(0, finished_while_locked);
    TEST_ASSERT_TRUE(timed_out);
    TEST_ASSERT_TRUE(own_finished);
    TEST_ASSERT_EQUAL(0, failures[0]);
    TEST_ASSERT_EQUAL(0, failures[1]);
}

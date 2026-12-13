// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/chrono>
#include <idfxx/spi/master>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <memory>
#include <mutex>
#include <system_error>
#include <utility>
#include <vector>

namespace {
const char* TAG = "idfxx::spi::device";
}

namespace idfxx::spi {

namespace {

struct pool_slot {
    spi_transaction_ext_t idf_ext{};
    std::shared_ptr<std::atomic<bool>> done_flag;
};

// The number of ticks to wait for the time that remains until a deadline. chrono::ticks() rounds
// down to whole ticks, and a wait of n ticks can end up to one tick early. Each wait is at least
// one tick, and the caller waits again until the deadline has passed.
TickType_t wait_ticks(std::chrono::steady_clock::duration remaining) {
    const TickType_t ticks = idfxx::chrono::ticks(remaining);
    return ticks == 0 ? 1 : ticks;
}

// A mutex with a wait that ends at a deadline. A std::unique_lock can hold it.
class wait_mutex {
public:
    wait_mutex() noexcept
        : _handle(xSemaphoreCreateMutexStatic(&_storage)) {}

    ~wait_mutex() { vSemaphoreDelete(_handle); }

    wait_mutex(const wait_mutex&) = delete;
    wait_mutex& operator=(const wait_mutex&) = delete;

    void lock() { (void)xSemaphoreTake(_handle, portMAX_DELAY); }

    [[nodiscard]] bool try_lock(TickType_t ticks) {
        return xSemaphoreTake(_handle, ticks) == pdTRUE;
    }

    // Waits until deadline at the latest, and does not give up before it.
    [[nodiscard]] bool try_lock_until(std::chrono::steady_clock::time_point deadline) {
        auto now = std::chrono::steady_clock::now();
        for (;;) {
            if (deadline <= now) {
                return try_lock(0);
            }
            if (try_lock(wait_ticks(deadline - now))) {
                return true;
            }
            now = std::chrono::steady_clock::now();
        }
    }

    void unlock() { (void)xSemaphoreGive(_handle); }

private:
    StaticSemaphore_t _storage;
    SemaphoreHandle_t _handle;
};

} // namespace

// Per-device shared state. It owns:
// - the fixed-size pool of transaction slots
// - the free list of slots that queue_trans takes from
// - the mutexes and condition variable that coordinate the pool and the waits
//   that drain completed transactions
// - the device lock
// It is kept behind a unique_ptr so that the synchronization primitives have a
// stable address and the device itself stays cheap to move.
struct master_device::async_state {
    size_t queue_size;
    std::unique_ptr<pool_slot[]> slots;
    std::vector<uint16_t> free_list;
    std::mutex pool_mtx;
    std::condition_variable pool_cv;
    wait_mutex wait_mtx;
    // Serializes polling transactions and lock()/unlock() between threads.
    // Recursive so polling calls made while holding lock() don't self-deadlock.
    std::recursive_mutex device_mtx;
    // lock() nesting depth. Guarded by device_mtx. The bus is acquired on the
    // 0->1 transition and released on 1->0 only: ESP-IDF's acquire deadlocks
    // if a device re-acquires a bus that it already holds.
    int lock_depth = 0;
    // Device configured with device_flags::halfduplex.
    bool half_duplex;

    explicit async_state(size_t qs, bool hd)
        : queue_size(qs)
        , slots(std::make_unique<pool_slot[]>(qs))
        , half_duplex(hd) {
        free_list.reserve(qs);
        for (size_t i = 0; i < qs; ++i) {
            free_list.push_back(static_cast<uint16_t>(i));
        }
    }
};

static result<spi_device_handle_t> add_device(master_bus& bus, const master_device::config& cfg) {
    if (cfg.duty_cycle_pos == 0) {
        return error(errc::invalid_arg);
    }

    spi_device_interface_config_t dev_config{
        .command_bits = cfg.command_bits,
        .address_bits = cfg.address_bits,
        .dummy_bits = cfg.dummy_bits,
        .mode = cfg.mode,
        .clock_source = SPI_CLK_SRC_DEFAULT,
        .duty_cycle_pos = cfg.duty_cycle_pos.value_or(0), // 0 selects the driver default
        .cs_ena_pretrans = cfg.cs_ena_pretrans,
        .cs_ena_posttrans = cfg.cs_ena_posttrans,
        .clock_speed_hz = static_cast<int>(cfg.clock_speed.count()),
        .input_delay_ns = static_cast<int>(cfg.input_delay.count()),
        .sample_point = {},
        .spics_io_num = cfg.cs.idf_num(),
        .flags = to_underlying(cfg.flags),
        .queue_size = cfg.queue_size,
        .pre_cb = nullptr,
        .post_cb = nullptr,
    };

    spi_device_handle_t handle;
    auto err = spi_bus_add_device(static_cast<spi_host_device_t>(bus.host()), &dev_config, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add SPI device: %s", esp_err_to_name(err));
        return error(err);
    }

    return handle;
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
master_device::master_device(master_bus& bus, const config& cfg)
    : master_device(
          &bus,
          unwrap(add_device(bus, cfg)),
          static_cast<size_t>(cfg.queue_size),
          cfg.flags.contains(device_flags::halfduplex)
      ) {}
#endif

result<master_device> master_device::make(master_bus& bus, const config& cfg) {
    return add_device(bus, cfg).transform([&](auto handle) {
        return master_device(
            &bus,
            handle,
            static_cast<size_t>(cfg.queue_size),
            cfg.flags.contains(device_flags::halfduplex)
        );
    });
}

master_device::master_device(
    master_bus* bus,
    spi_device_handle_t handle,
    size_t queue_size,
    bool half_duplex
)
    : _bus(bus)
    , _handle(handle)
    , _async(std::make_unique<async_state>(queue_size, half_duplex)) {}

master_device::master_device(master_device&& other) noexcept
    : _bus(std::exchange(other._bus, nullptr))
    , _handle(std::exchange(other._handle, nullptr))
    , _async(std::move(other._async)) {}

master_device& master_device::operator=(master_device&& other) noexcept {
    if (this != &other) {
        _delete();
        _bus = std::exchange(other._bus, nullptr);
        _handle = std::exchange(other._handle, nullptr);
        _async = std::move(other._async);
    }
    return *this;
}

master_device::~master_device() {
    _delete();
}

void master_device::_delete() noexcept {
    if (_handle != nullptr) {
        // ESP-IDF rejects spi_bus_remove_device with ESP_ERR_INVALID_STATE if any
        // transaction is still in its internal queue. Drain them first.
        if (_async) {
            size_t pending;
            {
                std::lock_guard lk(_async->pool_mtx);
                pending = _async->queue_size - _async->free_list.size();
            }
            while (pending > 0) {
                spi_transaction_t* idf_trans = nullptr;
                auto err = spi_device_get_trans_result(_handle, &idf_trans, portMAX_DELAY);
                if (err != ESP_OK) {
                    ESP_LOGE(
                        TAG,
                        "Drain failed, %zu slot(s) still pending: %s",
                        pending,
                        esp_err_to_name(err)
                    );
                    break;
                }
                auto* drained = static_cast<pool_slot*>(idf_trans->user);
                auto drained_df = std::move(drained->done_flag);
                if (drained_df) {
                    drained_df->store(true, std::memory_order_release);
                }
                --pending;
            }

            // ESP-IDF also rejects the removal while the device holds the bus. If this thread
            // holds the device lock, release every level of it first. device_mtx is recursive, so
            // try_lock() fails only if another thread holds it. That is a precondition violation,
            // and it is not handled here. If try_lock() succeeds, a nonzero lock_depth belongs to
            // this thread.
            if (_async->device_mtx.try_lock()) {
                if (_async->lock_depth > 0) {
                    spi_device_release_bus(_handle);
                    for (; _async->lock_depth > 0; --_async->lock_depth) {
                        _async->device_mtx.unlock();
                    }
                }
                _async->device_mtx.unlock();
            }
        }
        auto err = spi_bus_remove_device(_handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to remove SPI device: %s", esp_err_to_name(err));
        }
        _handle = nullptr;
    }
}

// =============================================================================
// Accessors
// =============================================================================

quanta::frequency::hertz master_device::frequency() const {
    if (_handle == nullptr) {
        return quanta::frequency::hertz{0};
    }
    int freq_khz = 0;
    spi_device_get_actual_freq(_handle, &freq_khz);
    return quanta::frequency::hertz{static_cast<int64_t>(freq_khz) * 1000};
}

// =============================================================================
// Simple API helpers
// =============================================================================

size_t master_device::_data_bits(const transaction& trans) const {
    if (trans.length) {
        return *trans.length;
    }
    if (!trans.tx_buffer.empty()) {
        return trans.tx_buffer.size() * 8;
    }
    // Receive-only: a full-duplex device clocks the reply during the data phase, while a
    // half-duplex device reads it in a separate MISO phase sized by rx_length.
    return _async->half_duplex ? 0 : trans.rx_buffer.size() * 8;
}

size_t master_device::_rx_bits(const transaction& trans) const {
    if (trans.rx_length) {
        return *trans.rx_length;
    }
    // A half-duplex MISO phase is sized by rx_length alone. In full duplex, 0 selects the driver
    // default (the data length)
    return _async->half_duplex ? trans.rx_buffer.size() * 8 : 0;
}

void master_device::_prepare_idf_trans(
    spi_transaction_t& idf_trans,
    const transaction& trans
) const {
    idf_trans = {};
    idf_trans.flags = to_underlying(trans.flags);
    idf_trans.cmd = trans.cmd;
    idf_trans.addr = trans.addr;
    idf_trans.length = _data_bits(trans);
    idf_trans.rxlength = _rx_bits(trans);
    idf_trans.override_freq_hz = static_cast<int>(trans.override_freq.count());
    idf_trans.tx_buffer = trans.tx_buffer.data();
    idf_trans.rx_buffer = trans.rx_buffer.data();
}

void master_device::_prepare_idf_trans_ext(
    spi_transaction_ext_t& idf_ext,
    const transaction& trans
) const {
    _prepare_idf_trans(idf_ext.base, trans);
    idf_ext.command_bits = trans.command_bits;
    idf_ext.address_bits = trans.address_bits;
    idf_ext.dummy_bits = trans.dummy_bits;
}

static bool uses_variable_fields(const transaction& trans) {
    return trans.flags.contains_any(
        trans_flags::variable_cmd | trans_flags::variable_addr | trans_flags::variable_dummy
    );
}

result<void> master_device::_validate_trans(const transaction& trans) const {
    const size_t length = _data_bits(trans);
    if (!trans.tx_buffer.empty() && length > trans.tx_buffer.size() * 8) {
        ESP_LOGD(
            TAG,
            "SPI transaction length %zu bits exceeds tx_buffer capacity %zu bits",
            length,
            trans.tx_buffer.size() * 8
        );
        return error(errc::invalid_arg);
    }
    if (!_async->half_duplex && trans.rx_length == 0) {
        // The driver reads an rxlength of 0 as "same as length" in full duplex, so an explicit 0
        // can't be honored
        ESP_LOGD(TAG, "SPI transaction rx_length of 0 is not supported in full duplex");
        return error(errc::invalid_arg);
    }
    size_t rx_bits = _rx_bits(trans);
    if (rx_bits == 0 && !_async->half_duplex) {
        rx_bits = length;
    }
    if (!trans.rx_buffer.empty() && rx_bits > trans.rx_buffer.size() * 8) {
        ESP_LOGD(
            TAG,
            "SPI transaction rx_length %zu bits exceeds rx_buffer capacity %zu bits",
            rx_bits,
            trans.rx_buffer.size() * 8
        );
        return error(errc::invalid_arg);
    }
    return {};
}

// =============================================================================
// Shared dispatch helpers
// =============================================================================

result<void> master_device::_simple_trans(idfxx::byte_view tx, idfxx::byte_span rx, _trans_fn fn) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    spi_transaction_t trans{};
    if (!tx.empty()) {
        trans.length = tx.size() * 8;
        trans.tx_buffer = tx.data();
    }
    if (!rx.empty()) {
        // A half-duplex device reads in its own MISO phase, so a receive-only transfer has no
        // MOSI phase
        if (trans.length == 0 && !_async->half_duplex) {
            trans.length = rx.size() * 8;
        }
        trans.rxlength = rx.size() * 8;
        trans.rx_buffer = rx.data();
    }
    return wrap(fn(_handle, &trans));
}

result<void> master_device::_full_trans(const transaction& trans, _trans_fn fn) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    if (auto v = _validate_trans(trans); !v) {
        return v;
    }
    if (uses_variable_fields(trans)) {
        spi_transaction_ext_t ext;
        _prepare_idf_trans_ext(ext, trans);
        return wrap(fn(_handle, &ext.base));
    }
    spi_transaction_t idf_trans;
    _prepare_idf_trans(idf_trans, trans);
    return wrap(fn(_handle, &idf_trans));
}

// =============================================================================
// Simple API (interrupt-based blocking)
// =============================================================================

result<void> master_device::try_transmit(idfxx::byte_view tx_data) {
    return _simple_trans(tx_data, {}, spi_device_transmit);
}

result<void> master_device::try_receive(idfxx::byte_span rx_data) {
    return _simple_trans({}, rx_data, spi_device_transmit);
}

result<void> master_device::try_transfer(idfxx::byte_view tx_data, idfxx::byte_span rx_data) {
    return _simple_trans(tx_data, rx_data, spi_device_transmit);
}

// =============================================================================
// Full transaction API (interrupt-based blocking)
// =============================================================================

result<void> master_device::try_transmit(const transaction& trans) {
    return _full_trans(trans, spi_device_transmit);
}

// =============================================================================
// Polling API
// =============================================================================

result<void> master_device::try_polling_transmit(idfxx::byte_view tx_data) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    std::lock_guard lk(_async->device_mtx);
    return _simple_trans(tx_data, {}, spi_device_polling_transmit);
}

result<void> master_device::try_polling_receive(idfxx::byte_span rx_data) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    std::lock_guard lk(_async->device_mtx);
    return _simple_trans({}, rx_data, spi_device_polling_transmit);
}

result<void>
master_device::try_polling_transfer(idfxx::byte_view tx_data, idfxx::byte_span rx_data) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    std::lock_guard lk(_async->device_mtx);
    return _simple_trans(tx_data, rx_data, spi_device_polling_transmit);
}

result<void> master_device::try_polling_transmit(const transaction& trans) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    std::lock_guard lk(_async->device_mtx);
    return _full_trans(trans, spi_device_polling_transmit);
}

// =============================================================================
// Async queue API
// =============================================================================

result<uint16_t> master_device::_acquire_slot(std::optional<std::chrono::milliseconds> timeout) {
    std::unique_lock lk(_async->pool_mtx);
    if (timeout) {
        auto deadline = std::chrono::steady_clock::now() + *timeout;
        if (!_async->pool_cv.wait_until(lk, deadline, [&]() {
                return !_async->free_list.empty();
            })) {
            return error(errc::timeout);
        }
    } else {
        _async->pool_cv.wait(lk, [&]() { return !_async->free_list.empty(); });
    }
    uint16_t idx = _async->free_list.back();
    _async->free_list.pop_back();
    return idx;
}

void master_device::_release_slot(uint16_t slot_idx) noexcept {
    {
        std::lock_guard lk(_async->pool_mtx);
        _async->free_list.push_back(slot_idx);
    }
    _async->pool_cv.notify_one();
}

result<idfxx::future<void>> master_device::try_queue_trans(const transaction& trans) {
    return _try_queue_trans(trans, std::nullopt);
}

result<idfxx::future<void>> master_device::_try_queue_trans(
    const transaction& trans,
    std::optional<std::chrono::milliseconds> timeout
) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    if (auto v = _validate_trans(trans); !v) {
        return error(v.error());
    }

    auto slot_idx_res = _acquire_slot(timeout);
    if (!slot_idx_res) {
        return error(slot_idx_res.error());
    }
    uint16_t slot_idx = *slot_idx_res;

    auto df = std::make_shared<std::atomic<bool>>(false);
    auto& s = _async->slots[slot_idx];
    _prepare_idf_trans_ext(s.idf_ext, trans);
    s.idf_ext.base.user = &s;
    s.done_flag = df;

    auto err = spi_device_queue_trans(_handle, &s.idf_ext.base, portMAX_DELAY);
    if (err != ESP_OK) {
        s.done_flag.reset();
        _release_slot(slot_idx);
        return error(err);
    }

    return idfxx::future<void>{
        [dev = this, df](std::optional<std::chrono::milliseconds> t) -> result<void> {
            return dev->_try_wait_for(df, t);
        },
        [df]() noexcept -> bool { return df->load(std::memory_order_acquire); }
    };
}

result<void> master_device::_try_wait_for(
    const std::shared_ptr<std::atomic<bool>>& done_flag,
    std::optional<std::chrono::milliseconds> timeout
) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    using clock = std::chrono::steady_clock;
    // A longer timeout would overflow the deadline, so it is shortened to this.
    static constexpr std::chrono::milliseconds max_timeout = std::chrono::hours(24 * 365 * 100);
    std::optional<clock::time_point> deadline =
        timeout.transform([](auto t) { return clock::now() + std::min(t, max_timeout); });

    if (done_flag->load(std::memory_order_acquire)) {
        return {};
    }

    // Only one task at a time may wait in spi_device_get_trans_result. ESP-IDF's
    // return queue delivers each completion to exactly one waiter. Without this
    // lock, concurrent callers could receive each other's completions, and a
    // caller that then finds the queue empty would block forever.
    std::unique_lock lk(_async->wait_mtx, std::defer_lock);
    if (!deadline) {
        lk.lock();
    } else if (!lk.try_lock_until(*deadline)) {
        return done_flag->load(std::memory_order_acquire) ? result<void>{} : error(errc::timeout);
    }

    while (!done_flag->load(std::memory_order_acquire)) {
        TickType_t ticks = portMAX_DELAY;
        if (deadline) {
            auto now = clock::now();
            if (now >= *deadline) {
                return error(errc::timeout);
            }
            ticks = wait_ticks(*deadline - now);
        }

        spi_transaction_t* idf_trans = nullptr;
        auto err = spi_device_get_trans_result(_handle, &idf_trans, ticks);
        if (err == ESP_ERR_TIMEOUT && deadline) {
            continue;
        }
        if (err != ESP_OK) {
            return error(err);
        }
        auto* completed_slot = static_cast<pool_slot*>(idf_trans->user);
        // Move the done_flag out of the slot BEFORE releasing it: once the slot
        // is on the free_list, a concurrent _try_queue_trans may write a new
        // done_flag into it.
        auto completed_df = std::move(completed_slot->done_flag);
        uint16_t completed_idx = static_cast<uint16_t>(completed_slot - _async->slots.get());
        _release_slot(completed_idx);
        if (completed_df) {
            completed_df->store(true, std::memory_order_release);
        }
    }
    return {};
}

// =============================================================================
// Bus exclusivity
// =============================================================================

void master_device::lock() const {
    if (_handle == nullptr) {
        return;
    }
    _async->device_mtx.lock();
    if (_async->lock_depth == 0) {
        auto err = spi_device_acquire_bus(_handle, portMAX_DELAY);
        if (err != ESP_OK) {
            // Unreachable unless a polling transaction was started through the
            // raw idf_handle(), bypassing device_mtx. Proceeding unlocked would
            // corrupt driver state, so throw or abort instead.
            _async->device_mtx.unlock();
            ESP_LOGE(TAG, "Failed to acquire SPI bus: %s", esp_err_to_name(err));
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
            throw std::system_error(make_error_code(err));
#else
            abort();
#endif
        }
    }
    ++_async->lock_depth;
}

bool master_device::try_lock() const noexcept {
    if (_handle == nullptr) {
        return false;
    }
    if (!_async->device_mtx.try_lock()) {
        return false;
    }
    if (_async->lock_depth == 0) {
        auto err = spi_device_acquire_bus(_handle, portMAX_DELAY);
        if (err != ESP_OK) {
            _async->device_mtx.unlock();
            ESP_LOGE(TAG, "Failed to acquire SPI bus: %s", esp_err_to_name(err));
            return false;
        }
    }
    ++_async->lock_depth;
    return true;
}

void master_device::unlock() const {
    if (_handle == nullptr) {
        return;
    }
    if (--_async->lock_depth == 0) {
        spi_device_release_bus(_handle);
    }
    _async->device_mtx.unlock();
}

} // namespace idfxx::spi

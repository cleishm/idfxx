// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/chrono>
#include <idfxx/sched>
#include <idfxx/spi/master>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <memory>
#include <mutex>
#include <system_error>
#include <tuple>
#include <utility>

namespace {
const char* TAG = "idfxx::spi::device";
}

namespace idfxx::spi {

// The outcome of a transaction. The slot of the transaction refers to it until the transaction is
// collected.
struct master_device::completion {
    std::atomic<bool> done{false};
    esp_err_t err = ESP_OK; // Written before done is set

    [[nodiscard]] bool is_done() const noexcept { return done.load(std::memory_order_acquire); }

    [[nodiscard]] result<void> outcome() const { return wrap(err); }
};

namespace {

// A recursive mutex with a wait that ends at a deadline. A std::unique_lock can hold it.
class deadline_mutex {
public:
    deadline_mutex() noexcept
        : _handle(xSemaphoreCreateRecursiveMutexStatic(&_storage)) {}

    ~deadline_mutex() { vSemaphoreDelete(_handle); }

    deadline_mutex(const deadline_mutex&) = delete;
    deadline_mutex& operator=(const deadline_mutex&) = delete;

    void lock() { xSemaphoreTakeRecursive(_handle, portMAX_DELAY); }

    [[nodiscard]] bool try_lock(TickType_t ticks = 0) {
        return xSemaphoreTakeRecursive(_handle, ticks) == pdTRUE;
    }

    // Waits until deadline at the latest, and does not give up before it.
    [[nodiscard]] bool try_lock_until(std::chrono::steady_clock::time_point deadline) {
        return idfxx::retry_until(deadline, [this](TickType_t ticks) { return try_lock(ticks); });
    }

    void unlock() { xSemaphoreGiveRecursive(_handle); }

private:
    StaticSemaphore_t _storage;
    SemaphoreHandle_t _handle;
};

} // namespace

// Per-device shared state. It is kept behind a unique_ptr so that the mutexes and the slots have a
// stable address and the device itself stays cheap to move.
//
// Every transaction that goes through the driver's queue, blocking or not, has a slot from when it
// starts until it is collected. The driver hands a finished transaction to whichever task asks
// first, so a task that waits collects the transactions of other tasks too, and records their
// outcomes.
struct master_device::async_state {
    struct slot {
        spi_transaction_ext_t idf_ext{};
        std::shared_ptr<completion> comp;
        // Set under device_mtx. Cleared under collect_mtx when the transaction is collected, or
        // under device_mtx if the driver rejects it.
        std::atomic<bool> busy{false};
    };

    using deadline = std::optional<std::chrono::steady_clock::time_point>;

    size_t queue_size;
    std::unique_ptr<slot[]> slots;
    // Held to start a transaction or to acquire the bus. The driver does not support such calls for
    // one device from several tasks at once: a queued transaction could start in the middle of a
    // polling transaction, for example. It is recursive, so that a task that holds lock() can start
    // transactions.
    deadline_mutex device_mtx;
    // Held to take a finished transaction from the driver. A task can take it while it holds
    // device_mtx, but not the other way around. Both are FreeRTOS mutexes, so that a task that
    // holds one inherits the priority of the tasks that wait for it.
    deadline_mutex collect_mtx;
    // lock() nesting depth. Guarded by device_mtx. The bus is acquired on the
    // 0->1 transition and released on 1->0 only: ESP-IDF's acquire deadlocks
    // if a device re-acquires a bus that it already holds.
    int lock_depth = 0;
    // Device configured with device_flags::halfduplex.
    bool half_duplex;

    explicit async_state(size_t qs, bool hd)
        : queue_size(qs)
        , slots(std::make_unique<slot[]>(qs))
        , half_duplex(hd) {}

    // Returns a free slot, or null if every slot is busy. Only a task that holds device_mtx can
    // rely on the slot to stay free.
    [[nodiscard]] slot* find_free_slot() const noexcept {
        auto* end = slots.get() + queue_size;
        auto* it = std::find_if(slots.get(), end, [](const slot& s) { return !s.busy; });
        return it != end ? it : nullptr;
    }

    [[nodiscard]] bool all_slots_free() const noexcept {
        return std::none_of(slots.get(), slots.get() + queue_size, [](const slot& s) {
            return s.busy.load();
        });
    }

    // Takes one finished transaction from the driver, waiting at most the given number of ticks,
    // and records its outcome. Returns false if the wait timed out. The caller holds collect_mtx.
    bool collect_one(spi_device_handle_t handle, TickType_t ticks) {
        spi_transaction_t* idf_trans = nullptr;
        auto err = spi_device_get_trans_result(handle, &idf_trans, ticks);
        if (idf_trans == nullptr) {
            // The driver has other errors only for a device that returns no results. It refuses to
            // create such a device without a post-transaction callback.
            assert(err == ESP_ERR_TIMEOUT);
            return false;
        }
        // From ESP-IDF 5.5.3, an error that comes with a transaction is the transaction's own
        // error, such as a DMA failure. The transaction is finished in this case too.
        auto& finished = *static_cast<slot*>(idf_trans->user);
        // Another task can use the slot as soon as it is free
        auto comp = std::move(finished.comp);
        finished.busy = false;
        comp->err = err;
        // Last, because the completion of a blocking transaction is gone once its task sees this
        comp->done.store(true, std::memory_order_release);
        return true;
    }

    // Collects finished transactions until ready() returns true. Returns false if the deadline
    // passed first. ready() must return true at the latest when no transaction is in flight. As a
    // result, the driver always has a transaction to return while ready() returns false.
    template<typename Ready>
    [[nodiscard]] bool
    collect_until(spi_device_handle_t handle, const deadline& until, Ready ready) {
        while (!ready()) {
            // FreeRTOS does not hand a mutex over to the task that waits for it. A task that runs
            // one transaction after another can therefore take collect_mtx again each time. Wait
            // for one tick at a time, so that this task sees when the other task has collected the
            // transaction that ready() needs.
            const bool expired = until && std::chrono::steady_clock::now() >= *until;
            if (!collect_mtx.try_lock(expired ? 0 : 1)) {
                if (expired) {
                    return ready();
                }
                continue;
            }
            std::unique_lock lk(collect_mtx, std::adopt_lock);
            if (ready()) {
                return true;
            }
            if (!until) {
                collect_one(handle, portMAX_DELAY);
            } else if (!idfxx::retry_until(*until, [&](TickType_t ticks) {
                           return collect_one(handle, ticks);
                       })) {
                return false;
            }
        }
        return true;
    }

    // Queues a transaction with the driver, once this task can start transactions and a slot is
    // free. comp must stay valid until the transaction is collected.
    [[nodiscard]] result<void> start(
        spi_device_handle_t handle,
        const spi_transaction_ext_t& trans,
        std::shared_ptr<completion> comp,
        const deadline& until
    ) {
        std::unique_lock device_lk(device_mtx, std::defer_lock);
        if (!until) {
            device_lk.lock();
        } else if (!device_lk.try_lock_until(*until)) {
            return error(errc::timeout);
        }
        slot* s = nullptr;
        if (!collect_until(handle, until, [&] { return (s = find_free_slot()) != nullptr; })) {
            return error(errc::timeout);
        }
        s->idf_ext = trans;
        s->idf_ext.base.user = s;
        s->comp = std::move(comp);
        s->busy = true;
        // Does not block, because the driver's queue has room for every slot
        auto err = spi_device_queue_trans(handle, &s->idf_ext.base, portMAX_DELAY);
        if (err != ESP_OK) {
            s->comp.reset();
            s->busy = false;
            return error(err);
        }
        return {};
    }
};

static result<spi_device_handle_t> add_device(master_bus& bus, const master_device::config& cfg) {
    if (cfg.duty_cycle_pos == 0) {
        return error(errc::invalid_arg);
    }
    if (cfg.queue_size == 0) {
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
        .queue_size = static_cast<int>(cfg.queue_size),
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
          cfg.queue_size,
          cfg.flags.contains(device_flags::halfduplex)
      ) {}
#endif

result<master_device> master_device::make(master_bus& bus, const config& cfg) {
    return add_device(bus, cfg).transform([&](auto handle) {
        return master_device(
            &bus, handle, cfg.queue_size, cfg.flags.contains(device_flags::halfduplex)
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
            std::ignore = _async->collect_until(_handle, std::nullopt, [&] {
                return _async->all_slots_free();
            });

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
    // The driver reads the fields that follow the base only if a variable_* flag is set
    spi_transaction_ext_t ext{};
    auto& trans = ext.base;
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
    return fn(*this, ext);
}

result<void> master_device::_full_trans(const transaction& trans, _trans_fn fn) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    if (auto v = _validate_trans(trans); !v) {
        return v;
    }
    spi_transaction_ext_t ext;
    _prepare_idf_trans_ext(ext, trans);
    return fn(*this, ext);
}

result<void> master_device::_run_polling(master_device& dev, spi_transaction_ext_t& trans) {
    std::lock_guard lk(dev._async->device_mtx);
    return wrap(spi_device_polling_transmit(dev._handle, &trans.base));
}

// spi_device_transmit() must not be used here. It takes the next finished transaction of the device
// from the driver, and asserts that this is the transaction that it queued. That does not hold when
// another task also transmits, or when a transaction from queue_trans() is in flight.
result<void> master_device::_run_blocking(master_device& dev, spi_transaction_ext_t& trans) {
    completion comp;
    // Refers to comp without owning it. This function returns only after the transaction has been
    // collected, or if it did not start.
    std::shared_ptr<completion> comp_ref{std::shared_ptr<void>{}, &comp};
    if (auto r = dev._async->start(dev._handle, trans, std::move(comp_ref), std::nullopt); !r) {
        return r;
    }
    return dev._try_wait_for(comp, std::nullopt);
}

// =============================================================================
// Simple API (interrupt-based blocking)
// =============================================================================

result<void> master_device::try_transmit(idfxx::byte_view tx_data) {
    return _simple_trans(tx_data, {}, _run_blocking);
}

result<void> master_device::try_receive(idfxx::byte_span rx_data) {
    return _simple_trans({}, rx_data, _run_blocking);
}

result<void> master_device::try_transfer(idfxx::byte_view tx_data, idfxx::byte_span rx_data) {
    return _simple_trans(tx_data, rx_data, _run_blocking);
}

// =============================================================================
// Full transaction API (interrupt-based blocking)
// =============================================================================

result<void> master_device::try_transmit(const transaction& trans) {
    return _full_trans(trans, _run_blocking);
}

// =============================================================================
// Polling API
// =============================================================================

result<void> master_device::try_polling_transmit(idfxx::byte_view tx_data) {
    return _simple_trans(tx_data, {}, _run_polling);
}

result<void> master_device::try_polling_receive(idfxx::byte_span rx_data) {
    return _simple_trans({}, rx_data, _run_polling);
}

result<void>
master_device::try_polling_transfer(idfxx::byte_view tx_data, idfxx::byte_span rx_data) {
    return _simple_trans(tx_data, rx_data, _run_polling);
}

result<void> master_device::try_polling_transmit(const transaction& trans) {
    return _full_trans(trans, _run_polling);
}

// =============================================================================
// Async queue API
// =============================================================================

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

    spi_transaction_ext_t ext;
    _prepare_idf_trans_ext(ext, trans);
    auto comp = std::make_shared<completion>();
    // Created before the transaction starts, so that nothing is in flight if an allocation fails
    idfxx::future<void> future{
        [dev = this, comp](std::optional<std::chrono::milliseconds> t) -> result<void> {
            return dev->_try_wait_for(*comp, t);
        },
        [dev = this, comp]() noexcept -> bool { return dev->_is_finished(*comp); }
    };
    auto deadline = timeout.transform([](auto t) { return idfxx::detail::deadline_after(t); });
    return _async->start(_handle, ext, std::move(comp), deadline).transform([&] {
        return std::move(future);
    });
}

result<void> master_device::_try_wait_for(
    const completion& comp,
    std::optional<std::chrono::milliseconds> timeout
) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    auto deadline = timeout.transform([](auto t) { return idfxx::detail::deadline_after(t); });
    if (!_async->collect_until(_handle, deadline, [&] { return comp.is_done(); })) {
        return error(errc::timeout);
    }
    return comp.outcome();
}

bool master_device::_is_finished(const completion& comp) noexcept {
    if (_handle == nullptr) {
        return comp.is_done();
    }
    // A finished transaction is only done once it is collected
    return _async->collect_until(_handle, std::chrono::steady_clock::now(), [&] {
        return comp.is_done();
    });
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

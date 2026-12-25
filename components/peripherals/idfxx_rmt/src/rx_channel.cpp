// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "common.hpp"
#include "wait_list.hpp"

#include <idfxx/rmt.hpp>

#include <atomic>
#include <chrono>
#include <driver/rmt_rx.h>
#include <esp_log.h>
#include <limits>
#include <memory>
#include <utility>

namespace idfxx::rmt {

using internal::status;
using internal::TAG;

// Where the end of one reception is reported: its outcome and its symbols. A transfer owns it on
// the heap. A blocking receive() holds it for the length of the call: in internal RAM with
// CONFIG_RMT_RX_ISR_CACHE_SAFE, otherwise on the calling task's stack. The channel points to the
// cell of the reception in progress, and the reception's end is written to that cell once. As a
// result, each transfer keeps its own result after a later reception starts. The interrupt
// handler writes to it, so a transfer's cell is in internal RAM.
struct rx_channel::cell : internal::internal_ram {
    std::atomic<status> outcome{status::pending};
    symbol* symbols = nullptr;
    size_t count = 0;
};

// In internal RAM: the interrupt handler uses the lock, the cell pointer and the wait list.
struct rx_channel::state : internal::internal_ram {
    explicit state(const config& c)
        : pin(c.pin.get()) {}

    state(const state&) = delete;
    state& operator=(const state&) = delete;

    idfxx::gpio pin;
    quanta::frequency::hertz resolution{}; // the rate that the driver set
    internal::channel_core core;
    portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
    cell* current = nullptr; // guarded by lock: the cell of the reception in progress
    internal::wait_list<internal::rx_cache_safe> waiters;

    static bool on_recv_done(rmt_channel_handle_t, const rmt_rx_done_event_data_t*, void*);

    [[nodiscard]] bool is_current(const cell* c) {
        portENTER_CRITICAL(&lock);
        const bool b = current == c;
        portEXIT_CRITICAL(&lock);
        return b;
    }

    // Ends the reception in progress, if any, as canceled. The driver stores the channel's state
    // as ENABLE before it calls on_recv_done(). The channel waits for such a late on_recv_done()
    // before it calls this, so that it can't end the next reception with this one's symbols.
    void cancel_current() {
        portENTER_CRITICAL(&lock);
        if (cell* c = std::exchange(current, nullptr)) {
            c->outcome.store(status::canceled, std::memory_order_release);
        }
        portEXIT_CRITICAL(&lock);
        waiters.notify();
    }

    // Detaches a cell that will be freed, so that the interrupt handler can't write to it.
    void detach(const cell* c) {
        portENTER_CRITICAL(&lock);
        if (current == c) {
            current = nullptr;
        }
        portEXIT_CRITICAL(&lock);
    }

    // Stops the reception of a cell if it is in progress. The driver can't stop a reception on its
    // own, so this disables the channel and enables it again.
    result<void> stop_if_current(const cell* c) {
        if (!is_current(c)) {
            return {};
        }
        return core.restart([&] { cancel_current(); });
    }

    result<void> disable() {
        return core.disable([&] { cancel_current(); });
    }

    [[nodiscard]] bool shutdown() noexcept {
        return core.shutdown([&] { cancel_current(); });
    }

    // Waits until the reception of a cell ends, or the timeout has passed.
    result<std::span<symbol>>
    wait_for_cell(cell& c, std::optional<std::chrono::milliseconds> timeout) {
        const auto ended = [&] {
            return c.outcome.load(std::memory_order_acquire) != status::pending;
        };
        if (!waiters.wait(ended, timeout)) {
            return error(errc::timeout);
        }
        if (auto r = internal::status_result(c.outcome.load(std::memory_order_acquire)); !r) {
            return error(r.error());
        }
        return std::span<symbol>{c.symbols, c.count};
    }
};

// Defined out of the class, so that it is not inline. An inline function with a section
// attribute keeps its literals in a separate section, which the linker can place in flash or out
// of the reach of the code.
bool IRAM_ATTR rx_channel::state::on_recv_done(
    rmt_channel_handle_t,
    const rmt_rx_done_event_data_t* edata,
    void* user_ctx
) {
    auto* s = static_cast<state*>(user_ctx);
    portENTER_CRITICAL_ISR(&s->lock);
    cell* c = s->current;
    s->current = nullptr;
    if (c) {
        c->symbols = reinterpret_cast<symbol*>(edata->received_symbols);
        c->count = edata->num_symbols;
        c->outcome.store(status::done, std::memory_order_release);
    }
    portEXIT_CRITICAL_ISR(&s->lock);
    return c && s->waiters.notify_from_isr();
}

void rx_channel::_state_deleter::operator()(state* s) const noexcept {
    if (s->shutdown()) {
        delete s;
    } else {
        // The interrupt handler can still use the state, so it must not be freed.
        ESP_LOGE(TAG, "failed to delete an RX channel; its memory is leaked");
    }
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
rx_channel::rx_channel(config cfg)
    : rx_channel(unwrap(make(std::move(cfg)))) {}
#endif

rx_channel::rx_channel(_state_ptr s) noexcept
    : _state(std::move(s)) {}

result<rx_channel> rx_channel::make(config cfg) {
    if (!cfg.pin->is_connected()) {
        return error(errc::invalid_arg);
    }
    auto resolution = internal::to_idf_resolution(cfg.resolution.get());
    if (!resolution) {
        return error(resolution.error());
    }
    auto priority = idfxx::detail::to_idf_intr_priority(cfg.intr_level);
    if (!priority) {
        return error(priority.error());
    }

    _state_ptr s{new state(cfg)};

    rmt_rx_channel_config_t c{};
    c.gpio_num = cfg.pin->idf_num();
    c.clk_src = internal::to_idf(cfg.clk_source);
    c.resolution_hz = *resolution;
    c.mem_block_symbols = cfg.mem_block_symbols;
    c.intr_priority = *priority;
    c.flags.invert_in = cfg.invert;
#if SOC_RMT_SUPPORT_DMA
    c.flags.with_dma = cfg.dma;
#endif
#if SOC_RMT_SUPPORT_SLEEP_RETENTION
    c.flags.allow_pd = cfg.allow_power_down;
#endif
    if (auto r = wrap(rmt_new_rx_channel(&c, &s->core.handle)); !r) {
        ESP_LOGD(TAG, "rmt_new_rx_channel failed: %s", esp_err_to_name(r.error().value()));
        return error(r.error());
    }
    auto set_resolution = internal::channel_resolution(s->core.handle);
    if (!set_resolution) {
        return error(set_resolution.error());
    }
    s->resolution = *set_resolution;

    rmt_rx_event_callbacks_t cbs{};
    cbs.on_recv_done = &state::on_recv_done;
    if (auto r = wrap(rmt_rx_register_event_callbacks(s->core.handle, &cbs, s.get())); !r) {
        return error(r.error());
    }
    if (auto r = s->core.enable(); !r) {
        return error(r.error());
    }
    return rx_channel{std::move(s)};
}

rx_channel::~rx_channel() = default;
rx_channel::rx_channel(rx_channel&& other) noexcept = default;
rx_channel& rx_channel::operator=(rx_channel&& other) noexcept = default;

idfxx::gpio rx_channel::pin() const noexcept {
    return _state->pin;
}

quanta::frequency::hertz rx_channel::resolution() const noexcept {
    return _state->resolution;
}

bool rx_channel::enabled() const noexcept {
    return _state->core.enabled;
}

result<void> rx_channel::try_enable() {
    return _state->core.enable();
}

result<void> rx_channel::try_disable() {
    return _state->disable();
}

#if IDFXX_RMT_SUPPORTS_RX_CARRIER
result<void> rx_channel::try_set_carrier(const std::optional<carrier>& c) {
    std::optional<internal::carrier_fields> fields;
    if (c) {
        fields = internal::carrier_fields{c->frequency.get(), c->duty_cycle, c->modulated_level};
    }
    return internal::apply_carrier(_state->core.handle, fields, false);
}
#endif

result<void> rx_channel::_start(std::span<symbol> buffer, const receive_options& options, cell* c) {
    auto& s = *_state;
    const bool valid = !buffer.empty() && options.min_pulse.count() >= 0 &&
        options.idle_threshold->count() > 0 &&
        options.min_pulse.count() <= std::numeric_limits<uint32_t>::max() &&
        options.idle_threshold->count() <= std::numeric_limits<uint32_t>::max();

    // The busy check and the claim of the channel are one step.
    portENTER_CRITICAL(&s.lock);
    const bool busy = !s.core.enabled || s.current != nullptr;
    if (!busy && valid) {
        s.current = c;
    }
    portEXIT_CRITICAL(&s.lock);
    if (busy) {
        return error(errc::invalid_state);
    }
    if (!valid) {
        return error(errc::invalid_arg);
    }

    rmt_receive_config_t rc{};
    rc.signal_range_min_ns = static_cast<uint32_t>(options.min_pulse.count());
    rc.signal_range_max_ns = static_cast<uint32_t>(options.idle_threshold->count());
    if (auto r = wrap(rmt_receive(s.core.handle, buffer.data(), buffer.size_bytes(), &rc)); !r) {
        s.detach(c);
        return error(r.error());
    }
    return {};
}

result<rx_channel::transfer>
rx_channel::try_start_receive(std::span<symbol> buffer, const receive_options& options) {
    auto c = std::make_unique<cell>();
    if (auto r = _start(buffer, options, c.get()); !r) {
        return error(r.error());
    }
    return transfer{_state.get(), std::move(c)};
}

result<std::span<symbol>> rx_channel::_try_receive(
    std::span<symbol> buffer,
    const receive_options& options,
    std::chrono::milliseconds timeout
) {
    auto& s = *_state;
    internal::isr_object<cell, internal::rx_cache_safe> storage;
    cell& c = storage.get();
    if (auto r = _start(buffer, options, &c); !r) {
        return error(r.error());
    }
    auto symbols = s.wait_for_cell(c, timeout);
    if (symbols || symbols.error() != errc::timeout) {
        return symbols;
    }
    // Stop the reception, so that the driver stops writing to the buffer and the channel can
    // start the next reception.
    if (auto r = s.stop_if_current(&c); !r) {
        ESP_LOGE(TAG, "failed to stop a reception: %s", r.error().message().c_str());
        s.detach(&c);
    }
    if (c.outcome.load(std::memory_order_acquire) == status::done) {
        // The reception ended while it was being stopped.
        return std::span<symbol>{c.symbols, c.count};
    }
    return symbols;
}

// ======================================================================
// transfer
// ======================================================================

rx_channel::transfer::transfer(state* s, std::unique_ptr<cell> c) noexcept
    : _state(s)
    , _cell(std::move(c)) {}

void rx_channel::transfer::_finish() noexcept {
    if (!_cell) {
        return;
    }
    if (!done()) {
        if (auto r = try_stop(); !r) {
            ESP_LOGE(TAG, "failed to stop a reception: %s", r.error().message().c_str());
        }
        // The interrupt handler must not write to the cell after it is freed.
        _state->detach(_cell.get());
    }
    _cell.reset();
    _state = nullptr;
}

rx_channel::transfer::~transfer() {
    _finish();
}

rx_channel::transfer::transfer(transfer&& other) noexcept
    : _state(std::exchange(other._state, nullptr))
    , _cell(std::move(other._cell)) {}

rx_channel::transfer& rx_channel::transfer::operator=(transfer&& other) noexcept {
    if (this != &other) {
        _finish();
        _state = std::exchange(other._state, nullptr);
        _cell = std::move(other._cell);
    }
    return *this;
}

bool rx_channel::transfer::done() const noexcept {
    return _cell->outcome.load(std::memory_order_acquire) != status::pending;
}

result<std::span<symbol>> rx_channel::transfer::try_wait() {
    return _state->wait_for_cell(*_cell, std::nullopt);
}

result<std::span<symbol>> rx_channel::transfer::_try_wait_for(std::chrono::milliseconds timeout) {
    return _state->wait_for_cell(*_cell, timeout);
}

result<void> rx_channel::transfer::try_stop() {
    return _state->stop_if_current(_cell.get());
}

} // namespace idfxx::rmt

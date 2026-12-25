// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "common.hpp"
#include "wait_list.hpp"

#include <idfxx/detail/isr_barrier.hpp>
#include <idfxx/rmt.hpp>

#include <atomic>
#include <driver/rmt_encoder.h>
#include <driver/rmt_tx.h>
#include <esp_log.h>
#include <esp_memory_utils.h>
#include <limits>
#include <memory>
#include <tuple>
#include <utility>

namespace idfxx::rmt {

using internal::status;
using internal::TAG;

// Where the end of one transmission is reported. A transfer owns it on the heap. A blocking
// transmit() holds it for the length of the call: in internal RAM with
// CONFIG_RMT_TX_ISR_CACHE_SAFE, otherwise on the calling task's stack. The record points to it
// until the transmission ends, or until its owner detaches it. The interrupt handler writes to it,
// so a transfer's cell is in internal RAM.
struct tx_channel::cell : internal::internal_ram {
    std::atomic<status> outcome{status::pending};
};

// One transmission that the driver holds. The channel passes a pointer to the record as the
// driver's payload, so that the dispatch encoder knows which transmission it encodes.
//
// State and transitions (all of the guarded fields change under state::lock):
// - _start() fills the record and sets `in_driver` before it queues the record.
// - The dispatch encoder sets `started` on the first call of the transmission.
// - The record ends exactly once, by whichever comes first:
//   - on_trans_done() (interrupt handler) releases the oldest started record as done.
//   - disable() and stop() release the started records as canceled, after disable_channel() has
//     waited for any interrupt handler that was running.
//   - A transfer that is destroyed while its channel is disabled cancels its record if the record
//     has not started: the record encodes nothing when the channel is enabled again, and then
//     ends as above. The transfer detaches its cell at once and reports canceled.
//   Releasing a record clears `in_driver` and `started`, and stores the result in the cell.
struct tx_channel::record : internal::internal_ram {
    // Guarded by state::lock.
    rmt_encoder_t* encoder = nullptr;
    const void* data = nullptr;
    size_t size = 0;
    bool forever = false;
    bool in_driver = false; // the driver holds the record
    bool started = false;   // the driver has started the transmission
    bool canceled = false;  // the transmission encodes nothing
    cell* result = nullptr; // where the end is reported, if a transfer or transmit() waits for it
};

// In internal RAM: the interrupt handler and the dispatch encoder use the dispatch encoder, the
// lock, the records and the wait list.
struct tx_channel::state : internal::internal_ram {
    // The driver calls this encoder for every transmission. It records that the transmission has
    // started, then calls the transmission's own encoder. A canceled transmission encodes nothing,
    // so that the driver ends it at once.
    struct dispatch_encoder {
        rmt_encoder_t base{};
        state* owner = nullptr;
        bool needs_reset = true;
        bool skip = false;
    };

    explicit state(const config& c)
        : pin(c.pin.get())
        , invert(c.invert) {}

    ~state() {
        if (copy) {
            rmt_del_encoder(copy);
        }
    }

    state(const state&) = delete;
    state& operator=(const state&) = delete;

    idfxx::gpio pin;
    bool invert;
    quanta::frequency::hertz resolution{}; // the rate that the driver set
    internal::channel_core core;
    rmt_encoder_handle_t copy = nullptr;
    dispatch_encoder dispatch;

    // The records, used in turn, so that their order is the driver's order. There are
    // queue_depth + 2 of them. When _start() fills the record at `tail`, the driver holds at most
    // queue_depth transmissions, and at most one more record waits for on_trans_done() (the
    // driver marks a transmission complete just before it calls on_trans_done()). Those are the
    // newest records, so the record at `tail` is free. _start() still waits until it is free.
    std::unique_ptr<record[]> record_storage;
    record* records = nullptr; // a plain pointer, so that the interrupt handler can index it
    size_t record_count = 0;
    size_t head = 0; // guarded by lock: the oldest record that the driver holds
    size_t tail = 0; // the next record to fill

    // Guarded by lock. Set while disable() or stop() disables the channel.
    //
    // The driver's interrupt handler starts the next transmission after the one before it ends.
    // It sets the channel's state to RUN before it starts the hardware and encodes the first
    // symbols. If rmt_disable() runs on another core in that window, it succeeds and gives the
    // transmission up, but the handler then encodes it, enables the TX interrupts and starts the
    // hardware. Later refills would read data that its owner may have freed after the
    // transmission was reported canceled. While this flag is set, the dispatch encoder encodes
    // nothing for a transmission that starts, so the hardware sends only the end marker and no
    // data is read.
    //
    // A transmission started with loop_forever that starts in that window repeats the end marker
    // until the next transmission starts or the channel is deleted. It sends no data, and the pin
    // stays at the end level.
    bool disabling = false;
    portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
    internal::wait_list<internal::tx_cache_safe> waiters;

    // Under lock. Ends a record that the driver no longer holds.
    static void release(record& r, status s);

    static size_t dispatch_encode(
        rmt_encoder_t* e,
        rmt_channel_handle_t channel,
        const void* payload,
        size_t size,
        rmt_encode_state_t* ret_state
    );
    static esp_err_t dispatch_reset(rmt_encoder_t* e);
    static esp_err_t dispatch_del(rmt_encoder_t*) { return ESP_OK; }
    static bool
    on_trans_done(rmt_channel_handle_t, const rmt_tx_done_event_data_t*, void* user_ctx);

    [[nodiscard]] bool released(const record& r) {
        portENTER_CRITICAL(&lock);
        const bool b = !r.in_driver;
        portEXIT_CRITICAL(&lock);
        return b;
    }

    // The record of the transmission that loops forever, if the driver holds one. Such a
    // transmission is always the newest.
    [[nodiscard]] record* forever_record() {
        record& r = records[tail == 0 ? record_count - 1 : tail - 1];
        portENTER_CRITICAL(&lock);
        const bool forever = r.forever && r.in_driver;
        portEXIT_CRITICAL(&lock);
        return forever ? &r : nullptr;
    }

    // Waits until the transmission of a cell ends, or the timeout has passed.
    result<void> wait(cell& c, std::optional<std::chrono::milliseconds> timeout) {
        const auto ended = [&] {
            return c.outcome.load(std::memory_order_acquire) != status::pending;
        };
        if (!waiters.wait(ended, timeout)) {
            return error(errc::timeout);
        }
        return internal::status_result(c.outcome.load(std::memory_order_acquire));
    }

    // Cancels a record that the driver holds but has not started. Returns false if the record has
    // started or ended, or no longer reports to `c`.
    bool cancel_queued(record& rec, cell& c) {
        portENTER_CRITICAL(&lock);
        const bool queued = rec.result == &c && rec.in_driver && !rec.started;
        if (queued) {
            rec.canceled = true;
            rec.result = nullptr;
            c.outcome.store(status::canceled, std::memory_order_release);
        }
        portEXIT_CRITICAL(&lock);
        return queued;
    }

    // Called after the channel is disabled and no interrupt handler runs. Ends the started
    // records as canceled: on_trans_done() has run for every record that completed, so the
    // started records are the ones that the driver stopped. Then ends the disabling window.
    void release_started() {
        portENTER_CRITICAL(&lock);
        for (size_t i = 0; i < record_count; ++i) {
            auto& r = records[head];
            if (!r.in_driver || !r.started) {
                break;
            }
            release(r, status::canceled);
            if (++head == record_count) {
                head = 0;
            }
        }
        disabling = false;
        portEXIT_CRITICAL(&lock);
        waiters.notify();
    }

    // Runs op() while the disabling window is open.
    template<typename Op>
    result<void> while_disabling(Op op) {
        portENTER_CRITICAL(&lock);
        disabling = true;
        portEXIT_CRITICAL(&lock);
        auto r = op();
        if (!r) {
            portENTER_CRITICAL(&lock);
            disabling = false;
            portEXIT_CRITICAL(&lock);
        }
        return r;
    }

    result<void> disable() {
        if (!core.enabled) {
            return {};
        }
        return while_disabling([&] { return core.disable([&] { release_started(); }); });
    }

    [[nodiscard]] bool shutdown() noexcept {
        if (core.enabled) {
            portENTER_CRITICAL(&lock);
            disabling = true;
            portEXIT_CRITICAL(&lock);
        }
        return core.shutdown([&] { release_started(); });
    }

    result<void> enable() {
        if (auto r = core.enable(); !r) {
            return r;
        }
        // A transmission that loops forever and was canceled while the channel was disabled
        // encodes nothing, but repeats that nothing until it is stopped. Stop it when it starts.
        if (record* f = forever_record()) {
            portENTER_CRITICAL(&lock);
            const bool canceled = f->canceled;
            portEXIT_CRITICAL(&lock);
            if (canceled) {
                return stop(*f);
            }
        }
        return {};
    }

    // Stops a transmission that loops forever, once it has started. No transmission can be
    // queued after it, so stopping the channel stops only this one. The channel stays enabled.
    result<void> stop(record& f) {
        // The driver starts a transmission in the interrupt handler call that ends the one before
        // it, right after on_trans_done() wakes this task, or in rmt_transmit() or rmt_enable()
        // when nothing is ahead of it. Wait until the record is the oldest that the driver holds.
        waiters.wait(
            [&] {
                portENTER_CRITICAL(&lock);
                const bool b = !f.in_driver || &records[head] == &f;
                portEXIT_CRITICAL(&lock);
                return b;
            },
            std::nullopt
        );
        // The dispatch encoder marks the record started before the driver starts the hardware.
        // When the interrupt handler on another core starts the record, the barrier waits until
        // the handler has returned and the hardware runs. Otherwise rmt_disable() could run in
        // the middle of the start, and the handler would then start the hardware of a disabled
        // channel. A transmission that loops forever raises no more interrupts after that.
        idfxx::detail::isr_barrier();
        portENTER_CRITICAL(&lock);
        const bool running = f.in_driver && f.started;
        portEXIT_CRITICAL(&lock);
        if (!running) {
            return {};
        }
        return while_disabling([&] { return core.restart([&] { release_started(); }); });
    }
};

// The functions that run in the interrupt handler or the encoder are defined out of the class, so
// that they are not inline. An inline function with a section attribute keeps its literals in a
// separate section, which the linker can place in flash or out of the reach of the code.

void IRAM_ATTR tx_channel::state::release(record& r, status s) {
    if (r.result) {
        r.result->outcome.store(s, std::memory_order_release);
        r.result = nullptr;
    }
    r.in_driver = false;
    r.started = false;
}

RMT_ENCODER_FUNC_ATTR size_t tx_channel::state::dispatch_encode(
    rmt_encoder_t* e,
    rmt_channel_handle_t channel,
    const void* payload,
    size_t,
    rmt_encode_state_t* ret_state
) {
    auto* d = reinterpret_cast<dispatch_encoder*>(e);
    auto* rec = static_cast<record*>(const_cast<void*>(payload));
    if (d->needs_reset) {
        // The first call of a transmission.
        d->needs_reset = false;
        portENTER_CRITICAL_SAFE(&d->owner->lock);
        rec->started = true;
        d->skip = rec->canceled || d->owner->disabling;
        portEXIT_CRITICAL_SAFE(&d->owner->lock);
        if (!d->skip) {
            rec->encoder->reset(rec->encoder);
        }
    }
    if (d->skip) {
        *ret_state = RMT_ENCODING_COMPLETE;
        return 0;
    }
    return rec->encoder->encode(rec->encoder, channel, rec->data, rec->size, ret_state);
}

RMT_ENCODER_FUNC_ATTR esp_err_t tx_channel::state::dispatch_reset(rmt_encoder_t* e) {
    reinterpret_cast<dispatch_encoder*>(e)->needs_reset = true;
    return ESP_OK;
}

bool IRAM_ATTR tx_channel::state::on_trans_done(
    rmt_channel_handle_t,
    const rmt_tx_done_event_data_t*,
    void* user_ctx
) {
    auto* s = static_cast<state*>(user_ctx);
    // The driver ends its transmissions in order, so this one is the oldest record that the
    // driver holds. Another core can start the next transmission before this runs, so the record
    // is found by its order, not by which record started last. disable() and stop() wait for this
    // function before they release records, so it never runs after them.
    bool released = false;
    portENTER_CRITICAL_ISR(&s->lock);
    auto& r = s->records[s->head];
    if (r.in_driver && r.started) {
        release(r, status::done);
        if (++s->head == s->record_count) {
            s->head = 0;
        }
        released = true;
    }
    portEXIT_CRITICAL_ISR(&s->lock);
    return released && s->waiters.notify_from_isr();
}

void tx_channel::_state_deleter::operator()(state* s) const noexcept {
    if (s->shutdown()) {
        delete s;
    } else {
        // The interrupt handler can still use the state, so it must not be freed.
        ESP_LOGE(TAG, "failed to delete a TX channel; its memory is leaked");
    }
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
tx_channel::tx_channel(config cfg)
    : tx_channel(unwrap(make(std::move(cfg)))) {}
#endif

tx_channel::tx_channel(_state_ptr s) noexcept
    : _state(std::move(s)) {}

result<tx_channel> tx_channel::make(config cfg) {
    if (!cfg.pin->is_connected() || !cfg.pin->is_output_capable()) {
        return error(errc::invalid_arg);
    }
    auto resolution = internal::to_idf_resolution(cfg.resolution.get());
    if (!resolution) {
        return error(resolution.error());
    }
    if (cfg.queue_depth == 0) {
        return error(errc::invalid_arg);
    }
    auto priority = idfxx::detail::to_idf_intr_priority(cfg.intr_level);
    if (!priority) {
        return error(priority.error());
    }

    _state_ptr s{new state(cfg)};
    s->record_count = cfg.queue_depth + 2;
    s->record_storage = std::make_unique<record[]>(s->record_count);
    s->records = s->record_storage.get();
    s->dispatch.base.encode = &state::dispatch_encode;
    s->dispatch.base.reset = &state::dispatch_reset;
    s->dispatch.base.del = &state::dispatch_del;
    s->dispatch.owner = s.get();

    rmt_copy_encoder_config_t copy_cfg{};
    if (auto r = wrap(rmt_new_copy_encoder(&copy_cfg, &s->copy)); !r) {
        return error(r.error());
    }

    rmt_tx_channel_config_t c{};
    c.gpio_num = cfg.pin->idf_num();
    c.clk_src = internal::to_idf(cfg.clk_source);
    c.resolution_hz = *resolution;
    c.mem_block_symbols = cfg.mem_block_symbols;
    c.trans_queue_depth = cfg.queue_depth;
    c.intr_priority = *priority;
    c.flags.invert_out = cfg.invert;
#if SOC_RMT_SUPPORT_DMA
    c.flags.with_dma = cfg.dma;
#endif
#if SOC_RMT_SUPPORT_SLEEP_RETENTION
    c.flags.allow_pd = cfg.allow_power_down;
#endif
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 2)
    c.flags.init_level = std::to_underlying(cfg.initial_level);
#endif
    if (auto r = wrap(rmt_new_tx_channel(&c, &s->core.handle)); !r) {
        ESP_LOGD(TAG, "rmt_new_tx_channel failed: %s", esp_err_to_name(r.error().value()));
        return error(r.error());
    }
    auto set_resolution = internal::channel_resolution(s->core.handle);
    if (!set_resolution) {
        return error(set_resolution.error());
    }
    s->resolution = *set_resolution;

    rmt_tx_event_callbacks_t cbs{};
    cbs.on_trans_done = &state::on_trans_done;
    if (auto r = wrap(rmt_tx_register_event_callbacks(s->core.handle, &cbs, s.get())); !r) {
        return error(r.error());
    }
    if (auto r = s->core.enable(); !r) {
        return error(r.error());
    }
    return tx_channel{std::move(s)};
}

tx_channel::~tx_channel() = default;
tx_channel::tx_channel(tx_channel&& other) noexcept = default;
tx_channel& tx_channel::operator=(tx_channel&& other) noexcept = default;

idfxx::gpio tx_channel::pin() const noexcept {
    return _state->pin;
}

quanta::frequency::hertz tx_channel::resolution() const noexcept {
    return _state->resolution;
}

bool tx_channel::enabled() const noexcept {
    return _state->core.enabled;
}

result<void> tx_channel::try_enable() {
    return _state->enable();
}

result<void> tx_channel::try_disable() {
    return _state->disable();
}

result<void> tx_channel::try_set_carrier(const std::optional<carrier>& c) {
    std::optional<internal::carrier_fields> fields;
    if (c) {
        fields = internal::carrier_fields{c->frequency.get(), c->duty_cycle, c->modulated_level};
    }
    return internal::apply_carrier(_state->core.handle, fields, c && c->always_on);
}

result<void> tx_channel::try_switch_gpio(idfxx::gpio pin) {
    return try_switch_gpio(pin, _state->invert);
}

result<void> tx_channel::try_switch_gpio(idfxx::gpio pin, bool invert) {
    auto& s = *_state;
    if (s.core.enabled) {
        return error(errc::invalid_state);
    }
    if (!pin.is_output_capable()) {
        return error(errc::invalid_arg);
    }
    if (auto r = wrap(rmt_tx_switch_gpio(s.core.handle, pin.idf_num(), invert)); !r) {
        return r;
    }
    s.pin = pin;
    s.invert = invert;
    return {};
}

result<tx_channel::record*>
tx_channel::_start(rmt_encoder_t* enc, byte_view data, level end_level, int loop_count, cell* c) {
    auto& s = *_state;
    if (!s.core.enabled || s.forever_record()) {
        return error(errc::invalid_state);
    }
    if (data.empty()) {
        return error(errc::invalid_arg);
    }
#if CONFIG_RMT_TX_ISR_CACHE_SAFE
    // The encoder reads the data while the flash cache can be disabled.
    if (!esp_ptr_internal(data.data())) {
        return error(errc::invalid_arg);
    }
#endif

    // Claims the record at `tail`. It is free unless an on_trans_done() is still to come.
    record& rec = s.records[s.tail];
    for (;;) {
        portENTER_CRITICAL(&s.lock);
        const bool free = !rec.in_driver;
        if (free) {
            rec.encoder = enc;
            rec.data = data.data();
            rec.size = data.size();
            rec.forever = loop_count < 0;
            rec.in_driver = true;
            rec.started = false;
            rec.canceled = false;
            rec.result = c;
        }
        portEXIT_CRITICAL(&s.lock);
        if (free) {
            break;
        }
        s.waiters.wait([&] { return s.released(rec); }, std::nullopt);
    }

    rmt_transmit_config_t tc{};
    tc.loop_count = loop_count;
    tc.flags.eot_level = std::to_underlying(end_level);
    if (auto r = wrap(rmt_transmit(s.core.handle, &s.dispatch.base, &rec, sizeof(rec), &tc)); !r) {
        portENTER_CRITICAL(&s.lock);
        rec.in_driver = false;
        rec.result = nullptr;
        portEXIT_CRITICAL(&s.lock);
        return error(r.error());
    }
    if (++s.tail == s.record_count) {
        s.tail = 0;
    }
    return &rec;
}

result<tx_channel::transfer>
tx_channel::_start_transfer(rmt_encoder_t* enc, byte_view data, level end_level, int loop_count) {
    auto c = std::make_unique<cell>();
    auto rec = _start(enc, data, end_level, loop_count, c.get());
    if (!rec) {
        return error(rec.error());
    }
    return transfer{_state.get(), *rec, std::move(c), loop_count < 0};
}

result<void>
tx_channel::_transmit(rmt_encoder_t* enc, byte_view data, level end_level, int loop_count) {
    internal::isr_object<cell, internal::tx_cache_safe> storage;
    cell& c = storage.get();
    if (auto rec = _start(enc, data, end_level, loop_count, &c); !rec) {
        return error(rec.error());
    }
    return _state->wait(c, std::nullopt);
}

namespace {

// Checks the options' loop count, and converts it to the driver's: 0 sends the symbols once.
result<int> to_driver_loop_count(const transmit_options& options) {
#if SOC_RMT_SUPPORT_TX_LOOP_COUNT
    if (options.loop_count == 0 ||
        options.loop_count > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
        return error(errc::invalid_arg);
    }
    return options.loop_count == 1 ? 0 : static_cast<int>(options.loop_count);
#else
    (void)options;
    return 0;
#endif
}

} // namespace

result<void>
tx_channel::try_transmit(encoder& enc, byte_view data, const transmit_options& options) {
    auto loops = to_driver_loop_count(options);
    if (!loops) {
        return error(loops.error());
    }
    return _transmit(enc._handle(), data, options.end_level, *loops);
}

result<void>
tx_channel::try_transmit(std::span<const symbol> symbols, const transmit_options& options) {
    auto loops = to_driver_loop_count(options);
    if (!loops) {
        return error(loops.error());
    }
    return _transmit(_state->copy, byte_view{std::as_bytes(symbols)}, options.end_level, *loops);
}

result<tx_channel::transfer>
tx_channel::try_start_transmit(encoder& enc, byte_view data, const transmit_options& options) {
    auto loops = to_driver_loop_count(options);
    if (!loops) {
        return error(loops.error());
    }
    return _start_transfer(enc._handle(), data, options.end_level, *loops);
}

result<tx_channel::transfer>
tx_channel::try_start_transmit(std::span<const symbol> symbols, const transmit_options& options) {
    auto loops = to_driver_loop_count(options);
    if (!loops) {
        return error(loops.error());
    }
    return _start_transfer(
        _state->copy, byte_view{std::as_bytes(symbols)}, options.end_level, *loops
    );
}

result<tx_channel::transfer>
tx_channel::try_start_transmit(encoder& enc, byte_view data, loop_forever_t) {
    return _start_transfer(enc._handle(), data, level::low, -1);
}

result<tx_channel::transfer>
tx_channel::try_start_transmit(std::span<const symbol> symbols, loop_forever_t) {
    return _start_transfer(_state->copy, byte_view{std::as_bytes(symbols)}, level::low, -1);
}

// ======================================================================
// transfer
// ======================================================================

tx_channel::transfer::transfer(
    state* s,
    record* rec,
    std::unique_ptr<cell> c,
    bool forever
) noexcept
    : _state(s)
    , _record(rec)
    , _cell(std::move(c))
    , _forever(forever) {}

tx_channel::transfer::~transfer() {
    _finish();
}

tx_channel::transfer::transfer(transfer&& other) noexcept
    : _state(std::exchange(other._state, nullptr))
    , _record(std::exchange(other._record, nullptr))
    , _cell(std::move(other._cell))
    , _forever(other._forever) {}

tx_channel::transfer& tx_channel::transfer::operator=(transfer&& other) noexcept {
    if (this != &other) {
        _finish();
        _state = std::exchange(other._state, nullptr);
        _record = std::exchange(other._record, nullptr);
        _cell = std::move(other._cell);
        _forever = other._forever;
    }
    return *this;
}

void tx_channel::transfer::_finish() noexcept {
    if (!_cell) {
        return;
    }
    auto& s = *_state;
    // A transmission in the queue of a disabled channel would start only when the channel is
    // enabled again, so it is canceled instead of waited for.
    if (!done() && !s.core.enabled) {
        s.cancel_queued(*_record, *_cell);
    }
    if (!done()) {
        if (_forever) {
            if (auto r = try_stop(); !r) {
                ESP_LOGE(TAG, "failed to stop a transmission: %s", r.error().message().c_str());
            }
        } else {
            std::ignore = try_wait();
        }
    }
    // The record must not report to the cell after it is freed. It reports to it only until the
    // transmission ends, so this is needed only if stopping the transmission failed.
    if (!done()) {
        portENTER_CRITICAL(&s.lock);
        if (_record->result == _cell.get()) {
            _record->result = nullptr;
        }
        portEXIT_CRITICAL(&s.lock);
    }
    _cell.reset();
    _state = nullptr;
    _record = nullptr;
}

bool tx_channel::transfer::done() const noexcept {
    return _cell->outcome.load(std::memory_order_acquire) != status::pending;
}

result<void> tx_channel::transfer::try_wait() {
    return _state->wait(*_cell, std::nullopt);
}

result<void> tx_channel::transfer::_try_wait_for(std::chrono::milliseconds timeout) {
    return _state->wait(*_cell, timeout);
}

result<void> tx_channel::transfer::try_stop() {
    if (!_forever) {
        return error(errc::invalid_state);
    }
    if (done()) {
        return {};
    }
    auto& s = *_state;
    if (!s.core.enabled) {
        // disable() ended a started transmission, so this one has not started. On the next
        // enable(), the channel stops it when it starts.
        s.cancel_queued(*_record, *_cell);
        s.waiters.notify();
        return {};
    }
    return s.stop(*_record);
}

#if IDFXX_RMT_SUPPORTS_SYNC_GROUP
rmt_channel_handle_t sync_group::_handle_of(const tx_channel& channel) noexcept {
    return channel._state->core.handle;
}
#endif

} // namespace idfxx::rmt

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/chrono>
#include <idfxx/epaper/color6_framebuffer>
#include <idfxx/epaper/events>
#include <idfxx/epaper/gray4_framebuffer>
#include <idfxx/epaper/mono_framebuffer>
#include <idfxx/epaper/panel>
#include <idfxx/sched>
#include <idfxx/timer>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <esp_log.h>
#ifdef CONFIG_PM_ENABLE
#include <esp_pm.h>
#endif
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <optional>
#include <tuple>

namespace idfxx::epaper {

namespace {

[[maybe_unused]] constexpr const char* TAG = "idfxx::epaper::panel";

// The longest single block on the semaphore of an armed busy_signal. A waiter
// then reads the line again, so that a missed interrupt delays the end of the
// wait by at most this long.
constexpr TickType_t max_armed_wait = std::max<TickType_t>(pdMS_TO_TICKS(50), 1);

} // namespace

// The BUSY interrupt state of a panel with refresh events.
//
// A refresh arms the signal once BUSY is asserted. The refresh then ends in
// one of three ways:
// - The interrupt, arm(), a waiter or the timer sees the line released. This
//   posts refresh_done.
// - The timer finds the line still busy when the panel's busy timeout has
//   passed since the refresh started. This posts refresh_timeout. Only the
//   timer does this. As a result, a refresh ends even if nothing waits for it.
// - A hardware reset, or the end of the panel, disarms the signal. This posts
//   nothing.
//
// `lock` makes each change of `armed` one step with the changes that go with
// it. While the signal is armed, and only then:
// - The BUSY interrupt is enabled.
// - The timer runs.
// - The panel holds the power-management lock that keeps the chip out of
//   automatic light sleep, in which the interrupt cannot fire.
//
// The end of a refresh is also one step under `lock`: it reads the line,
// clears `armed`, gives the semaphore and posts the event. As a result:
// - Each refresh posts at most one event.
// - A waiter that saw the release of an earlier refresh cannot end this one,
//   because the line reads busy again.
// - Once disarm() returns, no post is in progress, so the loop can be
//   destroyed after the panel.
struct panel::busy_signal {
    gpio busy;
    enum gpio::level busy_level;
    event_loop& loop;
    std::chrono::microseconds limit;
    StaticSemaphore_t released_storage;
    SemaphoreHandle_t released;
    portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
    std::atomic<bool> armed{false};
    timer::clock::time_point armed_at{};
#ifdef CONFIG_PM_ENABLE
    esp_pm_lock_handle_t no_light_sleep = nullptr;
#endif
    std::optional<timer> limit_timer;
    gpio::unique_isr_handle isr;

    busy_signal(
        gpio busy,
        enum gpio::level busy_level,
        event_loop& loop,
        std::chrono::milliseconds limit
    )
        : busy(busy)
        , busy_level(busy_level)
        , loop(loop)
        , limit(idfxx::detail::delay_microseconds(limit))
        , released(xSemaphoreCreateBinaryStatic(&released_storage)) {
#ifdef CONFIG_PM_ENABLE
        // The only failure is an allocation failure, which aborts.
        ESP_ERROR_CHECK(
            esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "epaper_busy", &no_light_sleep)
        );
#endif
    }

    busy_signal(const busy_signal&) = delete;
    busy_signal& operator=(const busy_signal&) = delete;

    ~busy_signal() {
#ifdef CONFIG_PM_ENABLE
        // The owner disarmed the signal, so the lock is not held.
        esp_pm_lock_delete(no_light_sleep);
#endif
        vSemaphoreDelete(released);
    }

    // Called after a refresh has started, while BUSY is asserted. Needs
    // `limit_timer`.
    void arm() {
        // The release of an earlier refresh must not wake the waiters of this one.
        xSemaphoreTake(released, 0);
        portENTER_CRITICAL(&lock);
        armed_at = timer::clock::now();
        // The restart also starts a timer that does not run. It cannot fail
        // for a valid timer.
        limit_timer->try_restart_isr(limit.count());
        if (!armed.load(std::memory_order_relaxed)) {
            armed.store(true, std::memory_order_release);
            busy.intr_enable();
#ifdef CONFIG_PM_ENABLE
            esp_pm_lock_acquire(no_light_sleep);
#endif
        }
        // The line can have released already. Without a BUSY line, a refresh
        // always ends here.
        const auto r = _fire_locked();
        portEXIT_CRITICAL(&lock);
        _finish_from_task(r);
    }

    // Fires the signal if it is armed and the line is released.
    void fire_from_task() {
        portENTER_CRITICAL(&lock);
        const auto r = _fire_locked();
        portEXIT_CRITICAL(&lock);
        _finish_from_task(r);
    }

    // The timer's callback. Ends the refresh, even if the line is still busy.
    void on_limit() {
        end_result r;
        portENTER_CRITICAL(&lock);
        // A callback that was already due when its refresh ended can run
        // after the next refresh has started. The time check ignores it.
        if (timer::clock::now() - armed_at >= limit) {
            r = _end_locked(_line_busy() ? refresh_timeout : refresh_done);
        }
        portEXIT_CRITICAL(&lock);
        _finish_from_task(r);
    }

    // Disarms the signal without an event, and wakes the waiters. They then
    // read the pin once per tick.
    void disarm() noexcept {
        portENTER_CRITICAL(&lock);
        _disarm_locked();
        portEXIT_CRITICAL(&lock);
        xSemaphoreGive(released);
    }

    // Disarms the signal and removes the timer and the interrupt. Waits for
    // a timer callback that still runs.
    void detach() noexcept {
        disarm();
        limit_timer.reset();
        isr = gpio::unique_isr_handle{};
    }

    void on_interrupt() noexcept {
        portENTER_CRITICAL_ISR(&lock);
        if (!armed.load(std::memory_order_relaxed)) {
            // The interrupt was enabled when the handler was added, or by other
            // code. The idle line would trigger it again and again.
            busy.intr_disable();
        }
        // Does nothing if the line is busy: a glitch, or a later command that
        // asserted BUSY again.
        const auto r = _fire_locked();
        portEXIT_CRITICAL_ISR(&lock);
        // An ISR cannot log a lost event. enable_refresh_events() documents it.
        idfxx::yield_from_isr(r.yield);
    }

private:
    struct end_result {
        bool yield = false;      // a task with a higher priority woke
        bool event_lost = false; // the loop did not accept the event
    };

    [[nodiscard]] bool _line_busy() const noexcept {
        return busy.is_connected() && busy.get_level() == busy_level;
    }

    // Completes a call that ended a refresh from a task, after it released
    // `lock`.
    static void _finish_from_task(const end_result& r) {
        if (r.yield) {
            idfxx::yield();
        }
        if (r.event_lost) {
            ESP_LOGW(TAG, "a refresh event is lost: the event loop's queue is full");
        }
    }

    // Fires the signal if it is armed and the line is released. Call it with
    // `lock` held, from a task or an ISR.
    end_result _fire_locked() noexcept {
        return _line_busy() ? end_result{} : _end_locked(refresh_done);
    }

    // Disarms the signal, wakes the waiters and posts `outcome`. Does nothing
    // if the signal is not armed. Call it with `lock` held, from a task or an
    // ISR. It uses only the ISR forms of the FreeRTOS and event loop calls,
    // because they never block.
    end_result _end_locked([[maybe_unused]] event<event_id> outcome) noexcept {
        if (!_disarm_locked()) {
            return {};
        }
        BaseType_t woken = pdFALSE;
        xSemaphoreGiveFromISR(released, &woken);
        end_result r{.yield = woken == pdTRUE};
#ifdef CONFIG_ESP_EVENT_POST_FROM_ISR
        const auto posted = loop.post_from_isr(outcome);
        r.yield = r.yield || posted.yield;
        r.event_lost = !posted.success;
#endif
        return r;
    }

    // Clears `armed`, with the interrupt, the timer and the power-management
    // lock. Call it with `lock` held. Returns whether the signal was armed.
    bool _disarm_locked() noexcept {
        if (!armed.load(std::memory_order_relaxed)) {
            return false;
        }
        armed.store(false, std::memory_order_release);
        busy.intr_disable();
        // Fails if the timer has already expired, which is harmless.
        limit_timer->try_stop_isr();
#ifdef CONFIG_PM_ENABLE
        esp_pm_lock_release(no_light_sleep);
#endif
        return true;
    }
};

panel::busy_signal_owner& panel::busy_signal_owner::operator=(busy_signal_owner&& other) noexcept {
    if (this != &other) {
        if (signal) {
            signal->detach();
        }
        signal = std::move(other.signal);
    }
    return *this;
}

panel::busy_signal_owner::~busy_signal_owner() {
    if (signal) {
        signal->detach();
    }
}

void panel::shut_down() noexcept {
    if (_asleep && !_wake_failed) {
        return;
    }
    if (_update_pending) {
        std::ignore = do_wait(std::nullopt);
    }
    std::ignore = do_sleep();
    _asleep = true;
    _wake_failed = false;
}

result<void> panel::_prepare_write() {
    // A driver with a shadow frame does not wait for a running update. If the
    // update has finished, the wait does not block, and completes it.
    if (!do_has_shadow_frame() || (_update_pending && !is_busy())) {
        return do_wait(std::nullopt);
    }
    return {};
}

// Shared body of the write family. The panel must be awake and in the
// framebuffer's color mode. The destination column must satisfy the
// framebuffer's packing alignment (a RAM byte boundary for the 1-bpp
// formats, an even column for the nibble-packed six-color one). The row
// range must be a valid band of the framebuffer, and the placed band must
// fit within the panel.
template<typename FB>
result<void> panel::_try_write_rows(
    const FB& fb,
    enum color_mode expected,
    size_t row_start,
    size_t row_end,
    size_t x,
    size_t y
) {
    if (!usable() || _color_mode != expected) {
        return error(errc::invalid_state);
    }
    if (x % FB::x_alignment != 0 || row_start >= row_end || row_end > fb.height()) {
        return error(errc::invalid_arg);
    }
    // Written so that no sum can overflow.
    if (fb.width() > _width || x > _width - fb.width() || row_end > _height ||
        y > _height - row_end) {
        return error(errc::invalid_arg);
    }
    if (auto r = _prepare_write(); !r) {
        return r;
    }
    return do_write(fb, row_start, row_end, x, y);
}

result<void> panel::try_write(const mono_framebuffer& fb, size_t x, size_t y) {
    return _try_write_rows(fb, color_mode::mono, 0, fb.height(), x, y);
}

result<void> panel::try_write(const gray4_framebuffer& fb, size_t x, size_t y) {
    return _try_write_rows(fb, color_mode::gray4, 0, fb.height(), x, y);
}

result<void> panel::try_write(const color6_framebuffer& fb, size_t x, size_t y) {
    return _try_write_rows(fb, color_mode::color6, 0, fb.height(), x, y);
}

result<void> panel::try_write_rows(
    const mono_framebuffer& fb,
    size_t row_start,
    size_t row_end,
    size_t x,
    size_t y
) {
    return _try_write_rows(fb, color_mode::mono, row_start, row_end, x, y);
}

result<void> panel::try_write_rows(
    const gray4_framebuffer& fb,
    size_t row_start,
    size_t row_end,
    size_t x,
    size_t y
) {
    return _try_write_rows(fb, color_mode::gray4, row_start, row_end, x, y);
}

result<void> panel::try_write_rows(
    const color6_framebuffer& fb,
    size_t row_start,
    size_t row_end,
    size_t x,
    size_t y
) {
    return _try_write_rows(fb, color_mode::color6, row_start, row_end, x, y);
}

result<void> panel::try_restore_baseline(const mono_framebuffer& fb) {
    if (!usable() || _color_mode != color_mode::mono) {
        return error(errc::invalid_state);
    }
    if (fb.width() != _width || fb.height() != _height) {
        return error(errc::invalid_arg);
    }
    if (auto r = do_wait(std::nullopt); !r) {
        return r;
    }
    if (auto r = do_restore_baseline(fb); !r) {
        // The controller's image RAM may be partly overwritten, so neither
        // the previous baseline nor the new one can be trusted.
        _has_baseline = false;
        return r;
    }
    _has_baseline = true;
    return {};
}

result<void> panel::configure_control_lines(gpio busy_gpio, gpio reset_gpio) {
    if (!busy_gpio.is_connected()) {
        return error(errc::invalid_arg);
    }
    // BUSY is driven by the panel (no pull needed). Reset idles high.
    if (auto r = busy_gpio.try_set_direction(gpio::mode::input); !r) {
        return error(r.error());
    }
    if (reset_gpio.is_connected()) {
        if (auto r = reset_gpio.try_set_direction(gpio::mode::output); !r) {
            return error(r.error());
        }
        reset_gpio.set_level(gpio::level::high);
    }
    return {};
}

// Waits until `busy` leaves `busy_level`. Reports errc::timeout after
// `timeout` (or `default_timeout` when unset). Succeeds immediately for an
// unconnected line. Shared by wait_busy and the start_refresh future. While
// `signal` is armed, the wait blocks on its semaphore. Otherwise it reads the
// line once per RTOS tick: ePaper refreshes hold BUSY for hundreds of
// milliseconds to seconds, so there is no point spin-yielding.
result<void> panel::_wait_busy(
    gpio busy,
    enum gpio::level busy_level,
    busy_signal* signal,
    std::optional<std::chrono::milliseconds> timeout,
    std::chrono::milliseconds default_timeout
) {
    if (!busy.is_connected()) {
        return {};
    }
    const auto line_busy = [&] { return busy.get_level() == busy_level; };
    const bool released = retry_for(timeout.value_or(default_timeout), [&](TickType_t ticks) {
        if (!line_busy()) {
            return true;
        }
        if (ticks == 0) {
            return false;
        }
        if (signal == nullptr || !signal->armed.load(std::memory_order_acquire)) {
            delay(next_tick);
        } else if (xSemaphoreTake(signal->released, std::min(ticks, max_armed_wait)) == pdTRUE) {
            // Wake the other waiters too. The token can be left over from an
            // earlier refresh. The delay then keeps the waiters from spinning.
            xSemaphoreGive(signal->released);
            if (line_busy()) {
                delay(next_tick);
            }
        }
        return !line_busy();
    });
    if (!released) {
        return error(errc::timeout);
    }
    if (signal != nullptr) {
        // The interrupt may not have run yet.
        signal->fire_from_task();
    }
    return {};
}

result<void> panel::_start_refresh(refresh_mode mode) {
    if (!usable()) {
        return error(errc::invalid_state);
    }
    // An unsupported mode is rejected even when it would be promoted below,
    // so the result does not depend on whether a baseline exists.
    if (!do_supports(mode)) {
        return error(errc::not_supported);
    }
    if (mode == refresh_mode::partial && !_has_baseline) {
        mode = refresh_mode::full;
    }
    if (auto r = do_wait(std::nullopt); !r) {
        return r;
    }
    if (auto r = do_refresh(mode); !r) {
        // The controller's RAM can already hold an image that is not on the
        // glass.
        _has_baseline = false;
        return r;
    }
    _has_baseline = true;
    _update_pending = true;
    if (_busy_signal.signal) {
        _busy_signal.signal->arm();
    }
    return {};
}

idfxx::future<void> panel::_busy_future() const {
    const gpio busy = _busy_gpio;
    const enum gpio::level level = _busy_level;
    const std::chrono::milliseconds default_timeout = _busy_timeout;
    return idfxx::future<void>(
        [busy, level, default_timeout, signal = _busy_signal.signal](
            std::optional<std::chrono::milliseconds> timeout
        ) -> result<void> {
            return _wait_busy(busy, level, signal.get(), timeout, default_timeout);
        },
        [busy, level]() noexcept -> bool {
            return !busy.is_connected() || busy.get_level() != level;
        }
    );
}

result<void> panel::wait_busy(std::optional<std::chrono::milliseconds> timeout) {
    return _wait_busy(_busy_gpio, _busy_level, _busy_signal.signal.get(), timeout, _busy_timeout);
}

#ifdef CONFIG_ESP_EVENT_POST_FROM_ISR
result<void> panel::enable_refresh_events(event_loop& loop) {
    if (_busy_signal.signal) {
        return error(errc::invalid_state);
    }
    auto signal = std::make_shared<busy_signal>(_busy_gpio, _busy_level, loop, _busy_timeout);
    auto limit_timer =
        timer::make({.name = "epaper_busy"}, [s = signal.get()]() { s->on_limit(); });
    if (!limit_timer) {
        return error(limit_timer.error());
    }
    signal->limit_timer = std::move(*limit_timer);
    if (_busy_gpio.is_connected()) {
        // The trigger is the idle level of the line, not its edge. As a result,
        // the interrupt also fires after the chip wakes from a light sleep in
        // which the line released. An idle line triggers it again and again, so
        // it must only be enabled while a refresh runs. Other code can have
        // enabled it already.
        _busy_gpio.intr_disable();
        _busy_gpio.set_intr_type(
            _busy_level == gpio::level::high ? gpio::intr_type::low_level
                                             : gpio::intr_type::high_level
        );
        // The functional form fails with not_supported under an IRAM ISR
        // service. The handler is not in IRAM.
        auto handle =
            _busy_gpio.try_isr_handler_add([s = signal.get()]() noexcept { s->on_interrupt(); });
        if (!handle) {
            return error(handle.error());
        }
        signal->isr = gpio::unique_isr_handle{*handle};
        // Adding the handler enabled the interrupt. arm() enables it for each
        // refresh.
        _busy_gpio.intr_disable();
    }
    _busy_signal.signal = std::move(signal);
    return {};
}
#endif

result<void> panel::hardware_reset(std::chrono::milliseconds pulse) {
    if (!_reset_gpio.is_connected()) {
        return error(errc::invalid_state);
    }
    // The reset ends any refresh that still runs. The release that follows
    // it does not end a refresh, so it must not post refresh_done.
    if (_busy_signal.signal) {
        _busy_signal.signal->disarm();
    }
    _reset_gpio.set_level(gpio::level::low);
    delay(pulse);
    _reset_gpio.set_level(gpio::level::high);
    delay(pulse);
    return wait_busy();
}

} // namespace idfxx::epaper

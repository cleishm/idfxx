// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/button>
#include <idfxx/timer>

#include <atomic>
#include <esp_attr.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <memory>
#include <optional>
#include <utility>

namespace idfxx {

static const char* TAG = "idfxx_button";

namespace {

enum class button_state { released, pressed, pressed_long, pressed_extended };

// The timer's callback owns the context. As a result, the context stays valid until a running
// callback returns, also when the callback destroys the button.
struct button_context {
    explicit button_context(button::config c)
        : cfg(std::move(c)) {}

    // Config
    button::config cfg;

    // Resources. button::_delete() takes them out of the context. The timer callback uses only the
    // handle of the timer, because `tmr` can change while the callback runs.
    gpio::unique_isr_handle isr_handle;
    std::optional<timer> tmr;
    esp_timer_handle_t timer_handle = nullptr;
    std::atomic<bool> destroyed{false};

    // State machine
    button_state state = button_state::released;
    std::chrono::microseconds pressed_time{0};
    std::chrono::microseconds repeating_time{0};
    bool monitoring = false;
};

// Delivers an event to the user callback. An exception is logged and the
// button keeps operating. A destroyed button delivers no more events.
void notify(button_context* ctx, button::event_type event) {
    if (ctx->destroyed.load()) {
        return;
    }
    invoke_guarded(TAG, "Button callback", [&] { (*ctx->cfg.callback)(event); });
}

void poll_button(button_context* ctx) {
    if (ctx->state == button_state::pressed && ctx->pressed_time < ctx->cfg.dead_time) {
        ctx->pressed_time += ctx->cfg.poll_interval;
        return;
    }

    if (ctx->cfg.pin->get_level() == ctx->cfg.pressed_level) {
        if (ctx->state == button_state::released) {
            ctx->state = button_state::pressed;
            ctx->pressed_time = std::chrono::microseconds{0};
            ctx->repeating_time = std::chrono::microseconds{0};
            notify(ctx, button::event_type::pressed);
            return;
        }

        ctx->pressed_time += ctx->cfg.poll_interval;

        if (ctx->cfg.autorepeat) {
            if (ctx->pressed_time < ctx->cfg.autorepeat_timeout) {
                return;
            }
            ctx->repeating_time += ctx->cfg.poll_interval;
            if (ctx->repeating_time >= ctx->cfg.autorepeat_interval) {
                ctx->repeating_time = std::chrono::microseconds{0};
                notify(ctx, button::event_type::clicked);
            }
            return;
        }

        if (ctx->state == button_state::pressed && ctx->pressed_time >= ctx->cfg.long_press_time) {
            ctx->state = button_state::pressed_long;
            notify(ctx, button::event_type::long_press);
        } else if (ctx->state == button_state::pressed_long &&
                   ctx->cfg.extended_press_time.count() != 0 &&
                   ctx->pressed_time >= ctx->cfg.extended_press_time) {
            ctx->state = button_state::pressed_extended;
            notify(ctx, button::event_type::extended_press);
        }
    } else if (ctx->state != button_state::released) {
        bool clicked = ctx->state == button_state::pressed &&
            !(ctx->cfg.autorepeat && ctx->pressed_time >= ctx->cfg.autorepeat_timeout);
        ctx->state = button_state::released;
        notify(ctx, button::event_type::released);
        if (clicked) {
            notify(ctx, button::event_type::clicked);
        }
    }
}

void timer_callback(button_context* ctx) {
    poll_button(ctx);

    if (ctx->destroyed.load()) {
        return;
    }
    if (ctx->cfg.mode == button::mode::interrupt) {
        if (ctx->state == button_state::released) {
            if (ctx->monitoring) {
                auto err = esp_timer_stop(ctx->timer_handle);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to stop timer: %s", esp_err_to_name(err));
                }
                ctx->monitoring = false;
            }
            ctx->cfg.pin->intr_enable();
        } else if (!ctx->monitoring) {
            auto err = esp_timer_start_periodic(
                ctx->timer_handle, static_cast<uint64_t>(ctx->cfg.poll_interval.count())
            );
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to start timer: %s", esp_err_to_name(err));
            }
            ctx->monitoring = true;
        }
    }
}

void IRAM_ATTR button_isr_handler(void* arg) {
    auto* ctx = static_cast<button_context*>(arg);
    ctx->cfg.pin->intr_disable();
    ctx->tmr->try_start_once_isr(0);
}

} // namespace

result<button> button::make(config cfg) {
    if (!cfg.pin->is_connected()) {
        ESP_LOGD(TAG, "Field 'pin' has an invalid value");
        return error(errc::invalid_arg);
    }
    if (!*cfg.callback) {
        ESP_LOGD(TAG, "Field 'callback' has an invalid value");
        return error(errc::invalid_arg);
    }
    if (cfg.extended_press_time.count() != 0 && cfg.extended_press_time <= cfg.long_press_time) {
        ESP_LOGD(TAG, "Field 'extended_press_time' has an invalid value");
        return error(errc::invalid_arg);
    }

    auto r = cfg.pin->try_set_direction(gpio::mode::input);
    if (!r) {
        auto msg = r.error().message();
        ESP_LOGD(TAG, "Failed to set pin direction: %s", msg.c_str());
        return error(r.error());
    }

    if (cfg.internal_pull) {
        auto pull = cfg.pressed_level == gpio::level::low ? gpio::pull_mode::pullup
                                                          : gpio::pull_mode::pulldown;
        r = cfg.pin->try_set_pull_mode(pull);
        if (!r) {
            auto msg = r.error().message();
            ESP_LOGD(TAG, "Failed to set pin pull mode: %s", msg.c_str());
            return error(r.error());
        }
    }

    auto owned = std::make_unique<button_context>(std::move(cfg));
    auto* ctx = owned.get();

    // Use a std::move_only_function callback. Before ESP-IDF 6.1, the timer's destructor does not
    // wait for a raw callback.
    auto t = timer::make({.name = "button"}, [owned = std::move(owned)] {
        timer_callback(owned.get());
    });
    if (!t) {
        auto msg = t.error().message();
        ESP_LOGD(TAG, "Failed to create timer: %s", msg.c_str());
        return error(t.error());
    }
    ctx->timer_handle = t->idf_handle();
    ctx->tmr.emplace(std::move(*t));
    button btn(ctx);

    if (ctx->cfg.mode == mode::poll) {
        auto sr = ctx->tmr->try_start_periodic(ctx->cfg.poll_interval);
        if (!sr) {
            auto msg = sr.error().message();
            ESP_LOGD(TAG, "Failed to start timer: %s", msg.c_str());
            return error(sr.error());
        }
    } else {
        // Adding the ISR handler enables the pin interrupt. The interrupt type stays `disable`
        // until the interrupt is disabled again, so that no edge starts the timer before the
        // first poll below.
        ctx->cfg.pin->set_intr_type(gpio::intr_type::disable);

        auto ih = ctx->cfg.pin->try_isr_handler_add(&button_isr_handler, ctx);
        if (!ih) {
            auto msg = ih.error().message();
            ESP_LOGD(TAG, "Failed to add ISR handler: %s", msg.c_str());
            return error(ih.error());
        }
        ctx->isr_handle = gpio::unique_isr_handle(std::move(*ih));

        ctx->cfg.pin->intr_disable();
        ctx->cfg.pin->set_intr_type(gpio::intr_type::anyedge);

        // Poll once now, so that a pin that is already at the pressed level reports `pressed`.
        // The timer callback enables the interrupt when the pin is released, or monitors the
        // press until the release.
        auto sr = ctx->tmr->try_start_once(std::chrono::microseconds{0});
        if (!sr) {
            auto msg = sr.error().message();
            ESP_LOGD(TAG, "Failed to start timer: %s", msg.c_str());
            return error(sr.error());
        }
    }

    return btn;
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
button::button(config cfg)
    : button(unwrap(make(std::move(cfg)))) {}
#endif

button::button(void* ctx)
    : _context(ctx) {}

button::button(button&& other) noexcept
    : _context(std::exchange(other._context, nullptr)) {}

button& button::operator=(button&& other) noexcept {
    if (this != &other) {
        _delete();
        _context = std::exchange(other._context, nullptr);
    }
    return *this;
}

button::~button() {
    _delete();
}

void button::_delete() noexcept {
    auto* ctx = static_cast<button_context*>(std::exchange(_context, nullptr));
    if (ctx == nullptr) {
        return;
    }
    ctx->destroyed.store(true);
    gpio pin = *ctx->cfg.pin;
    const bool interrupt = ctx->cfg.mode == mode::interrupt;

    // Remove the ISR handler first, because it uses the timer. This waits for a running handler.
    ctx->isr_handle = gpio::unique_isr_handle{};
    {
        // Destroy the timer. This waits for a running callback, unless this is that callback. The
        // context is deleted with the callback, so do not use it after this.
        auto tmr = std::move(ctx->tmr);
    }
    if (interrupt) {
        // The callback can have enabled the interrupt while the timer's destructor waited for it
        pin.intr_disable();
    }
}

} // namespace idfxx

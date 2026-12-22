// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/rotary_encoder>
#include <idfxx/timer>

#include <atomic>
#include <esp_log.h>
#include <memory>
#include <optional>
#include <utility>

namespace idfxx {

static const char* TAG = "idfxx_rotary_encoder";

namespace {

// Gray code validation lookup table
constexpr uint8_t valid_states[] = {0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 1, 1, 0};

// The timer's callback owns the context. As a result, the context stays valid until a running
// callback returns, also when the callback destroys the encoder.
struct encoder_context {
    explicit encoder_context(rotary_encoder::config c)
        : cfg(std::move(c)) {}

    rotary_encoder::config cfg;

    // rotary_encoder::_delete() takes the timer out of the context
    std::optional<timer> tmr;

    // Gray code decoder state
    uint8_t code = 0;
    uint16_t store = 0;

    // Acceleration state
    std::atomic<uint16_t> accel_coeff{0};
    timer::clock::time_point last_motion_time{};
};

void poll_encoder(encoder_context* ctx) {
    // Read current pin states and build 4-bit gray code
    ctx->code <<= 2;
    if (ctx->cfg.pin_a->get_level() == gpio::level::high) {
        ctx->code |= 0x02;
    }
    if (ctx->cfg.pin_b->get_level() == gpio::level::high) {
        ctx->code |= 0x01;
    }
    ctx->code &= 0x0f;

    // Validate state transition
    if (!valid_states[ctx->code]) {
        return;
    }

    // Build 16-bit pattern for direction detection
    ctx->store = (ctx->store << 4) | ctx->code;

    int32_t diff = 0;
    if (ctx->store == 0xe817 || ctx->store == 0x17e8) {
        diff = 1;
    } else if (ctx->store == 0xd42b || ctx->store == 0x2bd4) {
        diff = -1;
    } else {
        return;
    }

    // Apply acceleration if enabled
    uint16_t coeff = ctx->accel_coeff.load(std::memory_order_relaxed);
    if (coeff > 0) {
        auto now = timer::clock::now();
        auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - ctx->last_motion_time);
        ctx->last_motion_time = now;

        if (elapsed < ctx->cfg.acceleration_threshold) {
            auto capped = std::max(elapsed, ctx->cfg.acceleration_cap);
            diff *= static_cast<int32_t>(ctx->cfg.acceleration_threshold / capped * coeff);
        }
    }

    // An exception is logged and the encoder keeps operating
    invoke_guarded(TAG, "Rotary encoder callback", [&] { (*ctx->cfg.callback)(diff); });
}

} // namespace

result<rotary_encoder> rotary_encoder::make(config cfg) {
    if (!cfg.pin_a->is_connected()) {
        ESP_LOGD(TAG, "Field 'pin_a' has an invalid value");
        return error(errc::invalid_arg);
    }
    if (!cfg.pin_b->is_connected()) {
        ESP_LOGD(TAG, "Field 'pin_b' has an invalid value");
        return error(errc::invalid_arg);
    }
    if (!*cfg.callback) {
        ESP_LOGD(TAG, "Field 'callback' has an invalid value");
        return error(errc::invalid_arg);
    }

    // Set pin direction to input
    auto r = cfg.pin_a->try_set_direction(gpio::mode::input);
    if (!r) {
        auto msg = r.error().message();
        ESP_LOGD(TAG, "Failed to set pin_a direction: %s", msg.c_str());
        return error(r.error());
    }
    r = cfg.pin_b->try_set_direction(gpio::mode::input);
    if (!r) {
        auto msg = r.error().message();
        ESP_LOGD(TAG, "Failed to set pin_b direction: %s", msg.c_str());
        return error(r.error());
    }

    // Configure pull modes on encoder pins
    if (cfg.encoder_pins_pull_mode) {
        r = cfg.pin_a->try_set_pull_mode(*cfg.encoder_pins_pull_mode);
        if (!r) {
            auto msg = r.error().message();
            ESP_LOGD(TAG, "Failed to set pin_a pull mode: %s", msg.c_str());
            return error(r.error());
        }
        r = cfg.pin_b->try_set_pull_mode(*cfg.encoder_pins_pull_mode);
        if (!r) {
            auto msg = r.error().message();
            ESP_LOGD(TAG, "Failed to set pin_b pull mode: %s", msg.c_str());
            return error(r.error());
        }
    }

    auto owned = std::make_unique<encoder_context>(std::move(cfg));
    auto* ctx = owned.get();

    // Use a std::move_only_function callback. Before ESP-IDF 6.1, the timer's destructor does not
    // wait for a raw callback.
    auto t = timer::make({.name = "rotary_encoder"}, [owned = std::move(owned)] {
        poll_encoder(owned.get());
    });
    if (!t) {
        auto msg = t.error().message();
        ESP_LOGD(TAG, "Failed to create timer: %s", msg.c_str());
        return error(t.error());
    }
    ctx->tmr.emplace(std::move(*t));
    rotary_encoder encoder(ctx);

    auto sr = ctx->tmr->try_start_periodic(ctx->cfg.polling_interval);
    if (!sr) {
        auto msg = sr.error().message();
        ESP_LOGD(TAG, "Failed to start timer: %s", msg.c_str());
        return error(sr.error());
    }

    return encoder;
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
rotary_encoder::rotary_encoder(config cfg)
    : rotary_encoder(unwrap(make(std::move(cfg)))) {}
#endif

rotary_encoder::rotary_encoder(void* ctx)
    : _context(ctx) {}

rotary_encoder::rotary_encoder(rotary_encoder&& other) noexcept
    : _context(std::exchange(other._context, nullptr)) {}

rotary_encoder& rotary_encoder::operator=(rotary_encoder&& other) noexcept {
    if (this != &other) {
        _delete();
        _context = std::exchange(other._context, nullptr);
    }
    return *this;
}

rotary_encoder::~rotary_encoder() {
    _delete();
}

void rotary_encoder::_delete() noexcept {
    auto* ctx = static_cast<encoder_context*>(std::exchange(_context, nullptr));
    if (ctx != nullptr) {
        // Destroy the timer. This waits for a running callback, unless this is that callback. The
        // context is deleted with the callback, so do not use it after this.
        auto tmr = std::move(ctx->tmr);
    }
}

void rotary_encoder::enable_acceleration(uint16_t coeff) {
    if (_context == nullptr) {
        return;
    }
    auto* ctx = static_cast<encoder_context*>(_context);
    ctx->last_motion_time = timer::clock::now();
    ctx->accel_coeff.store(coeff, std::memory_order_relaxed);
}

void rotary_encoder::disable_acceleration() {
    if (_context == nullptr) {
        return;
    }
    auto* ctx = static_cast<encoder_context*>(_context);
    ctx->accel_coeff.store(0, std::memory_order_relaxed);
}

} // namespace idfxx

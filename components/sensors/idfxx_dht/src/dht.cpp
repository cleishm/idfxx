// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "dht_decode.hpp"

#include <idfxx/chrono>
#include <idfxx/dht.hpp>
#include <idfxx/rmt>
#include <idfxx/sched>

#include <array>
#include <chrono>
#include <esp_log.h>
#include <esp_timer.h>
#include <memory>
#include <utility>

namespace idfxx::dht {

namespace {

using namespace std::chrono_literals;

// The capture is armed while the host still holds the line low, so the frame
// begins with the release edge. 64 symbols is more than enough for the release
// edge, the sensor preamble, 40 bits and the closing edge.
constexpr size_t rx_buffer_symbols = 64;

// End of frame: in the middle of a frame, no level on the wire lasts longer
// than ~200 us. The line idles high after the frame.
constexpr rmt::receive_options capture_options{
    .min_pulse = 1us,      // glitch filter
    .idle_threshold = 1ms, // 1 ms idle ends the capture
};

// Per-model timing. The two models have different start-signal specs and
// refresh rates, so each value is model-specific. Keep the values together so
// that adding a model means editing one place.
//
// Start pulse: how long the host holds the line low to request a reading.
//   - DHT11 needs >=18 ms. idfxx::delay never returns early, so 20 ms is above
//     the minimum at any FreeRTOS tick rate. The DHT11 has no tight upper
//     bound, so it is harmless if the task delay lasts up to one tick longer
//     than requested.
//   - DHT22 needs ~1 ms and specifies a 20 ms maximum. 2 ms is less than one
//     tick at the default 100 Hz, so idfxx::delay busy-waits for exactly that
//     time. At faster tick rates it blocks for 2 ms plus at most one (short)
//     tick. This is still well below the 20 ms maximum.
constexpr auto dht11_start_pulse = 20ms;
constexpr auto dht22_start_pulse = 2ms;

// Minimum interval between reads. The sensor does not refresh any faster.
constexpr auto dht11_min_interval = 1000ms;
constexpr auto dht22_min_interval = 2000ms;

// The full reply (release + preamble + 40 bits) takes under 6 ms, and the
// capture ends after 1 ms of idle. The timeout adds generous scheduling slack
// to both.
constexpr auto reply_timeout = 100ms;

} // namespace

struct sensor::state {
    config cfg;
    rmt::rx_channel channel;
    std::array<rmt::symbol, rx_buffer_symbols> buffer{};
    int64_t last_read_us = 0; // esp_timer time of last completed start pulse, or 0 if none
};

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
sensor::sensor(config cfg)
    : sensor(unwrap(make(std::move(cfg)))) {}
#endif

sensor::sensor(std::unique_ptr<state> s) noexcept
    : _state(std::move(s)) {}

result<sensor> sensor::make(config cfg) {
    if (!cfg.pin->is_connected()) {
        return error(errc::invalid_arg);
    }

    // The RMT channel reads the pad's input path through the GPIO matrix. The
    // pad itself is then configured as an open-drain output, so that the same
    // line can carry the host's start pulse.
    auto channel = rmt::rx_channel::make({
        .pin = cfg.pin,
        .resolution = internal::rmt_resolution,
        .mem_block_symbols = rx_buffer_symbols,
    });
    if (!channel) {
        return error(channel.error());
    }

    auto s = std::make_unique<state>(cfg, std::move(*channel));

    auto pin = cfg.pin.get();
    if (auto e = pin.try_set_direction(gpio::mode::input_output_od); !e) {
        return error(e.error());
    }
    if (cfg.internal_pullup) {
        if (auto e = pin.try_pullup_enable(); !e) {
            return error(e.error());
        }
    }
    pin.set_level(gpio::level::high); // release the bus

    return sensor{std::move(s)};
}

sensor::~sensor() = default;

sensor::sensor(sensor&& other) noexcept = default;

sensor& sensor::operator=(sensor&& other) noexcept = default;

idfxx::gpio sensor::pin() const noexcept {
    return _state ? _state->cfg.pin.get() : gpio::nc();
}

enum model sensor::model() const noexcept {
    return _state ? _state->cfg.model : model::dht22;
}

std::chrono::milliseconds sensor::min_read_interval() const noexcept {
    return (_state && _state->cfg.model == model::dht11) ? dht11_min_interval : dht22_min_interval;
}

result<reading> sensor::try_read() {
    if (!_state) {
        return error(errc::invalid_state);
    }
    auto& s = *_state;

    const int64_t now_us = esp_timer_get_time();
    const int64_t min_gap_us =
        std::chrono::duration_cast<std::chrono::microseconds>(min_read_interval()).count();
    if (s.last_read_us != 0 && now_us - s.last_read_us < min_gap_us) {
        return error(errc::invalid_state);
    }

    auto pin = s.cfg.pin.get();

    // Start pulse: hold the line low, then arm the capture while the line is
    // still low. The first captured edge is then the host's own release. The
    // sensor's reply starts 20–40 us after the release, so the capture is
    // always armed before the reply starts.
    pin.set_level(gpio::level::low);
    if (s.cfg.model == model::dht11) {
        delay(dht11_start_pulse);
    } else {
        delay(dht22_start_pulse);
    }
    // The start pulse has already disturbed the sensor, so record its time
    // now. The minimum read interval must apply even if arming the capture
    // below fails.
    s.last_read_us = esp_timer_get_time();

    auto capture = s.channel.try_start_receive(s.buffer, capture_options);
    if (!capture) {
        pin.set_level(gpio::level::high);
        return error(capture.error());
    }

    pin.set_level(gpio::level::high);

    auto symbols = capture->try_wait_for(reply_timeout);
    if (!symbols) {
        // The capture's destructor stops it, so that the next read can start one.
        return error(errc::timeout);
    }

    auto frame = internal::decode_frame(*symbols);
    if (!frame) {
        ESP_LOGD(
            "idfxx::dht", "undecodable reply: %u symbols", static_cast<unsigned>(symbols->size())
        );
        for (size_t i = 0; i < symbols->size() && i < 8; ++i) {
            const auto& sym = (*symbols)[i];
            ESP_LOGD(
                "idfxx::dht",
                "  sym[%u]: l%u=%uus l%u=%uus",
                static_cast<unsigned>(i),
                static_cast<unsigned>(std::to_underlying(sym.level0())),
                static_cast<unsigned>(sym.duration0().count()),
                static_cast<unsigned>(std::to_underlying(sym.level1())),
                static_cast<unsigned>(sym.duration1().count())
            );
        }
        return error(frame.error());
    }
    return internal::to_reading(*frame, s.cfg.model);
}

} // namespace idfxx::dht

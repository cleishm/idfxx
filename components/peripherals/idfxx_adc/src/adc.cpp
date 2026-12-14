// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/adc.hpp>
#include <idfxx/sched>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <esp_adc/adc_cali.h>
#include <esp_adc/adc_cali_scheme.h>
#include <esp_adc/adc_continuous.h>
#include <esp_adc/adc_oneshot.h>
#include <limits>
#include <memory>
#include <optional>
#include <sdkconfig.h>
#include <soc/soc_caps.h>
#include <utility>

namespace idfxx::adc {

// Verify enum values match ESP-IDF constants.
static_assert(std::to_underlying(attenuation::db_0) == ADC_ATTEN_DB_0);
static_assert(std::to_underlying(attenuation::db_2_5) == ADC_ATTEN_DB_2_5);
static_assert(std::to_underlying(attenuation::db_6) == ADC_ATTEN_DB_6);
static_assert(std::to_underlying(attenuation::db_12) == ADC_ATTEN_DB_12);

// The sampler's parse loop strides the DMA buffer by result size. The header's
// blocking try_read passes the maximum uint32_t value as "wait forever".
static_assert(sizeof(adc_digi_output_data_t) == SOC_ADC_DIGI_RESULT_BYTES);
static_assert(ADC_MAX_DELAY == std::numeric_limits<uint32_t>::max());

namespace {

// The enumerators map one-to-one onto adc_atten_t, as the static_asserts above enforce.
adc_atten_t to_idf(attenuation a) {
    return static_cast<adc_atten_t>(a);
}

// Creates a best-effort factory-calibration handle for a channel, or returns nullptr when the chip
// provides no usable calibration scheme. `channel` is only used by curve fitting. Line fitting
// calibrates per-unit and ignores it.
adc_cali_handle_t create_calibration(
    adc_unit_t unit,
    [[maybe_unused]] adc_channel_t channel,
    adc_atten_t atten,
    adc_bitwidth_t bitwidth
) {
    adc_cali_handle_t cali = nullptr;
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cfg{};
    cfg.unit_id = unit;
    cfg.chan = channel;
    cfg.atten = atten;
    cfg.bitwidth = bitwidth;
    (void)adc_cali_create_scheme_curve_fitting(&cfg, &cali);
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t cfg{};
    cfg.unit_id = unit;
    cfg.atten = atten;
    cfg.bitwidth = bitwidth;
    (void)adc_cali_create_scheme_line_fitting(&cfg, &cali);
#endif
    return cali;
}

// Releases a handle from create_calibration(). Does nothing for nullptr.
void delete_calibration([[maybe_unused]] adc_cali_handle_t cali) {
    if (!cali) {
        return;
    }
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    (void)adc_cali_delete_scheme_curve_fitting(cali);
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    (void)adc_cali_delete_scheme_line_fitting(cali);
#endif
}

} // namespace

struct input::state {
    explicit state(config c)
        : cfg(std::move(c)) {}

    config cfg;
    adc_channel_t channel = ADC_CHANNEL_0;
    adc_oneshot_unit_handle_t handle = nullptr;
    adc_cali_handle_t cali = nullptr;

    ~state() {
        delete_calibration(cali);
        if (handle) {
            (void)adc_oneshot_del_unit(handle);
        }
    }
};

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
input::input(config cfg)
    : input(unwrap(make(std::move(cfg)))) {}
#endif

input::input(std::unique_ptr<state> s) noexcept
    : _state(std::move(s)) {}

result<input> input::make(config cfg) {
    if (!cfg.pin->is_connected()) {
        return error(errc::invalid_arg);
    }
    if (cfg.divider.num < 1 || cfg.divider.den < 1) {
        return error(errc::invalid_arg);
    }

    auto s = std::make_unique<state>(cfg);

    adc_unit_t unit = ADC_UNIT_1;
    if (adc_oneshot_io_to_channel(cfg.pin->num(), &unit, &s->channel) != ESP_OK) {
        return error(errc::invalid_arg);
    }

    adc_oneshot_unit_init_cfg_t unit_cfg{};
    unit_cfg.unit_id = unit;
    if (auto e = wrap(adc_oneshot_new_unit(&unit_cfg, &s->handle)); !e) {
        return error(e.error());
    }

    adc_oneshot_chan_cfg_t chan_cfg{};
    chan_cfg.atten = to_idf(cfg.attenuation);
    chan_cfg.bitwidth = ADC_BITWIDTH_DEFAULT;
    if (auto e = wrap(adc_oneshot_config_channel(s->handle, s->channel, &chan_cfg)); !e) {
        return error(e.error());
    }

    // Factory calibration is best effort. Reads still work without calibration.
    s->cali = create_calibration(unit, s->channel, chan_cfg.atten, ADC_BITWIDTH_DEFAULT);

    return input{std::move(s)};
}

input::~input() = default;
input::input(input&& other) noexcept = default;
input& input::operator=(input&& other) noexcept = default;

idfxx::gpio input::pin() const noexcept {
    return _state ? _state->cfg.pin.get() : gpio::nc();
}

enum attenuation input::attenuation() const noexcept {
    return _state ? _state->cfg.attenuation : attenuation::db_12;
}

divider_ratio input::divider() const noexcept {
    return _state ? _state->cfg.divider : divider_ratio{};
}

bool input::calibrated() const noexcept {
    return _state && _state->cali != nullptr;
}

result<int> input::try_read_raw() {
    if (!_state) {
        return error(errc::invalid_state);
    }
    int raw = 0;
    if (auto e = wrap(adc_oneshot_read(_state->handle, _state->channel, &raw)); !e) {
        return error(e.error());
    }
    return raw;
}

result<quanta::electro::millivolts> input::try_read_voltage() {
    auto pin_mv = try_read_pin_voltage();
    if (!pin_mv) {
        return error(pin_mv.error());
    }
    return _state->cfg.divider.source_voltage(*pin_mv);
}

result<quanta::electro::millivolts> input::try_read_pin_voltage() {
    if (!_state) {
        return error(errc::invalid_state);
    }
    if (!_state->cali) {
        return error(errc::not_supported);
    }
    auto raw = try_read_raw();
    if (!raw) {
        return error(raw.error());
    }
    int mv = 0;
    if (auto e = wrap(adc_cali_raw_to_voltage(_state->cali, *raw, &mv)); !e) {
        return error(e.error());
    }
    return quanta::electro::millivolts{mv};
}

struct sampler::state {
    explicit state(config c)
        : cfg(std::move(c)) {}

    config cfg;
    adc_continuous_handle_t handle = nullptr;
    bool running = false;
    size_t overruns = 0;
    // Reverse map used when parsing: channel number -> configured pin (nc = unconfigured).
    std::array<idfxx::gpio, SOC_ADC_MAX_CHANNEL_NUM> chan_pin{};
    // Calibration handle per configured pin, in cfg.pins order. With curve fitting,
    // each pin owns its own handle. With line fitting, every pin shares one
    // per-unit handle.
    std::vector<adc_cali_handle_t> calis{};
    // Staging buffer for driver reads, parsed into caller-provided samples.
    std::vector<uint8_t> staging{};
    // Reused scratch buffer for the voltage read, which reads and converts in one call. It holds
    // the raw samples between the read and the conversion.
    std::vector<sample> read_scratch{};

    ~state() {
        if (handle && running) {
            (void)adc_continuous_stop(handle);
        }
        // Delete each distinct handle once. This covers both the per-pin handles (curve
        // fitting) and the shared per-unit handle (line fitting).
        for (auto it = calis.begin(); it != calis.end(); ++it) {
            if (*it && std::find(calis.begin(), it, *it) == it) {
                delete_calibration(*it);
            }
        }
        if (handle) {
            (void)adc_continuous_deinit(handle);
        }
    }
};

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
sampler::sampler(config cfg)
    : sampler(unwrap(make(std::move(cfg)))) {}
#endif

sampler::sampler(std::unique_ptr<state> s) noexcept
    : _state(std::move(s)) {}

result<sampler> sampler::make(config cfg) {
    if (cfg.pins->empty() || cfg.pins->size() > SOC_ADC_PATT_LEN_MAX) {
        return error(errc::invalid_arg);
    }
    for (auto pin : *cfg.pins) {
        if (!pin.is_connected()) {
            return error(errc::invalid_arg);
        }
    }
    if (cfg.frame_samples < 1 || cfg.buffer_samples < cfg.frame_samples) {
        return error(errc::invalid_arg);
    }
    if (cfg.sample_rate.count() <= 0) {
        return error(errc::invalid_arg);
    }

    auto s = std::make_unique<state>(std::move(cfg));
    s->chan_pin.fill(gpio::nc());

    // The digital (continuous) controller only serves ADC1 on the supported targets.
    std::vector<adc_channel_t> channels;
    for (auto pin : *s->cfg.pins) {
        adc_unit_t unit = ADC_UNIT_1;
        adc_channel_t channel = ADC_CHANNEL_0;
        if (adc_continuous_io_to_channel(pin.num(), &unit, &channel) != ESP_OK ||
            unit != ADC_UNIT_1) {
            return error(errc::invalid_arg);
        }
        // Each ADC1 channel maps to a single pin, so an already-populated slot means a duplicate
        // pin.
        if (s->chan_pin[channel].is_connected()) {
            return error(errc::invalid_arg);
        }
        channels.push_back(channel);
        s->chan_pin[channel] = pin;
    }

    // The driver requires the frame size to be a multiple of one conversion unit. Round up.
    constexpr size_t conv = SOC_ADC_DIGI_DATA_BYTES_PER_CONV;
    size_t frame_bytes =
        (s->cfg.frame_samples * SOC_ADC_DIGI_RESULT_BYTES + conv - 1) / conv * conv;
    size_t store_bytes = std::max(s->cfg.buffer_samples * SOC_ADC_DIGI_RESULT_BYTES, frame_bytes);
    s->staging.resize(frame_bytes);

    adc_continuous_handle_cfg_t handle_cfg{};
    handle_cfg.max_store_buf_size = store_bytes;
    handle_cfg.conv_frame_size = frame_bytes;
    if (auto e = wrap(adc_continuous_new_handle(&handle_cfg, &s->handle)); !e) {
        return error(e.error());
    }

    std::array<adc_digi_pattern_config_t, SOC_ADC_PATT_LEN_MAX> pattern{};
    for (size_t i = 0; i < channels.size(); ++i) {
        pattern[i].atten = to_idf(s->cfg.attenuation);
        pattern[i].channel = channels[i];
        pattern[i].unit = ADC_UNIT_1;
        pattern[i].bit_width = SOC_ADC_DIGI_MAX_BITWIDTH;
    }

    adc_continuous_config_t dig_cfg{};
    dig_cfg.pattern_num = channels.size();
    dig_cfg.adc_pattern = pattern.data();
    dig_cfg.sample_freq_hz = static_cast<uint32_t>(s->cfg.sample_rate.count());
    dig_cfg.conv_mode = ADC_CONV_SINGLE_UNIT_1;
    if (auto e = wrap(adc_continuous_config(s->handle, &dig_cfg)); !e) {
        return error(e.error());
    }

    // Factory calibration is best effort. Reads still work without calibration.
    [[maybe_unused]] const auto atten = to_idf(s->cfg.attenuation);
    [[maybe_unused]] const auto bitwidth = static_cast<adc_bitwidth_t>(SOC_ADC_DIGI_MAX_BITWIDTH);
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    // Curve fitting calibrates per channel: one handle per pin.
    for (auto channel : channels) {
        s->calis.push_back(create_calibration(ADC_UNIT_1, channel, atten, bitwidth));
    }
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    // Line fitting calibrates per unit: create one handle and share it across pins.
    s->calis.assign(
        channels.size(), create_calibration(ADC_UNIT_1, channels.front(), atten, bitwidth)
    );
#else
    s->calis.assign(channels.size(), nullptr);
#endif

    return sampler{std::move(s)};
}

sampler::~sampler() = default;
sampler::sampler(sampler&& other) noexcept = default;
sampler& sampler::operator=(sampler&& other) noexcept = default;

std::span<const idfxx::gpio> sampler::pins() const noexcept {
    return _state ? std::span<const idfxx::gpio>{*_state->cfg.pins}
                  : std::span<const idfxx::gpio>{};
}

enum attenuation sampler::attenuation() const noexcept {
    return _state ? _state->cfg.attenuation : attenuation::db_12;
}

quanta::frequency::hertz sampler::sample_rate() const noexcept {
    return _state ? _state->cfg.sample_rate : quanta::frequency::hertz{0};
}

bool sampler::running() const noexcept {
    return _state && _state->running;
}

bool sampler::calibrated() const noexcept {
    return _state && std::ranges::all_of(_state->calis, [](auto cali) { return cali != nullptr; });
}

size_t sampler::overruns() const noexcept {
    return _state ? _state->overruns : 0;
}

result<void> sampler::try_start() {
    if (!_state || _state->running) {
        return error(errc::invalid_state);
    }
    if (auto e = wrap(adc_continuous_start(_state->handle)); !e) {
        return error(e.error());
    }
    _state->overruns = 0;
    _state->running = true;
    return {};
}

result<void> sampler::try_stop() {
    if (!_state) {
        return error(errc::invalid_state);
    }
    if (!_state->running) {
        return {};
    }
    if (auto e = wrap(adc_continuous_stop(_state->handle)); !e) {
        return error(e.error());
    }
    _state->running = false;
    return {};
}

result<size_t>
sampler::_try_read(std::span<sample> out, std::optional<std::chrono::milliseconds> timeout) {
    if (!_state || !_state->running) {
        return error(errc::invalid_state);
    }
    if (out.empty()) {
        return error(errc::invalid_arg);
    }

    const size_t want_bytes =
        std::min(out.size() * SOC_ADC_DIGI_RESULT_BYTES, _state->staging.size());

    // Makes one driver read that waits at most timeout_ms. Stores the valid samples in out and
    // returns their number.
    const auto read_once = [&](uint32_t timeout_ms) -> result<size_t> {
        uint32_t out_len = 0;
        esp_err_t err = adc_continuous_read(
            _state->handle, _state->staging.data(), want_bytes, &out_len, timeout_ms
        );
        if (err == ESP_ERR_TIMEOUT) {
            return error(errc::timeout);
        }
        if (err == ESP_ERR_INVALID_STATE) {
            // The internal pool overflowed and samples were dropped. The bytes
            // returned by this read are still valid.
            ++_state->overruns;
        } else if (err != ESP_OK) {
            return error(err);
        }

        size_t count = 0;
        const uint8_t* buf = _state->staging.data();
        for (uint32_t i = 0; i + SOC_ADC_DIGI_RESULT_BYTES <= out_len && count < out.size();
             i += SOC_ADC_DIGI_RESULT_BYTES) {
            adc_digi_output_data_t data;
            std::memcpy(&data, buf + i, sizeof(data));
#if CONFIG_IDF_TARGET_ESP32
            const uint32_t channel = data.type1.channel;
            const int raw = data.type1.data;
#else
            const uint32_t channel = data.type2.channel;
            const int raw = data.type2.data;
#endif
            const idfxx::gpio pin =
                channel < SOC_ADC_MAX_CHANNEL_NUM ? _state->chan_pin[channel] : gpio::nc();
            if (!pin.is_connected()) {
                continue;
            }
            out[count++] = {.pin = pin, .raw = raw};
        }
        return count;
    };

    // A driver read can return only arbiter garbage (entries for channels that were never
    // configured), so the read repeats until at least one valid sample arrives or the timeout
    // passes.
    if (!timeout) {
        for (;;) {
            auto res = read_once(ADC_MAX_DELAY);
            if (!res || *res > 0) {
                return res;
            }
        }
    }

    // The driver converts the wait to ticks as timeout_ms / portTICK_PERIOD_MS, and only
    // ADC_MAX_DELAY waits without a limit. As a result, ticks * portTICK_PERIOD_MS gives the
    // driver a wait of exactly `ticks` ticks. The product is computed in 64 bits and clamped below
    // ADC_MAX_DELAY.
    const auto ticks_to_ms = [](TickType_t ticks) {
        constexpr uint64_t max_ms = ADC_MAX_DELAY - 1;
        const uint64_t ms = uint64_t{ticks} * portTICK_PERIOD_MS;
        return static_cast<uint32_t>(ms > max_ms ? max_ms : ms);
    };

    // A read with no valid samples counts as a read that timed out.
    return idfxx::detail::retry_result(*timeout, [&](TickType_t ticks) -> result<size_t> {
        auto res = read_once(ticks_to_ms(ticks));
        if (res && *res == 0) {
            return error(errc::timeout);
        }
        return res;
    });
}

result<quanta::electro::millivolts> sampler::try_to_voltage(const sample& s) const {
    quanta::electro::millivolts mv{0};
    if (auto e = try_to_voltage(std::span{&s, 1}, std::span{&mv, 1}); !e) {
        return error(e.error());
    }
    return mv;
}

result<quanta::electro::millivolts> sampler::try_to_voltage(int raw) const {
    if (!_state || _state->cfg.pins->size() != 1) {
        return error(errc::invalid_state);
    }
    return try_to_voltage(sample{.pin = _state->cfg.pins->front(), .raw = raw});
}

result<void> sampler::try_to_voltage(
    std::span<const sample> in,
    std::span<quanta::electro::millivolts> out
) const {
    if (!_state) {
        return error(errc::invalid_state);
    }
    if (out.size() < in.size()) {
        return error(errc::invalid_arg);
    }

    // Resolve each sample's calibration handle by its pin, and cache the last
    // result. All samples from a single-pin sampler have the same pin, so the
    // cache always hits. For alternating multi-pin data, each sample needs a
    // search of the pin list, which is small (≤ SOC_ADC_PATT_LEN_MAX).
    idfxx::gpio cached_pin = gpio::nc();
    adc_cali_handle_t cached_cali = nullptr;
    for (size_t i = 0; i < in.size(); ++i) {
        if (i == 0 || in[i].pin != cached_pin) {
            auto it = std::ranges::find(*_state->cfg.pins, in[i].pin);
            if (it == _state->cfg.pins->end()) {
                return error(errc::invalid_arg);
            }
            cached_cali = _state->calis[static_cast<size_t>(it - _state->cfg.pins->begin())];
            cached_pin = in[i].pin;
        }
        if (!cached_cali) {
            return error(errc::not_supported);
        }
        int mv = 0;
        if (auto e = wrap(adc_cali_raw_to_voltage(cached_cali, in[i].raw, &mv)); !e) {
            return error(e.error());
        }
        out[i] = quanta::electro::millivolts{mv};
    }
    return {};
}

result<size_t> sampler::_read_voltage(
    std::span<quanta::electro::millivolts> out,
    std::optional<std::chrono::milliseconds> timeout
) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    if (_state->read_scratch.size() < out.size()) {
        _state->read_scratch.resize(out.size());
    }
    std::span<sample> scratch{_state->read_scratch.data(), out.size()};

    auto n = _try_read(scratch, timeout);
    if (!n) {
        return error(n.error());
    }
    if (auto e = try_to_voltage(scratch.first(*n), out.first(*n)); !e) {
        return error(e.error());
    }
    return *n;
}

} // namespace idfxx::adc

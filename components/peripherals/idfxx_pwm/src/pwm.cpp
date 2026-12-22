// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/pwm>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <driver/ledc.h>
#include <esp_clk_tree.h>
#include <esp_idf_version.h>
#include <esp_log.h>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

// Verify enum values match ESP-IDF constants
using namespace idfxx::pwm;

static_assert(std::to_underlying(channel::ch_0) == LEDC_CHANNEL_0);
static_assert(std::to_underlying(channel::ch_1) == LEDC_CHANNEL_1);
static_assert(std::to_underlying(channel::ch_2) == LEDC_CHANNEL_2);
static_assert(std::to_underlying(channel::ch_3) == LEDC_CHANNEL_3);
static_assert(std::to_underlying(channel::ch_4) == LEDC_CHANNEL_4);
static_assert(std::to_underlying(channel::ch_5) == LEDC_CHANNEL_5);
#if SOC_LEDC_CHANNEL_NUM > 6
static_assert(std::to_underlying(channel::ch_6) == LEDC_CHANNEL_6);
#endif
#if SOC_LEDC_CHANNEL_NUM > 7
static_assert(std::to_underlying(channel::ch_7) == LEDC_CHANNEL_7);
#endif

static_assert(std::to_underlying(fade_mode::no_wait) == LEDC_FADE_NO_WAIT);
static_assert(std::to_underlying(fade_mode::wait_done) == LEDC_FADE_WAIT_DONE);

namespace {

const char* TAG = "idfxx::pwm";

// Per-timer state protected by a mutex.
// Tracks configuration for auto-allocation matching.
struct timer_state {
    std::mutex mutex;
    uint8_t resolution_bits = 0; // 0 = unconfigured
    int64_t frequency_hz = 0;    // The requested frequency. The divider can round the actual one.
    // The source that the timer runs from. It is never auto_select once the timer is configured.
    enum clk_source clk_source = clk_source::auto_select;
    bool paused = false; // protected by config_mutex, not by the mutex of the timer
};
timer_state timers[LEDC_SPEED_MODE_MAX][SOC_LEDC_TIMER_NUM];

// Serializes timer configuration, because the low-speed timers share a clock. It also prevents a
// timer from being deconfigured while an output starts on it, and serializes output starts. When a
// function locks more than one mutex, the order is config_mutex,
// channel_state::mutex, timer_state::mutex. Only a function that holds config_mutex can lock the
// mutexes of two channels.
std::mutex config_mutex;

using fade_callback = std::move_only_function<bool() const>;

// The fade-end callback of a channel. The driver gets a pointer to the slot, which is never freed.
// It does not get a pointer to the callback, because it can still use a pointer that was replaced.
struct fade_cb_slot {
    std::atomic<const fade_callback*> callback = nullptr;
    std::atomic<uint32_t> running = 0; // the number of calls that are in progress

    // Replaces the callback. When this returns, the previous callback can be freed.
    void set(const fade_callback* cb) {
        callback = cb;
        while (running != 0) {
        }
    }
};

// Per-channel state protected by a mutex.
// Tracks ownership (generation counter) and active status.
struct channel_state {
    std::mutex mutex;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    bool configured = false; // true once ledc_channel_config has been called
#endif
    uint32_t gen = 0;
    bool active = false;
    bool keep_alive = false; // the output needs its clock in light sleep
    bool output_invert = false;
    bool fading = false; // true if a fade was started, and it was not stopped
    idfxx::gpio::level idle_level = idfxx::gpio::level::low; // the level after the next teardown
    fade_cb_slot fade_cb;
    idfxx::gpio gpio;
    ledc_timer_t ledc_timer = LEDC_TIMER_0;
};
channel_state channels[LEDC_SPEED_MODE_MAX][SOC_LEDC_CHANNEL_NUM];

// True once a timer was configured. The driver cannot install the fade service before that.
// Protected by config_mutex.
bool driver_initialized = false;

ledc_mode_t to_ledc(enum speed_mode mode) {
    switch (mode) {
#if SOC_LEDC_SUPPORT_HS_MODE
    case speed_mode::high_speed:
        return LEDC_HIGH_SPEED_MODE;
#endif
    default:
        return LEDC_LOW_SPEED_MODE;
    }
}

ledc_clk_cfg_t to_ledc(enum clk_source src) {
    switch (src) {
#if SOC_LEDC_SUPPORT_APB_CLOCK
    case clk_source::apb:
        return LEDC_USE_APB_CLK;
#endif
#if SOC_LEDC_SUPPORT_REF_TICK
    case clk_source::ref_tick:
        return LEDC_USE_REF_TICK;
#endif
#if SOC_LEDC_SUPPORT_PLL_DIV_CLOCK
    case clk_source::pll_div:
        return LEDC_USE_PLL_DIV_CLK;
#endif
#if SOC_LEDC_SUPPORT_XTAL_CLOCK
    case clk_source::xtal:
        return LEDC_USE_XTAL_CLK;
#endif
    case clk_source::rc_fast:
        return LEDC_USE_RC_FAST_CLK;
    default:
        return LEDC_AUTO_CLK;
    }
}

// The sources that auto_select tries, in order. This is the order that the driver uses for
// LEDC_AUTO_CLK. The driver is always given a specific source, because it does not report which
// source LEDC_AUTO_CLK selected.
constexpr enum clk_source low_speed_sources[] = {
#if SOC_LEDC_SUPPORT_REF_TICK
    clk_source::ref_tick,
#endif
#if SOC_LEDC_SUPPORT_APB_CLOCK
    clk_source::apb,
#endif
#if SOC_LEDC_SUPPORT_XTAL_CLOCK
    clk_source::xtal,
#endif
#if SOC_LEDC_SUPPORT_PLL_DIV_CLOCK
    clk_source::pll_div,
#endif
    clk_source::rc_fast,
};

#if SOC_LEDC_SUPPORT_HS_MODE
constexpr enum clk_source high_speed_sources[] = {clk_source::ref_tick, clk_source::apb};
#endif

std::span<const enum clk_source> auto_sources(ledc_mode_t mode) {
#if SOC_LEDC_SUPPORT_HS_MODE
    if (mode == LEDC_HIGH_SPEED_MODE) {
        return high_speed_sources;
    }
#endif
    return low_speed_sources;
}

// Returns the setting of the clock that all low-speed timers share, for a timer that runs from
// `src`. High-speed timers do not share a clock.
std::optional<enum clk_source> shared_clock(ledc_mode_t mode, enum clk_source src) {
    if (mode != LEDC_LOW_SPEED_MODE) {
        return std::nullopt;
    }
#if SOC_LEDC_SUPPORT_REF_TICK
    // Each timer selects REF_TICK for itself, but the shared clock must then be APB.
    if (src == clk_source::ref_tick) {
        return clk_source::apb;
    }
#endif
    return src;
}

// Returns true if the timer's divider can make `freq_hz` from `src`. The driver has the same check,
// but its 32-bit arithmetic wraps for a high frequency at a high resolution.
bool can_make(enum clk_source src, int64_t freq_hz, uint8_t resolution_bits) {
    // The divider has 10 integer bits and 8 fractional bits, and is at least 1.
    constexpr unsigned int fractional_bits = 8;
    constexpr uint64_t min_divider = 1u << fractional_bits;
    constexpr uint64_t max_divider = 0x3FFFF;

    if (freq_hz > std::numeric_limits<uint32_t>::max()) {
        return false;
    }
    // The precision only matters for RC_FAST, which is measured once. The others are fixed.
    constexpr auto precision = ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED;
    uint32_t src_hz = 0;
    if (esp_clk_tree_src_get_freq_hz(
            static_cast<soc_module_clk_t>(to_ledc(src)), precision, &src_hz
        ) != ESP_OK) {
        return false;
    }
    const uint64_t ticks_hz = static_cast<uint64_t>(freq_hz) << resolution_bits;
    const uint64_t divider =
        ((static_cast<uint64_t>(src_hz) << fractional_bits) + ticks_hz / 2) / ticks_hz;
    return divider >= min_divider && divider <= max_divider;
}

// Returns the source to configure a timer with. Requires config_mutex to be locked.
idfxx::result<enum clk_source>
select_source(ledc_mode_t mode, unsigned int num, const timer::config& cfg) {
    // Find the shared clock setting that the other configured timers need. They all need the same
    // one. A timer does not conflict with its own previous configuration.
    std::optional<enum clk_source> in_use;
    for (unsigned int t = 0; t < SOC_LEDC_TIMER_NUM && !in_use; ++t) {
        auto& state = timers[mode][t];
        std::scoped_lock lock(state.mutex);
        if (t != num && state.resolution_bits > 0) {
            in_use = shared_clock(mode, state.clk_source);
        }
    }

    const bool automatic = cfg.clk_source == clk_source::auto_select;
    const auto candidates =
        automatic ? auto_sources(mode) : std::span<const enum clk_source>(&cfg.clk_source, 1);
    bool conflict = false;
    for (auto src : candidates) {
        if (!can_make(src, cfg.frequency->count(), cfg.resolution_bits)) {
            continue;
        }
        if (in_use && shared_clock(mode, src) != in_use) {
            conflict = true;
            continue;
        }
        return src;
    }
    if (conflict) {
        ESP_LOGD(TAG, "Timer %u needs a different clock source than the timers in use", num);
        return idfxx::error(idfxx::errc::invalid_state);
    }
    ESP_LOGD(TAG, "No clock source can make the frequency and resolution of timer %u", num);
    return idfxx::error(idfxx::errc::fail);
}

ledc_channel_t to_ledc(enum channel ch) {
    return static_cast<ledc_channel_t>(std::to_underlying(ch));
}

// Returns true if the clock source can run in light sleep.
bool runs_in_light_sleep(enum clk_source src) {
#if SOC_LEDC_SUPPORT_XTAL_CLOCK
    if (src == clk_source::xtal) {
        return true;
    }
#endif
    return src == clk_source::rc_fast;
}

// Removes the configuration of a timer from the driver.
esp_err_t remove_timer(ledc_mode_t mode, ledc_timer_t ledc_timer) {
    // The driver only removes the configuration of a paused timer.
    if (auto err = ledc_timer_pause(mode, ledc_timer); err != ESP_OK) {
        return err;
    }
    ledc_timer_config_t cfg{};
    cfg.speed_mode = mode;
    cfg.timer_num = ledc_timer;
    cfg.deconfigure = true;
    return ledc_timer_config(&cfg);
}

// Gives a low-speed timer a new configuration that uses another clock source. The outputs of the
// timer stay connected to it. If this fails, the timer keeps its old configuration. Requires
// config_mutex to be locked.
esp_err_t change_clk_source(const ledc_timer_config_t& cfg, enum clk_source source) {
    constexpr auto mode = LEDC_LOW_SPEED_MODE;
    auto& state = timers[mode][cfg.timer_num];
    ledc_timer_config_t old_cfg = cfg;
    enum clk_source old_source;
    {
        std::scoped_lock lock(state.mutex);
        old_source = state.clk_source;
        old_cfg.duty_resolution = static_cast<ledc_timer_bit_t>(state.resolution_bits);
        old_cfg.freq_hz = static_cast<uint32_t>(state.frequency_hz);
        old_cfg.clk_cfg = to_ledc(old_source);
    }

    // While the driver keeps a clock running in light sleep, it does not do the same for a new
    // shared clock. An output with sleep_mode::keep_alive would then stop in light sleep. The
    // driver releases the old clock when the configuration of the timer is removed.
    if (auto err = remove_timer(mode, cfg.timer_num); err != ESP_OK) {
        return err;
    }
    if (auto err = ledc_timer_config(&cfg); err != ESP_OK) {
        // The outputs still need the timer.
        if (auto old_err = ledc_timer_config(&old_cfg); old_err != ESP_OK) {
            ESP_LOGE(TAG, "Timer %d stopped: %s", cfg.timer_num, esp_err_to_name(old_err));
        }
        if (state.paused) {
            ledc_timer_pause(mode, cfg.timer_num);
        }
        return err;
    }

    // When a timer gets a clock that stops in light sleep, the driver forgets that the outputs of
    // the timer need a clock. It only records this again when an output is connected to a timer
    // that it did not use before. The driver counts the outputs, so all of them must leave the
    // timer before the first one is connected again.
    if (!runs_in_light_sleep(old_source) && runs_in_light_sleep(source)) {
        std::array<std::unique_lock<std::mutex>, SOC_LEDC_CHANNEL_NUM> ch_locks;
        for (size_t c = 0; c < ch_locks.size(); ++c) {
            ch_locks[c] = std::unique_lock(channels[mode][c].mutex);
        }
        const auto other = cfg.timer_num == LEDC_TIMER_0 ? LEDC_TIMER_1 : LEDC_TIMER_0;
        for (auto target : {other, cfg.timer_num}) {
            for (int c = 0; c < SOC_LEDC_CHANNEL_NUM; ++c) {
                const auto& ch = channels[mode][c];
                if (ch.active && ch.keep_alive && ch.ledc_timer == cfg.timer_num) {
                    ledc_bind_channel_timer(mode, static_cast<ledc_channel_t>(c), target);
                }
            }
        }
    }
    return ESP_OK;
}

bool is_valid(enum channel ch) {
    return std::to_underlying(ch) >= 0 && std::to_underlying(ch) < SOC_LEDC_CHANNEL_NUM;
}

struct configure_result {
    uint32_t gen;
    uint32_t duty_ticks;
};

// Returns true if an active channel uses the timer. Requires config_mutex to be locked, so that no
// output can start on the timer after the check.
bool has_active_output(ledc_mode_t mode, unsigned int num) {
    for (auto& state : channels[mode]) {
        std::scoped_lock ch_lock(state.mutex);
        if (state.active && state.ledc_timer == static_cast<ledc_timer_t>(num)) {
            return true;
        }
    }
    return false;
}

#if !SOC_LEDC_SUPPORT_FADE_STOP
// Waits until the fade that was started on the channel ends. A fade does not advance while its
// timer is paused, so the timer runs during the wait. Requires config_mutex and the channel_state
// to be locked.
void wait_for_fade(ledc_mode_t mode, ledc_channel_t ch, channel_state& state) {
    if (!state.fading) {
        return;
    }
    const bool paused = timers[mode][state.ledc_timer].paused;
    if (paused) {
        ledc_timer_resume(mode, state.ledc_timer);
    }
    // The driver waits for the end of the fade before it sets a duty.
    ledc_set_duty(mode, ch, 0);
    state.fading = false;
    if (paused) {
        ledc_timer_pause(mode, state.ledc_timer);
    }
}
#endif

// Removes the configuration of a configured timer. Requires config_mutex to be locked.
idfxx::result<void> deconfigure_timer(ledc_mode_t mode, unsigned int num) {
    const auto ledc_timer = static_cast<ledc_timer_t>(num);
    if (has_active_output(mode, num)) {
        ESP_LOGD(TAG, "Timer %u has an active output", num);
        return idfxx::error(idfxx::errc::invalid_state);
    }
#if !SOC_LEDC_SUPPORT_FADE_STOP
    // A fade that was in progress when its output was stopped still runs. It must end before the
    // timer stops.
    for (int c = 0; c < SOC_LEDC_CHANNEL_NUM; ++c) {
        auto& state = channels[mode][c];
        std::scoped_lock ch_lock(state.mutex);
        if (state.ledc_timer == ledc_timer) {
            wait_for_fade(mode, static_cast<ledc_channel_t>(c), state);
        }
    }
#endif

    if (auto err = remove_timer(mode, ledc_timer); err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to deconfigure LEDC timer %u: %s", num, esp_err_to_name(err));
        return idfxx::error(err);
    }

    {
        auto& state = timers[mode][num];
        std::scoped_lock tmr_lock(state.mutex);
        state.resolution_bits = 0;
    }

    // The driver then lets the shared clock stop in light sleep, even if an output with
    // sleep_mode::keep_alive on another timer needs it. Make the driver keep the clock running
    // again.
    if (mode == LEDC_LOW_SPEED_MODE) {
        for (int c = 0; c < SOC_LEDC_CHANNEL_NUM; ++c) {
            auto& ch_state = channels[mode][c];
            std::scoped_lock ch_lock(ch_state.mutex);
            if (!ch_state.active || !ch_state.keep_alive) {
                continue;
            }
            auto& other = timers[mode][ch_state.ledc_timer];
            std::scoped_lock tmr_lock(other.mutex);
            if (!runs_in_light_sleep(other.clk_source)) {
                continue;
            }
#if SOC_LEDC_HAS_TIMER_SPECIFIC_MUX
            // On these targets, the driver forgets that an output needs the clock if the clock was
            // already kept running when the output started. It records this when the output is
            // connected to its timer again. One output is enough. The driver logs a warning for the
            // timer that was removed.
            const auto ledc_ch = static_cast<ledc_channel_t>(c);
            ledc_bind_channel_timer(mode, ledc_ch, ledc_timer);
            ledc_bind_channel_timer(mode, ledc_ch, ch_state.ledc_timer);
            break;
#else
            // The driver does this when the frequency of the timer is set. Set the frequency that
            // the timer already has.
            const auto freq_hz = static_cast<uint32_t>(other.frequency_hz);
            if (auto err = ledc_set_freq(mode, ch_state.ledc_timer, freq_hz); err != ESP_OK) {
                ESP_LOGW(TAG, "An output can stop in light sleep: %s", esp_err_to_name(err));
            }
#endif
        }
    }
    return {};
}

// Ends a fade that is in progress. The driver blocks the next change of the duty until the fade
// ends, and a fade never ends if its timer is stopped. Requires the channel_state to be locked.
void stop_fade(ledc_mode_t mode, ledc_channel_t ch, channel_state& state) {
#if SOC_LEDC_SUPPORT_FADE_STOP
    if (state.fading) {
        ledc_fade_stop(mode, ch);
        state.fading = false;
    }
#endif
}

} // namespace

namespace idfxx::pwm {

// ======================================================================
// timer
// ======================================================================

// Requires config_mutex to be locked.
static result<void> _configure_timer(const timer& tmr, const timer::config& cfg) {
    const unsigned int num = tmr.num();
    if (cfg.frequency->count() <= 0) {
        ESP_LOGD(TAG, "Field 'frequency' has an invalid value");
        return error(errc::invalid_arg);
    }
    if (cfg.resolution_bits < 1 || cfg.resolution_bits > SOC_LEDC_TIMER_BIT_WIDTH) {
        ESP_LOGD(TAG, "Field 'resolution_bits' has an invalid value (%d)", cfg.resolution_bits);
        return error(errc::invalid_arg);
    }

    const auto ledc_mode = to_ledc(tmr.speed_mode());
#if SOC_LEDC_SUPPORT_HS_MODE
    if (ledc_mode == LEDC_HIGH_SPEED_MODE && cfg.clk_source == clk_source::rc_fast) {
        ESP_LOGD(TAG, "Field 'clk_source' is not available in high-speed mode");
        return error(errc::invalid_arg);
    }
#endif

    // The duty and the high point of an output are in ticks, so their meaning depends on the
    // resolution. A change of the frequency or the clock source keeps the duty cycle.
    if (cfg.resolution_bits != tmr.resolution_bits() && has_active_output(ledc_mode, num)) {
        ESP_LOGD(TAG, "Cannot change the resolution of timer %u, which has an active output", num);
        return error(errc::invalid_state);
    }
    auto source = select_source(ledc_mode, num, cfg);
    if (!source) {
        return error(source.error());
    }

    ledc_timer_config_t timer_cfg{
        .speed_mode = ledc_mode,
        .duty_resolution = static_cast<ledc_timer_bit_t>(cfg.resolution_bits),
        .timer_num = static_cast<ledc_timer_t>(num),
        .freq_hz = static_cast<uint32_t>(cfg.frequency->count()),
        .clk_cfg = to_ledc(*source),
        .deconfigure = false,
    };

    const bool new_source =
        ledc_mode == LEDC_LOW_SPEED_MODE && tmr.clk_source().value_or(*source) != *source;
    if (auto err =
            new_source ? change_clk_source(timer_cfg, *source) : ledc_timer_config(&timer_cfg);
        err != ESP_OK) {
        ESP_LOGD(
            TAG,
            "Failed to configure LEDC timer %u (Frequency: %d Hz, Resolution: %d bits): %s",
            num,
            static_cast<int>(cfg.frequency->count()),
            cfg.resolution_bits,
            esp_err_to_name(err)
        );
        return error(err);
    }

    driver_initialized = true;
    {
        auto& state = timers[ledc_mode][num];
        std::scoped_lock lock(state.mutex);
        state.paused = false;
        state.clk_source = *source;
        state.frequency_hz = cfg.frequency->count();
        state.resolution_bits = cfg.resolution_bits;
    }

    ESP_LOGD(
        TAG,
        "LEDC timer %d configured (Frequency: %d Hz, Resolution: %d bits)",
        num,
        static_cast<int>(cfg.frequency->count()),
        cfg.resolution_bits
    );
    return {};
}

result<void> timer::try_configure(const config& cfg) {
    std::scoped_lock config_lock(config_mutex);
    return _configure_timer(*this, cfg);
}

result<void> timer::try_deconfigure() {
    std::scoped_lock lock(config_mutex);
    if (!is_configured()) {
        return {};
    }
    return deconfigure_timer(to_ledc(_speed_mode), _num);
}

bool timer::is_configured() const noexcept {
    auto& state = timers[to_ledc(_speed_mode)][_num];
    std::scoped_lock lock(state.mutex);
    return state.resolution_bits > 0;
}

uint8_t timer::resolution_bits() const noexcept {
    auto& state = timers[to_ledc(_speed_mode)][_num];
    std::scoped_lock lock(state.mutex);
    return state.resolution_bits;
}

std::optional<enum clk_source> timer::clk_source() const noexcept {
    auto& state = timers[to_ledc(_speed_mode)][_num];
    std::scoped_lock lock(state.mutex);
    if (state.resolution_bits == 0) {
        return std::nullopt;
    }
    return state.clk_source;
}

uint32_t timer::max_ticks() const noexcept {
    auto& state = timers[to_ledc(_speed_mode)][_num];
    std::scoped_lock lock(state.mutex);
    return 1u << state.resolution_bits;
}

result<void> timer::try_set_frequency(quanta::frequency::hertz frequency) {
    std::scoped_lock config_lock(config_mutex);
    const auto source = clk_source();
    if (!source) {
        return error(errc::invalid_state);
    }
    if (frequency.count() <= 0) {
        return error(errc::invalid_arg);
    }
    if (!can_make(*source, frequency.count(), resolution_bits())) {
        ESP_LOGD(TAG, "The clock source of timer %u cannot make the frequency", _num);
        return error(errc::fail);
    }
    if (auto err = ledc_set_freq(
            to_ledc(_speed_mode),
            static_cast<ledc_timer_t>(_num),
            static_cast<uint32_t>(frequency.count())
        );
        err != ESP_OK) {
        return error(err);
    }
    auto& state = timers[to_ledc(_speed_mode)][_num];
    std::scoped_lock lock(state.mutex);
    state.frequency_hz = frequency.count();
    return {};
}

quanta::frequency::hertz timer::frequency() const {
    if (!is_configured()) {
        return quanta::frequency::hertz{0};
    }
    return quanta::frequency::hertz{
        static_cast<int64_t>(ledc_get_freq(to_ledc(_speed_mode), static_cast<ledc_timer_t>(_num)))
    };
}

std::chrono::nanoseconds timer::period() const {
    auto freq = frequency();
    if (freq.count() <= 0) {
        return std::chrono::nanoseconds{0};
    }
    return std::chrono::nanoseconds{1'000'000'000 / freq.count()};
}

std::chrono::nanoseconds timer::tick_period() const {
    auto max = max_ticks();
    if (max == 0) {
        return std::chrono::nanoseconds{0};
    }
    return period() / max;
}

result<void> timer::try_pause() {
    std::scoped_lock config_lock(config_mutex);
    const auto ledc_mode = to_ledc(_speed_mode);
    auto r = wrap(ledc_timer_pause(ledc_mode, static_cast<ledc_timer_t>(_num)));
    if (r) {
        timers[ledc_mode][_num].paused = true;
    }
    return r;
}

result<void> timer::try_resume() {
    std::scoped_lock config_lock(config_mutex);
    const auto ledc_mode = to_ledc(_speed_mode);
    auto r = wrap(ledc_timer_resume(ledc_mode, static_cast<ledc_timer_t>(_num)));
    if (r) {
        timers[ledc_mode][_num].paused = false;
    }
    return r;
}

result<void> timer::try_reset() {
    return wrap(ledc_timer_rst(to_ledc(_speed_mode), static_cast<ledc_timer_t>(_num)));
}

// ======================================================================
// output
// ======================================================================

result<output> try_start(idfxx::gpio gpio, const timer& tmr, enum channel ch) {
    return try_start(gpio, tmr, ch, output_config{});
}

result<output>
try_start(idfxx::gpio gpio, const timer& tmr, enum channel ch, const output_config& cfg) {
    if (!is_valid(ch)) {
        ESP_LOGD(TAG, "Argument 'ch' has an invalid value");
        return error(errc::invalid_arg);
    }
    // The timer must not be deconfigured before the channel is marked active.
    std::scoped_lock config_lock(config_mutex);
    auto& state = channels[to_ledc(tmr.speed_mode())][std::to_underlying(ch)];
    std::scoped_lock lock(state.mutex);
    return output::_make(gpio, tmr, ch, cfg);
}

result<output> try_start(idfxx::gpio gpio, const timer::config& cfg) {
    return try_start(gpio, cfg, output_config{});
}

result<output> try_start(idfxx::gpio gpio, const timer::config& cfg, const output_config& out_cfg) {
    if (!gpio.is_connected()) {
        ESP_LOGD(TAG, "Argument 'gpio' has an invalid value");
        return error(errc::invalid_arg);
    }
    if (std::isnan(out_cfg.duty)) {
        ESP_LOGD(TAG, "Field 'duty' is NaN");
        return error(errc::invalid_arg);
    }

    constexpr auto mode = speed_mode::low_speed;
    const auto ledc_mode = to_ledc(mode);

    // No other task can configure the timer or use the channel until the output starts.
    std::scoped_lock config_lock(config_mutex);

    // Step 1: Find a matching or free timer
    int matched_timer = -1;
    int free_timer = -1;

    for (int t = 0; t < SOC_LEDC_TIMER_NUM; ++t) {
        auto& state = timers[ledc_mode][t];
        std::scoped_lock tmr_lock(state.mutex);
        if (state.resolution_bits == 0) {
            if (free_timer < 0) {
                free_timer = t;
            }
            continue;
        }
        // An output on a paused timer has no PWM signal.
        if (!state.paused && state.frequency_hz == cfg.frequency->count() &&
            state.resolution_bits == cfg.resolution_bits &&
            (cfg.clk_source == clk_source::auto_select || state.clk_source == cfg.clk_source)) {
            matched_timer = t;
            break;
        }
    }

    unsigned int timer_num;
    if (matched_timer >= 0) {
        timer_num = matched_timer;
        ESP_LOGD(TAG, "Auto-allocate: reusing timer %u", timer_num);
    } else if (free_timer >= 0) {
        timer_num = free_timer;
        timer tmr{timer_num, mode};
        auto r = _configure_timer(tmr, cfg);
        if (!r) {
            return error(r.error());
        }
        ESP_LOGD(TAG, "Auto-allocate: configured new timer %u", timer_num);
    } else {
        ESP_LOGD(TAG, "Auto-allocate: no free timer available");
        return error(errc::not_found);
    }

    timer tmr{timer_num, mode};

    // Step 2: Find a channel. If all are in use, the output that already uses the GPIO is replaced.
    int free_channel = -1;
    int fading_channel = -1;
    int gpio_channel = -1;
    for (int c = 0; c < SOC_LEDC_CHANNEL_NUM && free_channel < 0; ++c) {
        auto& state = channels[ledc_mode][c];
        std::scoped_lock ch_lock(state.mutex);
        if (state.active) {
            if (state.gpio == gpio) {
                gpio_channel = c;
            }
        } else if (state.fading) {
            // The fade cannot be stopped, so an output can only start on the channel when it ends.
            fading_channel = c;
        } else {
            free_channel = c;
        }
    }
    const int c = free_channel >= 0 ? free_channel
        : gpio_channel >= 0         ? gpio_channel
                                    : fading_channel;
    result<output> out = error(errc::not_found);
    if (c >= 0) {
        std::scoped_lock ch_lock(channels[ledc_mode][c].mutex);
        out = output::_make(gpio, tmr, static_cast<enum channel>(c), out_cfg);
    } else {
        ESP_LOGD(TAG, "Auto-allocate: no free channel available");
    }

    // A timer that has no output must not stay allocated and limit the clock source of the others.
    if (!out && matched_timer < 0) {
        deconfigure_timer(ledc_mode, timer_num);
    }
    return out;
}

// Drives the idle level of an output that no longer has a channel. The pin is then a plain GPIO.
// The inversion was part of the channel's configuration, so it is applied to the level here.
static result<void> _drive_idle(idfxx::gpio gpio, idfxx::gpio::level idle_level, bool inverted) {
    const bool high = (idle_level == idfxx::gpio::level::high) != inverted;
    gpio.set_level(high ? idfxx::gpio::level::high : idfxx::gpio::level::low);
    return gpio.try_set_pull_mode(idfxx::gpio::pull_mode::floating).and_then([&] {
        return gpio.try_set_direction(idfxx::gpio::mode::output);
    });
}

// requires channel_state for channel to be locked
static result<void>
_deconfigure_channel(ledc_mode_t ledc_mode, ledc_channel_t ledc_ch, idfxx::gpio::level idle_level) {
    auto& state = channels[ledc_mode][ledc_ch];
    if (!state.active) {
        return {};
    }

    state.fade_cb.set(nullptr);
    stop_fade(ledc_mode, ledc_ch, state);
    auto err = ledc_stop(ledc_mode, ledc_ch, static_cast<uint32_t>(idle_level));

    state.active = false;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    // On IDF 6.0+, properly deconfigure the channel to release GPIO pins and reservations.
    ledc_channel_config_t decfg{};
    decfg.speed_mode = ledc_mode;
    decfg.channel = ledc_ch;
    decfg.deconfigure = true;
    ledc_channel_config(&decfg);
    state.configured = false;
#else
    state.gpio.reset();
#endif

    auto r = _drive_idle(state.gpio, idle_level, state.output_invert);
    state.gpio = idfxx::gpio_nc;

    if (err != ESP_OK) {
        return error(err);
    }
    return r;
}

// Stops the outputs of the other channels that drive `gpio`. The pin can only carry the signal of
// one channel, and the teardown of a channel disables its pin. Without this, an old output would
// disable the pin of a newer one. Requires config_mutex to be locked.
static void _take_gpio(idfxx::gpio gpio, ledc_mode_t ledc_mode, ledc_channel_t ledc_ch) {
    for (int m = 0; m < LEDC_SPEED_MODE_MAX; ++m) {
        for (int c = 0; c < SOC_LEDC_CHANNEL_NUM; ++c) {
            if (m == ledc_mode && c == ledc_ch) {
                continue;
            }
            auto& state = channels[m][c];
            std::scoped_lock lock(state.mutex);
            if (state.active && state.gpio == gpio) {
                _deconfigure_channel(
                    static_cast<ledc_mode_t>(m), static_cast<ledc_channel_t>(c), state.idle_level
                );
            }
        }
    }
}

// Returns the duty that the driver gets. At the widest resolution, the duty counter of most targets
// overflows at a duty of max_ticks(), so the duty is limited to one tick less.
static uint32_t driver_duty(const timer& tmr, uint32_t duty) {
    if (tmr.resolution_bits() == SOC_LEDC_TIMER_BIT_WIDTH) {
        return std::min(duty, tmr.max_ticks() - 1);
    }
    return duty;
}

// requires channel_state for channel and config_mutex to be locked
static result<configure_result>
_configure_channel(enum channel ch, idfxx::gpio gpio, const timer& tmr, const output_config& cfg) {
    if (!tmr.is_configured()) {
        ESP_LOGD(TAG, "Timer %u is not configured", tmr.num());
        return error(errc::invalid_state);
    }
    const uint32_t max_ticks = tmr.max_ticks();
    if (!gpio.is_output_capable()) {
        ESP_LOGD(TAG, "Argument 'gpio' has an invalid value");
        return error(errc::invalid_arg);
    }
    if (std::isnan(cfg.duty)) {
        ESP_LOGD(TAG, "Field 'duty' is NaN");
        return error(errc::invalid_arg);
    }
    // The driver drops a high point that is out of range without reporting it.
    if (cfg.hpoint >= max_ticks) {
        ESP_LOGD(TAG, "Field 'hpoint' is out of range");
        return error(errc::invalid_arg);
    }

    auto ledc_mode = to_ledc(tmr.speed_mode());
    auto& state = channels[ledc_mode][std::to_underlying(ch)];
    auto ledc_timer = static_cast<ledc_timer_t>(tmr.num());
    auto ledc_ch = to_ledc(ch);
    auto duty =
        static_cast<uint32_t>(std::clamp(cfg.duty, 0.0f, 1.0f) * static_cast<float>(max_ticks));

    // A previous output loses the channel here, even if the new configuration fails.
    if (state.gpio != gpio) {
        // Its GPIO gets the idle level.
        _deconfigure_channel(ledc_mode, ledc_ch, state.idle_level);
    }
    // The previous output drove the same GPIO if it is still active. That GPIO gets the idle level
    // only if the start fails, because otherwise the new output drives it.
    const bool replaces = state.active;
    auto fail = [&](esp_err_t err) {
        if (replaces) {
            _drive_idle(gpio, state.idle_level, state.output_invert);
        }
        return error(err);
    };
    state.fade_cb.set(nullptr);
    stop_fade(ledc_mode, ledc_ch, state);
#if !SOC_LEDC_SUPPORT_FADE_STOP
    wait_for_fade(ledc_mode, ledc_ch, state);
#endif
    state.active = false;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    if (state.configured) {
        // Deconfigure the old channel to release GPIO pins and reservations.
        ledc_channel_config_t decfg{};
        decfg.speed_mode = ledc_mode;
        decfg.channel = ledc_ch;
        decfg.deconfigure = true;
        ledc_channel_config(&decfg);
        state.configured = false;
    }
#else
    state.gpio.reset();
#endif
    state.gpio = idfxx::gpio_nc;
    _take_gpio(gpio, ledc_mode, ledc_ch);

    ledc_channel_config_t ch_cfg{
        .gpio_num = gpio.num(),
        .speed_mode = ledc_mode,
        .channel = ledc_ch,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = ledc_timer,
        .duty = driver_duty(tmr, duty),
        .hpoint = static_cast<int>(cfg.hpoint),
        .sleep_mode = static_cast<ledc_sleep_mode_t>(std::to_underlying(cfg.sleep_mode)),
        .flags = {.output_invert = cfg.output_invert ? 1u : 0u},
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
        .deconfigure = false,
#endif
    };

    if (auto err = ledc_channel_config(&ch_cfg); err != ESP_OK) {
        ESP_LOGD(
            TAG,
            "Failed to configure LEDC channel %d (Timer: %u, GPIO: %d): %s",
            std::to_underlying(ch),
            tmr.num(),
            gpio.num(),
            esp_err_to_name(err)
        );
        return fail(err);
        ;
    }
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    state.configured = true;
#endif

    auto gen = ++state.gen;
    state.active = true;
    state.keep_alive = cfg.sleep_mode == sleep_mode::keep_alive;
    state.output_invert = cfg.output_invert;
    state.idle_level = idfxx::gpio::level::low;
    state.gpio = gpio;
    state.ledc_timer = ledc_timer;
    return configure_result{gen, duty};
}

// requires channel_state for channel and config_mutex to be locked
result<output>
output::_make(idfxx::gpio gpio, const class timer& tmr, enum channel ch, const output_config& cfg) {
    auto r = _configure_channel(ch, gpio, tmr, cfg);
    if (!r) {
        return error(r.error());
    }
    auto out = output{tmr, ch, r->gen, r->duty_ticks};
    ESP_LOGD(
        TAG,
        "LEDC output created (GPIO: %d, Timer: %u, Channel: %d, Duty: %.1f%%)",
        gpio.num(),
        tmr.num(),
        std::to_underlying(ch),
        static_cast<double>(cfg.duty * 100.0f)
    );
    return out;
}

output::output(class timer tmr, enum channel ch, uint32_t gen, uint32_t duty_ticks) noexcept
    : _timer(tmr)
    , _channel(ch)
    , _gen(gen)
    , _duty_ticks(duty_ticks) {}

bool is_active(enum channel ch, enum speed_mode mode) {
    if (!is_valid(ch)) {
        return false;
    }
    auto& state = channels[to_ledc(mode)][std::to_underlying(ch)];
    std::scoped_lock lock(state.mutex);
    return state.active;
}

std::optional<timer> get_timer(enum channel ch, enum speed_mode mode) {
    if (!is_valid(ch)) {
        return std::nullopt;
    }
    auto& state = channels[to_ledc(mode)][std::to_underlying(ch)];
    std::scoped_lock lock(state.mutex);
    if (!state.active) {
        return std::nullopt;
    }
    return timer{std::to_underlying(state.ledc_timer), mode};
}

result<void> try_stop(enum channel ch, enum speed_mode mode, idfxx::gpio::level idle_level) {
    if (!is_valid(ch)) {
        ESP_LOGD(TAG, "Argument 'ch' has an invalid value");
        return error(errc::invalid_arg);
    }
    auto& state = channels[to_ledc(mode)][std::to_underlying(ch)];
    std::scoped_lock lock(state.mutex);
    return _deconfigure_channel(to_ledc(mode), to_ledc(ch), idle_level);
}

output::output(output&& other) noexcept
    : _timer(other._timer)
    , _channel(other._channel)
    , _gen(std::exchange(other._gen, std::nullopt))
    , _duty_ticks(other._duty_ticks)
    , _faded(other._faded)
    , _fade_cb(std::move(other._fade_cb)) {}

output& output::operator=(output&& other) noexcept {
    if (this != &other) {
        _delete();
        _timer = other._timer;
        _channel = other._channel;
        _gen = std::exchange(other._gen, std::nullopt);
        _duty_ticks = other._duty_ticks;
        _faded = other._faded;
        _fade_cb = std::move(other._fade_cb);
    }
    return *this;
}

output::~output() {
    _delete();
}

void output::_delete() noexcept {
    if (_gen) {
        auto& state = channels[to_ledc(_timer.speed_mode())][std::to_underlying(_channel)];
        std::scoped_lock lock(state.mutex);
        if (state.active && _gen == state.gen) {
            _deconfigure_channel(to_ledc(_timer.speed_mode()), to_ledc(_channel), state.idle_level);
        }
        _gen = std::nullopt;
    }
    _fade_cb.reset();
}

bool output::is_active() const noexcept {
    if (!_gen) {
        return false;
    }
    auto& state = channels[to_ledc(_timer.speed_mode())][std::to_underlying(_channel)];
    std::scoped_lock lock(state.mutex);
    return state.active && _gen == state.gen;
}

uint32_t output::max_ticks() const noexcept {
    return _timer.max_ticks();
}

float output::duty() const {
    if (!is_active()) {
        return 0.0f;
    }
    auto max = max_ticks();
    if (max == 0) {
        return 0.0f;
    }
    return static_cast<float>(duty_ticks()) / static_cast<float>(max);
}

uint32_t output::duty_ticks() const {
    if (!is_active()) {
        return 0;
    }
    return _duty_ticks;
}

result<void> output::try_set_duty(float duty) {
    if (std::isnan(duty)) {
        ESP_LOGD(TAG, "Argument 'duty' is NaN");
        return error(errc::invalid_arg);
    }
    return try_set_duty_ticks(
        static_cast<uint32_t>(std::clamp(duty, 0.0f, 1.0f) * static_cast<float>(max_ticks()))
    );
}

// Locks the channel of an output. The lock is not held if the output no longer drives the channel.
static std::unique_lock<std::mutex>
lock_channel(const timer& tmr, enum channel ch, std::optional<uint32_t> gen) {
    auto& state = channels[to_ledc(tmr.speed_mode())][std::to_underlying(ch)];
    std::unique_lock lock(state.mutex);
    if (!state.active || gen != state.gen) {
        lock.unlock();
    }
    return lock;
}

// Calls `set`, which gives the driver a new duty, and then applies the duty. A fade in progress is
// stopped first, because the driver waits for its end.
template<typename Set>
static result<void>
change_duty(const timer& tmr, enum channel ch, std::optional<uint32_t> gen, Set&& set) {
    const auto ledc_mode = to_ledc(tmr.speed_mode());
    const auto ledc_ch = to_ledc(ch);
    auto& state = channels[ledc_mode][std::to_underlying(ch)];
    auto lock = lock_channel(tmr, ch, gen);
    if (!lock) {
        return error(errc::invalid_state);
    }
    stop_fade(ledc_mode, ledc_ch, state);
#if !SOC_LEDC_SUPPORT_FADE_STOP
    // The driver can wait for a fade. The channel is not locked during that time.
    lock.unlock();
#endif
    if (auto err = set(ledc_mode, ledc_ch); err != ESP_OK) {
        return error(err);
    }
    if (auto err = ledc_update_duty(ledc_mode, ledc_ch); err != ESP_OK) {
        return error(err);
    }
#if !SOC_LEDC_SUPPORT_FADE_STOP
    lock = lock_channel(tmr, ch, gen);
    if (!lock) {
        return error(errc::invalid_state);
    }
#endif
    // The output runs again if it was stopped.
    state.idle_level = idfxx::gpio::level::low;
    return {};
}

// Calls `start`, which starts a fade, and records the fade so that a teardown of the channel can
// end it.
template<typename Start>
static result<void> start_fade(
    const timer& tmr,
    enum channel ch,
    std::optional<uint32_t> gen,
    enum fade_mode mode,
    Start&& start
) {
    const auto ledc_mode = to_ledc(tmr.speed_mode());
    const auto ledc_ch = to_ledc(ch);
    auto& state = channels[ledc_mode][std::to_underlying(ch)];
    bool was_fading;
    if (auto lock = lock_channel(tmr, ch, gen)) {
        was_fading = std::exchange(state.fading, true);
    } else {
        return error(errc::invalid_state);
    }

    // The channel is not locked here, because the driver can wait for a fade.
    const auto err =
        start(ledc_mode, ledc_ch, static_cast<ledc_fade_mode_t>(std::to_underlying(mode)));

    std::scoped_lock lock(state.mutex);
    if (!state.active || gen != state.gen) {
        // The output lost the channel while the fade started. The teardown did not see the fade.
        if (err == ESP_OK && mode == fade_mode::no_wait) {
            state.fading = true;
            stop_fade(ledc_mode, ledc_ch, state);
        }
        return error(errc::invalid_state);
    }
    if (err != ESP_OK) {
        // If the driver rejects a new fade, an earlier one can still be in progress.
        state.fading = was_fading;
        return error(err);
    }
    state.fading = mode != fade_mode::wait_done;
    state.idle_level = idfxx::gpio::level::low;
    return {};
}

result<void> output::try_set_duty_ticks(uint32_t duty) {
    if (!is_active()) {
        return error(errc::invalid_state);
    }
    // The driver writes a duty that is out of range to the hardware without reporting it.
    if (duty > max_ticks()) {
        return error(errc::invalid_arg);
    }
    auto r = change_duty(_timer, _channel, _gen, [&](auto ledc_mode, auto ledc_ch) {
        return ledc_set_duty(ledc_mode, ledc_ch, driver_duty(_timer, duty));
    });
    if (r) {
        _duty_ticks = duty;
        _faded = false;
    }
    return r;
}

// timer::tick_period() is rounded down to whole nanoseconds, which is an error of several percent
// for a short tick. The pulse width conversions use the timer frequency instead.
constexpr int64_t ns_per_second = 1'000'000'000;

// Returns the duty that is closest to `width`, in range [0, max_ticks()].
static result<uint32_t> pulse_width_ticks(const timer& tmr, std::chrono::nanoseconds width) {
    const int64_t freq = tmr.frequency().count();
    if (freq <= 0) {
        return error(errc::invalid_state);
    }
    const int64_t max_ticks = tmr.max_ticks();
    // The width is limited first, so that the multiplication cannot overflow.
    const int64_t ns = std::clamp<int64_t>(width.count(), 0, ns_per_second / freq + 1);
    const int64_t ticks = (ns * freq * max_ticks + ns_per_second / 2) / ns_per_second;
    return static_cast<uint32_t>(std::min(ticks, max_ticks));
}

std::chrono::nanoseconds output::pulse_width() const {
    const int64_t ticks_per_second = _timer.frequency().count() * _timer.max_ticks();
    if (ticks_per_second <= 0) {
        return std::chrono::nanoseconds{0};
    }
    return std::chrono::nanoseconds{
        static_cast<int64_t>(duty_ticks()) * ns_per_second / ticks_per_second
    };
}

result<void> output::_try_set_pulse_width(std::chrono::nanoseconds width) {
    return pulse_width_ticks(_timer, width).and_then([this](uint32_t ticks) {
        return try_set_duty_ticks(ticks);
    });
}

result<void> output::try_set_duty_ticks(uint32_t duty, uint32_t hpoint) {
    if (!is_active()) {
        return error(errc::invalid_state);
    }
    if (duty > max_ticks() || hpoint >= max_ticks()) {
        return error(errc::invalid_arg);
    }
    auto r = change_duty(_timer, _channel, _gen, [&](auto ledc_mode, auto ledc_ch) {
        return ledc_set_duty_with_hpoint(ledc_mode, ledc_ch, driver_duty(_timer, duty), hpoint);
    });
    if (r) {
        _duty_ticks = duty;
        _faded = false;
    }
    return r;
}

result<void> output::try_stop(idfxx::gpio::level idle_level) {
    const auto ledc_mode = to_ledc(_timer.speed_mode());
    const auto ledc_ch = to_ledc(_channel);
    auto lock = lock_channel(_timer, _channel, _gen);
    if (!lock) {
        return error(errc::invalid_state);
    }
    auto& state = channels[ledc_mode][std::to_underlying(_channel)];
    // The next step of a fade would start the output again.
    stop_fade(ledc_mode, ledc_ch, state);
#if SOC_LEDC_SUPPORT_FADE_STOP
    if (_faded) {
        _duty_ticks = ledc_get_duty(ledc_mode, ledc_ch);
        _faded = false;
    }
#endif
    auto r = wrap(ledc_stop(ledc_mode, ledc_ch, static_cast<uint32_t>(idle_level)));
    if (r) {
        state.idle_level = idle_level;
    }
    return r;
}

enum channel output::release() noexcept {
    if (_gen) {
        // This object frees the callback, so the channel must not keep it.
        auto& state = channels[to_ledc(_timer.speed_mode())][std::to_underlying(_channel)];
        std::scoped_lock lock(state.mutex);
        if (_gen == state.gen) {
            state.fade_cb.set(nullptr);
        }
    }
    _gen.reset();
    return _channel;
}

// Returns the fade time in milliseconds that the driver gets. The driver takes the time as an int
// and multiplies it by the timer frequency in 32 bits. The time is limited so that both fit. The
// time is at least zero.
static uint32_t fade_time_ms(const timer& t, std::chrono::milliseconds time) {
    int64_t max_ms = std::numeric_limits<int>::max();
    if (const int64_t freq = t.frequency().count(); freq > 0) {
        max_ms = std::min<int64_t>(max_ms, std::numeric_limits<uint32_t>::max() / freq);
    }
    return static_cast<uint32_t>(std::clamp<int64_t>(time.count(), 0, max_ms));
}

result<void> output::_try_fade_to_pulse_width(
    std::chrono::nanoseconds target_width,
    std::chrono::milliseconds duration,
    enum fade_mode mode
) {
    return pulse_width_ticks(_timer, target_width).and_then([&](uint32_t ticks) {
        return _try_fade_to_duty(ticks, duration, mode);
    });
}

result<void> output::_try_fade_to_duty(
    uint32_t target_duty,
    std::chrono::milliseconds duration,
    enum fade_mode mode
) {
    if (!is_active()) {
        return error(errc::invalid_state);
    }
    if (target_duty > max_ticks()) {
        return error(errc::invalid_arg);
    }
    auto r = start_fade(_timer, _channel, _gen, mode, [&](auto ledc_mode, auto ledc_ch, auto wait) {
        return ledc_set_fade_time_and_start(
            ledc_mode,
            ledc_ch,
            driver_duty(_timer, target_duty),
            fade_time_ms(_timer, duration),
            wait
        );
    });
    if (r) {
        _duty_ticks = target_duty;
        _faded = true;
    }
    return r;
}

result<void> output::try_fade_with_step(
    uint32_t target_duty,
    uint32_t scale,
    uint32_t cycle_num,
    enum fade_mode mode
) {
    if (!is_active()) {
        return error(errc::invalid_state);
    }
    if (target_duty > max_ticks()) {
        return error(errc::invalid_arg);
    }
    auto r = start_fade(_timer, _channel, _gen, mode, [&](auto ledc_mode, auto ledc_ch, auto wait) {
        return ledc_set_fade_step_and_start(
            ledc_mode, ledc_ch, driver_duty(_timer, target_duty), scale, cycle_num, wait
        );
    });
    if (r) {
        _duty_ticks = target_duty;
        _faded = true;
    }
    return r;
}

#if SOC_LEDC_GAMMA_CURVE_FADE_SUPPORTED
result<void> output::try_multi_fade(
    uint32_t start_duty,
    std::span<const fade_param> steps,
    enum fade_mode mode
) {
    if (!is_active()) {
        return error(errc::invalid_state);
    }
    if (steps.empty() || steps.size() > SOC_LEDC_GAMMA_CURVE_FADE_RANGE_MAX) {
        return error(errc::invalid_arg);
    }

    // The hardware fields are narrower than those of fade_param.
    constexpr uint32_t field_max = (1u << SOC_LEDC_FADE_PARAMS_BIT_WIDTH) - 1;
    for (const auto& step : steps) {
        if (step.cycle_num > field_max || step.scale > field_max || step.step_num > field_max) {
            ESP_LOGD(TAG, "A fade step has a value that is out of range");
            return error(errc::invalid_arg);
        }
    }

    std::array<ledc_fade_param_config_t, SOC_LEDC_GAMMA_CURVE_FADE_RANGE_MAX> params{};
    for (size_t i = 0; i < steps.size(); ++i) {
        params[i] = {
            .dir = steps[i].increasing ? 1u : 0u,
            .cycle_num = steps[i].cycle_num,
            .scale = steps[i].scale,
            .step_num = steps[i].step_num,
        };
    }

    // The hardware counts the duty modulo max_ticks() + 1.
    const int64_t modulus = static_cast<int64_t>(max_ticks()) + 1;
    const uint32_t first_duty = driver_duty(_timer, start_duty);
    int64_t target = first_duty;
    for (size_t i = 0; i < steps.size(); ++i) {
        const int64_t delta = static_cast<int64_t>(params[i].step_num) * params[i].scale;
        target += params[i].dir != 0 ? delta : -delta;
        target = (target % modulus + modulus) % modulus;
        // At the widest resolution, the hardware cannot output a duty of max_ticks().
        if (target != driver_duty(_timer, static_cast<uint32_t>(target))) {
            ESP_LOGD(TAG, "A fade step reaches a duty that is out of range");
            return error(errc::invalid_arg);
        }
    }

    auto r = start_fade(_timer, _channel, _gen, mode, [&](auto ledc_mode, auto ledc_ch, auto wait) {
        return ledc_set_multi_fade_and_start(
            ledc_mode, ledc_ch, first_duty, params.data(), steps.size(), wait
        );
    });
    if (r) {
        _duty_ticks = static_cast<uint32_t>(target);
        _faded = true;
    }
    return r;
}

result<fade_param> output::try_read_fade_param(uint32_t range) const {
    if (!is_active()) {
        return error(errc::invalid_state);
    }
    uint32_t dir, cycle, scale, step;
    auto err = ledc_read_fade_param(
        to_ledc(_timer.speed_mode()), to_ledc(_channel), range, &dir, &cycle, &scale, &step
    );
    if (err != ESP_OK) {
        return error(err);
    }
    return fade_param{
        .increasing = dir != 0,
        .cycle_num = cycle,
        .scale = scale,
        .step_num = step,
    };
}

result<std::vector<fade_param>> output::_try_fill_multi_fade_params(
    uint32_t start_duty,
    uint32_t end_duty,
    uint32_t linear_phases,
    std::chrono::milliseconds max_fade_time,
    uint32_t (*gamma_correction)(uint32_t)
) {
    if (!is_active()) {
        return error(errc::invalid_state);
    }

    // If the last step does not reach the end duty exactly, the driver adds one more. It counts
    // that step, but writes it one element too far, which can be one element past the size that it
    // gets. The array has room for this. The element that the driver skips stays zero.
    // ESP-IDF v5.5.7 fixes this (espressif/esp-idf#19386), and so will the releases after v6.0.3
    // and v6.1.1. When every supported version has the fix, remove the extra element and the move
    // below.
    std::array<ledc_fade_param_config_t, SOC_LEDC_GAMMA_CURVE_FADE_RANGE_MAX + 1> params{};
    uint32_t hw_fade_range_num = 0;
    auto err = ledc_fill_multi_fade_param_list(
        to_ledc(_timer.speed_mode()),
        to_ledc(_channel),
        start_duty,
        end_duty,
        linear_phases,
        fade_time_ms(_timer, max_fade_time),
        gamma_correction,
        SOC_LEDC_GAMMA_CURVE_FADE_RANGE_MAX,
        params.data(),
        &hw_fade_range_num
    );
    if (err != ESP_OK) {
        return error(err);
    }

    if (hw_fade_range_num > 0 && params[hw_fade_range_num - 1].step_num == 0) {
        params[hw_fade_range_num - 1] = params[hw_fade_range_num];
    }

    std::vector<fade_param> result;
    result.reserve(hw_fade_range_num);
    for (uint32_t i = 0; i < hw_fade_range_num; ++i) {
        result.push_back({
            .increasing = params[i].dir != 0,
            .cycle_num = params[i].cycle_num,
            .scale = params[i].scale,
            .step_num = params[i].step_num,
        });
    }
    return result;
}
#endif // SOC_LEDC_GAMMA_CURVE_FADE_SUPPORTED

namespace {

bool IRAM_ATTR fade_cb_trampoline(const ledc_cb_param_t*, void* user_arg) {
    auto* slot = static_cast<fade_cb_slot*>(user_arg);
    // The driver sets the callback before its argument, so the first call can have no argument.
    if (slot == nullptr) {
        return false;
    }
    ++slot->running;
    const fade_callback* cb = slot->callback;
    const bool woken = cb != nullptr && (*cb)();
    --slot->running;
    return woken;
}

} // namespace

result<void>
output::try_register_fade_end_callback(std::move_only_function<bool() const> callback) {
    if (!_gen) {
        return error(errc::invalid_state);
    }
    if (!callback) {
        auto lock = lock_channel(_timer, _channel, _gen);
        if (!lock) {
            return error(errc::invalid_state);
        }
        channels[to_ledc(_timer.speed_mode())][std::to_underlying(_channel)].fade_cb.set(nullptr);
        _fade_cb.reset();
        return {};
    }
    auto new_cb = std::make_unique<fade_callback>(std::move(callback));
    auto& state = channels[to_ledc(_timer.speed_mode())][std::to_underlying(_channel)];
    std::scoped_lock lock(state.mutex);
    if (!state.active || _gen != state.gen) {
        return error(errc::invalid_state);
    }
    ledc_cbs_t cbs{.fade_cb = fade_cb_trampoline};
    if (auto err =
            ledc_cb_register(to_ledc(_timer.speed_mode()), to_ledc(_channel), &cbs, &state.fade_cb);
        err != ESP_OK) {
        return error(err);
    }
    state.fade_cb.set(new_cb.get());
    _fade_cb = std::move(new_cb);
    return {};
}

#if SOC_LEDC_SUPPORT_FADE_STOP
result<void> output::try_fade_stop() {
    const auto ledc_mode = to_ledc(_timer.speed_mode());
    const auto ledc_ch = to_ledc(_channel);
    auto lock = lock_channel(_timer, _channel, _gen);
    if (!lock) {
        return error(errc::invalid_state);
    }
    auto r = wrap(ledc_fade_stop(ledc_mode, ledc_ch));
    // The fade can stop before its target. A duty that was set without a fade is not read back,
    // because the hardware only reports it from the next PWM cycle.
    if (r && _faded) {
        _duty_ticks = ledc_get_duty(ledc_mode, ledc_ch);
        _faded = false;
    }
    return r;
}
#endif

result<void>
output::try_install_fade_service(idfxx::intr_levels levels, idfxx::flags<intr_flag> flags) {
    std::scoped_lock config_lock(config_mutex);
    // ESP-IDF v6.0 and earlier do not check this, and crash.
    if (!driver_initialized) {
        ESP_LOGD(TAG, "No timer was configured before the fade service");
        return error(errc::invalid_state);
    }
    int raw = to_underlying(levels) | to_underlying(flags);
    return wrap(ledc_fade_func_install(raw));
}

void output::uninstall_fade_service() {
    ledc_fade_func_uninstall();
    // The driver no longer waits for the fades.
    for (auto& mode_channels : channels) {
        for (auto& state : mode_channels) {
            std::scoped_lock lock(state.mutex);
            state.fading = false;
        }
    }
}

} // namespace idfxx::pwm

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/memory>
#include <idfxx/pwm>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <driver/ledc.h>
#include <esp_attr.h>
#include <esp_clk_tree.h>
#include <esp_idf_version.h>
#include <esp_log.h>
#include <esp_private/esp_ipc.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#if SOC_LEDC_GAMMA_CURVE_FADE_SUPPORTED
#include <soc/ledc_struct.h>
#endif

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

// Locked while a fade-end callback of an output runs. An output keeps its mutex, so that it can
// also wait for a callback that replaced or unregistered itself. It is recursive, because a
// callback can use, release or destroy its own output. A task that locks it cannot hold another
// mutex of this file, because the callback can use any output.
class idfxx::pwm::detail::callback_mutex {
public:
    callback_mutex() = default;
    ~callback_mutex() { vSemaphoreDelete(_mutex); }
    callback_mutex(const callback_mutex&) = delete;
    callback_mutex& operator=(const callback_mutex&) = delete;

    void lock() { xSemaphoreTakeRecursive(_mutex, portMAX_DELAY); }
    void unlock() { xSemaphoreGiveRecursive(_mutex); }

private:
    StaticSemaphore_t _storage;
    SemaphoreHandle_t _mutex = xSemaphoreCreateRecursiveMutexStatic(&_storage);
};

// A fade-end callback. The channel, the output and the task that calls it share it.
class idfxx::pwm::detail::fade_callback {
public:
    fade_callback(std::shared_ptr<callback_mutex> mutex, std::move_only_function<void()> function)
        : _mutex(std::move(mutex))
        , _function(std::move(function)) {}

    void call() {
        std::scoped_lock lock(*_mutex);
        if (!_disabled) {
            _calling = true;
            _function();
            _calling = false;
        }
        if (_disabled) {
            _function = nullptr; // the output can wait for the end of this call
        }
    }

    // Prevents further calls. Does not wait for a call that is in progress.
    void disable() { _disabled = true; }

    // Prevents further calls, and returns the function so that the caller can destroy it. The
    // result is empty if the function itself is the caller. It is then destroyed after it returns.
    // Requires the callback_mutex to be locked.
    std::move_only_function<void()> take() {
        disable();
        return _calling ? nullptr : std::move(_function);
    }

private:
    const std::shared_ptr<callback_mutex> _mutex;
    std::atomic<bool> _disabled = false;
    bool _calling = false;                     // protected by _mutex
    std::move_only_function<void()> _function; // protected by _mutex
};

namespace {

using detail::callback_mutex;
using detail::fade_callback;

const char* TAG = "idfxx::pwm";

// Per-timer state protected by a mutex.
// Tracks configuration for auto-allocation matching.
struct timer_state {
    std::mutex mutex;
    uint8_t resolution_bits = 0; // 0 = unconfigured
    int64_t frequency_hz = 0;    // The requested frequency. The divider can round the actual one.
    // The source that the timer runs from. It is never auto_select once the timer is configured.
    enum clk_source clk_source = clk_source::auto_select;
    std::atomic<bool> paused = false; // only changed with config_mutex locked
};
timer_state timers[LEDC_SPEED_MODE_MAX][SOC_LEDC_TIMER_NUM];

// Serializes timer configuration, because the low-speed timers share a clock. It also prevents a
// timer from being deconfigured while an output starts on it, and serializes output starts. When a
// function locks more than one mutex, the order is config_mutex,
// channel_state::mutex, timer_state::mutex. Only a function that holds config_mutex can lock the
// mutexes of two channels.
std::mutex config_mutex;

// Wakes the task that calls the fade-end callbacks. Null until the first callback is registered.
SemaphoreHandle_t callback_sem = nullptr;

// A task that waits for the end of a fade. It is in internal RAM, because the fade interrupt can
// run while the flash cache is disabled.
struct fade_waiter {
    StaticSemaphore_t storage;
    SemaphoreHandle_t sem = xSemaphoreCreateBinaryStatic(&storage);
    fade_waiter* next = nullptr;
    bool stopped = false;     // true if the fade was stopped before its end
    bool until_pause = false; // true if the wait also ends when the timer of the fade pauses

    fade_waiter() = default;
    ~fade_waiter() { vSemaphoreDelete(sem); }
    fade_waiter(const fade_waiter&) = delete;
    fade_waiter& operator=(const fade_waiter&) = delete;

    // Returns true if the fade reached its end, or false if it was stopped.
    bool wait() {
        xSemaphoreTake(sem, portMAX_DELAY);
        return !stopped;
    }

    static void* operator new(size_t size) {
        return idfxx::dram_allocator<std::byte>{}.allocate(size);
    }
    static void operator delete(void* p, size_t size) {
        idfxx::dram_allocator<std::byte>{}.deallocate(static_cast<std::byte*>(p), size);
    }
};

// Tracks the fade of a channel. A fade starts and stops with the mutex of the channel locked. The
// fade interrupt ends it at any time, so `mux` protects the fields.
struct fade_tracker {
    portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    bool running = false;
    bool muted = false; // true if the callback is not called for the fade in progress
    fade_waiter* waiters = nullptr;
    bool has_callback = false;
    uint32_t ended = 0; // the fades that ended and that the callback was not called for yet

    void begin() {
        portENTER_CRITICAL(&mux);
        running = true;
        muted = false;
        portEXIT_CRITICAL(&mux);
    }

    bool is_running() {
        portENTER_CRITICAL(&mux);
        const bool result = running;
        portEXIT_CRITICAL(&mux);
        return result;
    }

    // Adds a task that waits for the end of the fade. Returns false if no fade is in progress.
    bool add(fade_waiter& waiter) {
        portENTER_CRITICAL(&mux);
        const bool result = running;
        if (result) {
            waiter.next = waiters;
            waiters = &waiter;
        }
        portEXIT_CRITICAL(&mux);
        return result;
    }

    // Sets if the channel has a callback. A new callback is not called for the fades that ended
    // before.
    void set_has_callback(bool value) {
        portENTER_CRITICAL(&mux);
        has_callback = value;
        ended = 0;
        portEXIT_CRITICAL(&mux);
    }

    // Returns how many times the callback must be called.
    uint32_t take_ended() {
        portENTER_CRITICAL(&mux);
        const uint32_t result = std::exchange(ended, 0);
        portEXIT_CRITICAL(&mux);
        return result;
    }

    // Ends the fade before the interrupt does. Returns false if no fade was in progress. Otherwise
    // the interrupt ignores the fade from now on, and the caller must call release() with `list`.
    bool cancel(fade_waiter*& list) {
        portENTER_CRITICAL(&mux);
        const bool result = running;
        running = false;
        list = waiters;
        waiters = nullptr;
        portEXIT_CRITICAL(&mux);
        return result;
    }

    // Prevents the call of the callback for the fade in progress.
    void mute() {
        portENTER_CRITICAL(&mux);
        muted = true;
        portEXIT_CRITICAL(&mux);
    }

    // Wakes the tasks that do not wait while the timer is paused.
    void timer_paused() {
        fade_waiter* list = nullptr;
        portENTER_CRITICAL(&mux);
        for (fade_waiter** link = &waiters; *link != nullptr;) {
            fade_waiter* waiter = *link;
            if (waiter->until_pause) {
                *link = waiter->next;
                waiter->next = list;
                list = waiter;
            } else {
                link = &waiter->next;
            }
        }
        portEXIT_CRITICAL(&mux);
        release(list);
    }

    // Wakes the tasks that waited for a canceled fade.
    static void release(fade_waiter* list) {
        while (list != nullptr) {
            fade_waiter* next = list->next; // the task can free the waiter once it is awake
            list->stopped = true;
            xSemaphoreGive(list->sem);
            list = next;
        }
    }
};

// Called by the driver when a fade ends. The driver can also call it for a fade that was stopped.
// It can run while the flash cache is disabled, so it only wakes the task that calls the callback.
bool IRAM_ATTR on_fade_end(const ledc_cb_param_t*, void* user_arg) {
    auto* fade = static_cast<fade_tracker*>(user_arg);
    portENTER_CRITICAL_ISR(&fade->mux);
    const bool running = fade->running;
    fade_waiter* list = fade->waiters;
    const bool notify = running && fade->has_callback && !fade->muted;
    if (notify) {
        ++fade->ended;
    }
    fade->running = false;
    fade->waiters = nullptr;
    portEXIT_CRITICAL_ISR(&fade->mux);
    if (!running) {
        return false;
    }

    BaseType_t woken = pdFALSE;
    if (notify) {
        xSemaphoreGiveFromISR(callback_sem, &woken);
    }
    while (list != nullptr) {
        fade_waiter* next = list->next; // the task can free the waiter once it is awake
        xSemaphoreGiveFromISR(list->sem, &woken);
        list = next;
    }
    return woken == pdTRUE;
}

#if SOC_LEDC_SUPPORT_FADE_STOP
#if !CONFIG_FREERTOS_UNICORE
void ipc_barrier_call(void* sem) {
    xSemaphoreGive(static_cast<SemaphoreHandle_t>(sem));
}
#endif

// Waits until a fade interrupt that is running on another core has returned. While a task runs on a
// core, no interrupt handler runs there.
void isr_barrier() {
#if !CONFIG_FREERTOS_UNICORE
    StaticSemaphore_t storage;
    SemaphoreHandle_t sem = xSemaphoreCreateBinaryStatic(&storage);
    const auto self = static_cast<uint32_t>(xPortGetCoreID());
    for (uint32_t core = 0; core < CONFIG_FREERTOS_NUMBER_OF_CORES; ++core) {
        if (core == self) {
            continue;
        }
        // This call runs at the highest priority. esp_ipc_call_blocking() runs at the priority of
        // this task, so a busy task on the other core could delay it without a limit. The call
        // fails while another one is in progress.
        while (esp_ipc_call_nonblocking(core, &ipc_barrier_call, sem) != ESP_OK) {
            vTaskDelay(1);
        }
        xSemaphoreTake(sem, portMAX_DELAY);
    }
    vSemaphoreDelete(sem);
#endif
}
#endif // SOC_LEDC_SUPPORT_FADE_STOP

// Per-channel state protected by a mutex.
// Tracks ownership (generation counter) and active status.
struct channel_state {
    std::mutex mutex;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    bool configured = false; // true once ledc_channel_config has been called
#endif
    uint32_t gen = 0;
    bool active = false;
    bool output_invert = false;
    bool keep_alive = false; // the output needs its clock in light sleep
    uint32_t duty_ticks = 0; // the duty that was set last, or the target of the last fade
    idfxx::gpio::level idle_level = idfxx::gpio::level::low; // the level after the next teardown
    fade_tracker fade;
    std::shared_ptr<fade_callback> callback; // called when a fade ends
#if SOC_LEDC_GAMMA_CURVE_FADE_SUPPORTED
    uint32_t duty_changes = 0; // counts the changes that the driver was given
#endif
    idfxx::gpio gpio;
    ledc_timer_t ledc_timer = LEDC_TIMER_0;
};
channel_state channels[LEDC_SPEED_MODE_MAX][SOC_LEDC_CHANNEL_NUM];

// The task that calls the fade-end callbacks.
void call_fade_callbacks(void*) {
    while (true) {
        xSemaphoreTake(callback_sem, portMAX_DELAY);
        for (auto& mode_channels : channels) {
            for (auto& state : mode_channels) {
                std::shared_ptr<fade_callback> callback;
                uint32_t ended;
                {
                    std::scoped_lock lock(state.mutex);
                    ended = state.fade.take_ended();
                    callback = state.callback;
                }
                // The callback can use the output, so no mutex is locked here.
                for (; ended > 0; --ended) {
                    callback->call();
                }
            }
        }
    }
}

// Starts the task that calls the fade-end callbacks, if it does not run yet. It then runs forever.
void start_callback_task() {
    [[maybe_unused]] static const bool started = [] {
        static StaticSemaphore_t storage;
        callback_sem = xSemaphoreCreateBinaryStatic(&storage);
        if (xTaskCreate(
                call_fade_callbacks,
                "pwm_fade",
                CONFIG_IDFXX_PWM_CALLBACK_TASK_STACK_SIZE,
                nullptr,
                CONFIG_IDFXX_PWM_CALLBACK_TASK_PRIORITY,
                nullptr
            ) != pdPASS) {
            idfxx::raise_no_mem();
        }
        return true;
    }();
}

// Records that the driver was given a new duty or a fade. Requires the channel_state to be locked.
void mark_duty_changed([[maybe_unused]] channel_state& state) {
#if SOC_LEDC_GAMMA_CURVE_FADE_SUPPORTED
    ++state.duty_changes;
#endif
}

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

// Replaces the fade-end callback of a channel. No call of the previous one starts afterward, but
// one can be in progress. The output that registered it also shares it, so it is not destroyed
// here. Requires the channel_state to be locked.
void set_fade_callback(channel_state& state, std::shared_ptr<fade_callback> callback) {
    if (state.callback) {
        state.callback->disable();
    }
    state.fade.set_has_callback(callback != nullptr);
    state.callback = std::move(callback);
}

// Stops the fade that is in progress. The ESP32 cannot stop a fade, so this does nothing there.
// Requires the channel_state to be locked.
void stop_fade(ledc_mode_t mode, ledc_channel_t ch, channel_state& state) {
#if SOC_LEDC_SUPPORT_FADE_STOP
    fade_waiter* waiters = nullptr;
    if (!state.fade.cancel(waiters)) {
        return;
    }
    ledc_fade_stop(mode, ch);
    mark_duty_changed(state);
    // An interrupt that still runs for this fade must not be taken for the end of the next one.
    isr_barrier();
    state.duty_ticks = ledc_get_duty(mode, ch);
    fade_tracker::release(waiters);
#endif
}

} // namespace

namespace idfxx::pwm {

static result<void>
_deconfigure_channel(ledc_mode_t ledc_mode, ledc_channel_t ledc_ch, idfxx::gpio::level idle_level);

#if !SOC_LEDC_SUPPORT_FADE_STOP
// Takes a channel from its output, and waits until no fade is in progress on it. The locks are not
// held during the wait. Returns true if it waited, because other state can then have changed. The
// fade can then still be in progress if its timer was paused, so the caller must call this again.
// Fails if the timer of the fade is paused, because the fade then does not advance.
// `config_lock` holds config_mutex, and `ch_lock` holds the mutex of the channel.
static result<bool> _end_fade(
    std::unique_lock<std::mutex>& config_lock,
    std::unique_lock<std::mutex>& ch_lock,
    ledc_mode_t ledc_mode,
    ledc_channel_t ledc_ch
) {
    auto& state = channels[ledc_mode][ledc_ch];
    if (state.fade.is_running() && timers[ledc_mode][state.ledc_timer].paused) {
        ESP_LOGD(TAG, "The timer of the fade on channel %d is paused", ledc_ch);
        return error(errc::invalid_state);
    }
    auto waiter = std::make_unique<fade_waiter>();
    waiter->until_pause = true;
    if (!state.fade.add(*waiter)) {
        return false;
    }
    // Without its output, no other fade can start on the channel.
    _deconfigure_channel(ledc_mode, ledc_ch, state.idle_level);

    ch_lock.unlock();
    config_lock.unlock();
    waiter->wait();
    config_lock.lock();
    ch_lock.lock();
    return true;
}
#endif

// Removes the configuration of a timer. `config_lock` holds config_mutex.
static result<void>
_deconfigure_timer(std::unique_lock<std::mutex>& config_lock, const timer& tmr) {
    if (!tmr.is_configured()) {
        return {};
    }
    const auto ledc_mode = to_ledc(tmr.speed_mode());
    const auto ledc_timer = static_cast<ledc_timer_t>(tmr.num());
    if (has_active_output(ledc_mode, tmr.num())) {
        ESP_LOGD(TAG, "Timer %u has an active output", tmr.num());
        return error(errc::invalid_state);
    }
#if !SOC_LEDC_SUPPORT_FADE_STOP
    // A fade that was in progress when its output was stopped still runs. It must end before the
    // timer stops.
    for (int c = 0; c < SOC_LEDC_CHANNEL_NUM; ++c) {
        auto& ch_state = channels[ledc_mode][c];
        std::unique_lock ch_lock(ch_state.mutex);
        if (ch_state.ledc_timer != ledc_timer || !ch_state.fade.is_running()) {
            continue;
        }
        // The fade does not advance while the timer is paused. No output uses the timer, so it can
        // run again.
        if (auto& paused = timers[ledc_mode][ledc_timer].paused; paused) {
            if (auto err = ledc_timer_resume(ledc_mode, ledc_timer); err != ESP_OK) {
                return error(err);
            }
            paused = false;
        }
        auto waited = _end_fade(config_lock, ch_lock, ledc_mode, static_cast<ledc_channel_t>(c));
        if (!waited) {
            return error(waited.error());
        }
        if (*waited) {
            // Other tasks could use the timer during the wait, so check again.
            ch_lock.unlock();
            return _deconfigure_timer(config_lock, tmr);
        }
    }
#endif

    if (auto err = remove_timer(ledc_mode, ledc_timer); err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to deconfigure LEDC timer %u: %s", tmr.num(), esp_err_to_name(err));
        return error(err);
    }

    {
        auto& state = timers[ledc_mode][tmr.num()];
        std::scoped_lock tmr_lock(state.mutex);
        state.resolution_bits = 0;
        state.paused = false;
    }

    // The driver then lets the shared clock stop in light sleep, even if an output with
    // sleep_mode::keep_alive on another timer needs it. Make the driver keep the clock running
    // again.
    if (ledc_mode == LEDC_LOW_SPEED_MODE) {
        for (int c = 0; c < SOC_LEDC_CHANNEL_NUM; ++c) {
            auto& ch_state = channels[ledc_mode][c];
            std::scoped_lock ch_lock(ch_state.mutex);
            if (!ch_state.active || !ch_state.keep_alive) {
                continue;
            }
            auto& other = timers[ledc_mode][ch_state.ledc_timer];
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
            ledc_bind_channel_timer(ledc_mode, ledc_ch, ledc_timer);
            ledc_bind_channel_timer(ledc_mode, ledc_ch, ch_state.ledc_timer);
            break;
#else
            // The driver does this when the frequency of the timer is set. Set the frequency that
            // the timer already has.
            const auto freq_hz = static_cast<uint32_t>(other.frequency_hz);
            if (auto err = ledc_set_freq(ledc_mode, ch_state.ledc_timer, freq_hz); err != ESP_OK) {
                ESP_LOGW(TAG, "An output can stop in light sleep: %s", esp_err_to_name(err));
            }
#endif
        }
    }
    return {};
}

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
    // A timer that is not configured has no active output. The caller can then hold the mutex of a
    // channel.
    const uint8_t old_bits = tmr.resolution_bits();
    if (old_bits != 0 && old_bits != cfg.resolution_bits && has_active_output(ledc_mode, num)) {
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
    std::unique_lock config_lock(config_mutex);
    return _deconfigure_timer(config_lock, *this);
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
#if !SOC_LEDC_SUPPORT_FADE_STOP
    // The driver waits for the last change of the duty, which a paused timer does not apply. The
    // timer must not pause while another task changes the duty of a channel.
    std::array<std::unique_lock<std::mutex>, SOC_LEDC_CHANNEL_NUM> ch_locks;
    for (size_t c = 0; c < ch_locks.size(); ++c) {
        ch_locks[c] = std::unique_lock(channels[ledc_mode][c].mutex);
    }
#endif
    auto r = wrap(ledc_timer_pause(ledc_mode, static_cast<ledc_timer_t>(_num)));
    if (r) {
        timers[ledc_mode][_num].paused = true;
#if !SOC_LEDC_SUPPORT_FADE_STOP
        // The tasks that wait for a fade to change the duty would wait until the timer resumes.
        for (auto& state : channels[ledc_mode]) {
            if (state.ledc_timer == static_cast<ledc_timer_t>(_num)) {
                state.fade.timer_paused();
            }
        }
#endif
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

// Checks the arguments of an output start.
static result<void> _check_output(idfxx::gpio gpio, const timer& tmr, const output_config& cfg) {
    if (!tmr.is_configured()) {
        ESP_LOGD(TAG, "Timer %u is not configured", tmr.num());
        return error(errc::invalid_state);
    }
    if (!gpio.is_output_capable()) {
        ESP_LOGD(TAG, "Argument 'gpio' has an invalid value");
        return error(errc::invalid_arg);
    }
    if (std::isnan(cfg.duty)) {
        ESP_LOGD(TAG, "Field 'duty' is NaN");
        return error(errc::invalid_arg);
    }
    // The driver drops a high point that is out of range without reporting it.
    if (cfg.hpoint >= tmr.max_ticks()) {
        ESP_LOGD(TAG, "Field 'hpoint' is out of range");
        return error(errc::invalid_arg);
    }
#if !SOC_LEDC_SUPPORT_FADE_STOP
    // The driver waits for the last change of the duty, which a paused timer does not apply.
    if (timers[to_ledc(tmr.speed_mode())][tmr.num()].paused) {
        ESP_LOGD(TAG, "Timer %u is paused", tmr.num());
        return error(errc::invalid_state);
    }
#endif
    return {};
}

result<output> try_start(idfxx::gpio gpio, const timer& tmr, enum channel ch) {
    return try_start(gpio, tmr, ch, output_config{});
}

result<output>
try_start(idfxx::gpio gpio, const timer& tmr, enum channel ch, const output_config& cfg) {
    if (!is_valid(ch)) {
        ESP_LOGD(TAG, "Argument 'ch' has an invalid value");
        return error(errc::invalid_arg);
    }
    if (auto r = _check_output(gpio, tmr, cfg); !r) {
        return error(r.error());
    }
    // The timer must not be deconfigured before the channel is marked active.
    std::unique_lock config_lock(config_mutex);
    std::unique_lock ch_lock(channels[to_ledc(tmr.speed_mode())][std::to_underlying(ch)].mutex);
#if !SOC_LEDC_SUPPORT_FADE_STOP
    while (true) {
        auto waited = _end_fade(config_lock, ch_lock, to_ledc(tmr.speed_mode()), to_ledc(ch));
        if (!waited) {
            return error(waited.error());
        }
        if (!*waited) {
            break;
        }
    }
#endif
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
    std::unique_lock config_lock(config_mutex);

    // Step 1: Find a channel. If all are in use, the output that already uses the GPIO is replaced.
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
        } else if (state.fade.is_running()) {
            // The fade cannot be stopped, so an output can only start on the channel when it ends.
            // It does not end while its timer is paused.
            if (!timers[ledc_mode][state.ledc_timer].paused) {
                fading_channel = c;
            }
        } else {
            free_channel = c;
        }
    }
    const int c = free_channel >= 0 ? free_channel
        : gpio_channel >= 0         ? gpio_channel
                                    : fading_channel;
    if (c < 0) {
        ESP_LOGD(TAG, "Auto-allocate: no free channel available");
        return error(errc::not_found);
    }
    // The channel stays locked, so that an output that still uses it cannot start a fade.
    std::unique_lock ch_lock(channels[ledc_mode][c].mutex);
#if !SOC_LEDC_SUPPORT_FADE_STOP
    auto waited = _end_fade(config_lock, ch_lock, ledc_mode, static_cast<ledc_channel_t>(c));
    if (!waited) {
        return error(waited.error());
    }
    if (*waited) {
        // Other tasks could use the timers and channels during the wait, so search again.
        ch_lock.unlock();
        config_lock.unlock();
        return try_start(gpio, cfg, out_cfg);
    }
#endif

    // Step 2: Find a matching or free timer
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
    auto out = output::_make(gpio, tmr, static_cast<enum channel>(c), out_cfg);
    ch_lock.unlock();

    // A timer that has no output must not stay allocated and limit the clock source of the others.
    if (!out && matched_timer < 0) {
        _deconfigure_timer(config_lock, tmr);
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

    set_fade_callback(state, nullptr);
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

// Requires channel_state for channel and config_mutex to be locked. On a target that cannot stop a
// fade, no fade can be in progress on the channel. Returns the generation of the new output.
static result<uint32_t>
_configure_channel(enum channel ch, idfxx::gpio gpio, const timer& tmr, const output_config& cfg) {
    if (auto r = _check_output(gpio, tmr, cfg); !r) {
        return error(r.error());
    }

    auto ledc_mode = to_ledc(tmr.speed_mode());
    auto& state = channels[ledc_mode][std::to_underlying(ch)];
    auto ledc_timer = static_cast<ledc_timer_t>(tmr.num());
    auto ledc_ch = to_ledc(ch);
    auto duty = static_cast<uint32_t>(
        std::clamp(cfg.duty, 0.0f, 1.0f) * static_cast<float>(tmr.max_ticks())
    );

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
    set_fade_callback(state, nullptr);
    stop_fade(ledc_mode, ledc_ch, state);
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

#if !SOC_LEDC_SUPPORT_FADE_STOP
    // The driver waits for the last change of the duty. The previous timer of the channel does not
    // apply it if that timer is paused or not configured, so the new timer must apply it.
    if (auto err = ledc_bind_channel_timer(ledc_mode, ledc_ch, ledc_timer); err != ESP_OK) {
        return fail(err);
    }
#endif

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
    }
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    state.configured = true;
#endif

    auto gen = ++state.gen;
    state.active = true;
    state.output_invert = cfg.output_invert;
    state.keep_alive = cfg.sleep_mode == sleep_mode::keep_alive;
    state.idle_level = idfxx::gpio::level::low;
    state.duty_ticks = duty;
    state.gpio = gpio;
    state.ledc_timer = ledc_timer;
    mark_duty_changed(state);
    return gen;
}

// requires channel_state for channel and config_mutex to be locked
result<output>
output::_make(idfxx::gpio gpio, const class timer& tmr, enum channel ch, const output_config& cfg) {
    auto gen = _configure_channel(ch, gpio, tmr, cfg);
    if (!gen) {
        return error(gen.error());
    }
    auto out = output{tmr, ch, *gen};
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

output::output(class timer tmr, enum channel ch, uint32_t gen) noexcept
    : _timer(tmr)
    , _channel(ch)
    , _gen(gen) {}

static channel_state& channel_of(const timer& tmr, enum channel ch) {
    return channels[to_ledc(tmr.speed_mode())][std::to_underlying(ch)];
}

// Locks the channel of an output. The lock is not held if the output no longer drives the channel.
static std::unique_lock<std::mutex>
lock_channel(const timer& tmr, enum channel ch, const std::optional<uint32_t>& gen) {
    auto& state = channel_of(tmr, ch);
    std::unique_lock lock(state.mutex);
    if (!state.active || gen != state.gen) {
        lock.unlock();
    }
    return lock;
}

// Locks the channel of an output for a change of the duty. A fade in progress is stopped. The
// driver waits for a fade, so none can be in progress while the channel is locked for the driver
// call. The ESP32 cannot stop a fade, so this waits for its end there, with the channel not locked.
static result<std::unique_lock<std::mutex>>
lock_for_duty(const timer& tmr, enum channel ch, const std::optional<uint32_t>& gen) {
#if SOC_LEDC_SUPPORT_FADE_STOP
    auto lock = lock_channel(tmr, ch, gen);
    if (!lock) {
        return error(errc::invalid_state);
    }
    stop_fade(to_ledc(tmr.speed_mode()), to_ledc(ch), channel_of(tmr, ch));
    return lock;
#else
    while (true) {
        auto lock = lock_channel(tmr, ch, gen);
        if (!lock) {
            return error(errc::invalid_state);
        }
        // A paused timer does not advance a fade, and does not apply a duty. The driver waits for
        // both.
        if (timers[to_ledc(tmr.speed_mode())][tmr.num()].paused) {
            ESP_LOGD(TAG, "Timer %u is paused", tmr.num());
            return error(errc::invalid_state);
        }
        auto waiter = std::make_unique<fade_waiter>();
        waiter->until_pause = true;
        if (!channel_of(tmr, ch).fade.add(*waiter)) {
            return lock;
        }
        lock.unlock();
        waiter->wait();
    }
#endif
}

#if SOC_LEDC_GAMMA_CURVE_FADE_SUPPORTED
// Waits until the timer has ended `count` periods. Returns false if the timer is paused or removed.
// No lock is held during the wait.
static bool wait_for_periods(const timer& tmr, int count) {
    // The hardware sets this flag at the end of each period. It does not depend on a clock, so it
    // is also right after a change of the frequency and after light sleep. If another task waits
    // for the same timer, it can clear the flag first. The wait is then longer, but never shorter.
    const uint32_t flag = 1u << tmr.num();
    const auto& paused = timers[to_ledc(tmr.speed_mode())][tmr.num()].paused;
    constexpr uint32_t poll_us = 20;
    uint32_t spin_us = 1000; // a short wait does not take a whole tick
    for (; count > 0; --count) {
        LEDC.int_clr.val = flag;
        while ((LEDC.int_raw.val & flag) == 0) {
            if (paused || !tmr.is_configured()) {
                return false;
            }
            if (spin_us > 0) {
                esp_rom_delay_us(poll_us);
                spin_us -= poll_us;
            } else {
                vTaskDelay(1);
            }
        }
    }
    return true;
}

// Locks the channel of an output for a multi-fade, and stops a fade in progress. The driver aborts
// if the end of an earlier change of the duty raises the interrupt during a multi-fade. This waits
// until every earlier change has ended, with the channel not locked.
static result<std::unique_lock<std::mutex>>
lock_for_multi_fade(const timer& tmr, enum channel ch, const std::optional<uint32_t>& gen) {
    const auto ledc_mode = to_ledc(tmr.speed_mode());
    std::optional<uint32_t> waited_for;
    while (true) {
        auto lock = lock_channel(tmr, ch, gen);
        if (!lock) {
            return error(errc::invalid_state);
        }
        if (timers[ledc_mode][tmr.num()].paused) {
            ESP_LOGD(TAG, "Timer %u is paused", tmr.num());
            return error(errc::invalid_state);
        }
        auto& state = channel_of(tmr, ch);
        stop_fade(ledc_mode, to_ledc(ch), state);
        if (waited_for == state.duty_changes) {
            return lock;
        }
        waited_for = state.duty_changes;
        lock.unlock();
        // A change starts at the end of a period, and takes one more period. The third period is a
        // margin.
        if (!wait_for_periods(tmr, 3)) {
            ESP_LOGD(TAG, "Timer %u was stopped", tmr.num());
            return error(errc::invalid_state);
        }
    }
}
#endif

// Calls `set`, which gives the driver a new duty, and then applies the duty.
template<typename Set>
static result<void> change_duty(
    const timer& tmr,
    enum channel ch,
    const std::optional<uint32_t>& gen,
    uint32_t duty,
    Set&& set
) {
    auto lock = lock_for_duty(tmr, ch, gen);
    if (!lock) {
        return error(lock.error());
    }
    const auto ledc_mode = to_ledc(tmr.speed_mode());
    if (auto err = set(ledc_mode, to_ledc(ch)); err != ESP_OK) {
        return error(err);
    }
    if (auto err = ledc_update_duty(ledc_mode, to_ledc(ch)); err != ESP_OK) {
        return error(err);
    }
    auto& state = channel_of(tmr, ch);
    mark_duty_changed(state);
    state.duty_ticks = duty;
    state.idle_level = idfxx::gpio::level::low; // the output runs again if it was stopped
    return {};
}

// Locks the channel with `lock_for_start`, and calls `start`, which starts a fade to `target_duty`
// and returns without waiting. Then waits for the end of the fade if `mode` is wait_done.
template<typename Lock, typename Start>
static result<void> start_fade(
    const timer& tmr,
    enum channel ch,
    const std::optional<uint32_t>& gen,
    uint32_t target_duty,
    enum fade_mode mode,
    Lock&& lock_for_start,
    Start&& start
) {
    std::unique_ptr<fade_waiter> waiter;
    if (mode == fade_mode::wait_done) {
        waiter = std::make_unique<fade_waiter>();
    }
    {
        auto lock = lock_for_start(tmr, ch, gen);
        if (!lock) {
            return error(lock.error());
        }
        const auto ledc_mode = to_ledc(tmr.speed_mode());
        auto& state = channel_of(tmr, ch);
        ledc_cbs_t cbs{.fade_cb = on_fade_end};
        if (auto err = ledc_cb_register(ledc_mode, to_ledc(ch), &cbs, &state.fade); err != ESP_OK) {
            return error(err);
        }
        // The interrupt can end the fade before the driver call returns.
        state.fade.begin();
        if (waiter) {
            state.fade.add(*waiter);
        }
        if (auto err = start(ledc_mode, to_ledc(ch)); err != ESP_OK) {
            fade_waiter* waiters = nullptr;
            state.fade.cancel(waiters);
            fade_tracker::release(waiters);
            return error(err);
        }
        mark_duty_changed(state);
        state.duty_ticks = target_duty;
        state.idle_level = idfxx::gpio::level::low; // the output runs again if it was stopped
    }
    if (waiter && !waiter->wait()) {
        return error(std::make_error_code(std::errc::operation_canceled));
    }
    return {};
}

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
    , _callback_mutex(std::move(other._callback_mutex))
    , _fade_cb(std::move(other._fade_cb)) {}

output& output::operator=(output&& other) noexcept {
    if (this != &other) {
        _delete();
        _timer = other._timer;
        _channel = other._channel;
        _gen = std::exchange(other._gen, std::nullopt);
        _callback_mutex = std::move(other._callback_mutex);
        _fade_cb = std::move(other._fade_cb);
    }
    return *this;
}

output::~output() {
    _delete();
}

// Waits until no callback of an output runs, and destroys the function of `callback`. Does not wait
// if a callback of the output is the caller. No mutex of this file can be locked.
static void finish_callback(callback_mutex* mutex, fade_callback* callback) {
    if (mutex == nullptr) {
        return;
    }
    std::move_only_function<void()> function; // destroyed after the mutex is unlocked
    std::scoped_lock lock(*mutex);
    if (callback != nullptr) {
        function = callback->take();
    }
}

// A callback that is in progress can use this object at the same time. The mutex of the channel
// protects the members until the callback has returned.
void output::_delete() noexcept {
    // A moved-from output has no channel and no callback. It can be destroyed with the mutex of the
    // channel locked.
    if (!_gen && !_callback_mutex) {
        return;
    }
    std::shared_ptr<callback_mutex> mutex;
    std::shared_ptr<fade_callback> callback;
    {
        auto& state = channel_of(_timer, _channel);
        std::scoped_lock lock(state.mutex);
        if (state.active && _gen == state.gen) {
            _deconfigure_channel(to_ledc(_timer.speed_mode()), to_ledc(_channel), state.idle_level);
        }
        mutex = _callback_mutex;
        callback = std::exchange(_fade_cb, nullptr);
    }
    finish_callback(mutex.get(), callback.get());
    _gen = std::nullopt;
}

bool output::is_active() const noexcept {
    auto& state = channel_of(_timer, _channel);
    std::scoped_lock lock(state.mutex);
    return state.active && _gen == state.gen;
}

uint32_t output::max_ticks() const noexcept {
    return _timer.max_ticks();
}

float output::duty() const {
    return static_cast<float>(duty_ticks()) / static_cast<float>(max_ticks());
}

uint32_t output::duty_ticks() const {
    auto lock = lock_channel(_timer, _channel, _gen);
    return lock ? channel_of(_timer, _channel).duty_ticks : 0;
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

result<void> output::try_set_duty_ticks(uint32_t duty) {
    if (!is_active()) {
        return error(errc::invalid_state);
    }
    // The driver writes a duty that is out of range to the hardware without reporting it.
    if (duty > max_ticks()) {
        return error(errc::invalid_arg);
    }
    return change_duty(_timer, _channel, _gen, duty, [&](auto ledc_mode, auto ledc_ch) {
        return ledc_set_duty(ledc_mode, ledc_ch, driver_duty(_timer, duty));
    });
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
    return change_duty(_timer, _channel, _gen, duty, [&](auto ledc_mode, auto ledc_ch) {
        return ledc_set_duty_with_hpoint(ledc_mode, ledc_ch, driver_duty(_timer, duty), hpoint);
    });
}

result<void> output::try_stop(idfxx::gpio::level idle_level) {
    const auto ledc_mode = to_ledc(_timer.speed_mode());
    const auto ledc_ch = to_ledc(_channel);
    auto lock = lock_channel(_timer, _channel, _gen);
    if (!lock) {
        return error(errc::invalid_state);
    }
    auto& state = channel_of(_timer, _channel);
    stop_fade(ledc_mode, ledc_ch, state);
    // On the ESP32, the fade runs until its end, but the callback must not be called for it.
    state.fade.mute();
    if (auto err = ledc_stop(ledc_mode, ledc_ch, static_cast<uint32_t>(idle_level));
        err != ESP_OK) {
        return error(err);
    }
    state.idle_level = idle_level;
    return {};
}

enum channel output::release() noexcept {
    auto& state = channel_of(_timer, _channel);
    std::shared_ptr<callback_mutex> mutex;
    std::shared_ptr<fade_callback> callback;
    {
        std::scoped_lock lock(state.mutex);
        if (state.active && _gen == state.gen) {
            set_fade_callback(state, nullptr);
            // This object no longer owns the channel. A callback that is in progress cannot
            // register another callback with it.
            ++state.gen;
        }
        mutex = _callback_mutex;
        callback = std::exchange(_fade_cb, nullptr);
    }
    finish_callback(mutex.get(), callback.get());
    std::scoped_lock lock(state.mutex);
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
    return start_fade(
        _timer,
        _channel,
        _gen,
        target_duty,
        mode,
        lock_for_duty,
        [&](auto ledc_mode, auto ledc_ch) {
            return ledc_set_fade_time_and_start(
                ledc_mode,
                ledc_ch,
                driver_duty(_timer, target_duty),
                fade_time_ms(_timer, duration),
                LEDC_FADE_NO_WAIT
            );
        }
    );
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
    // The hardware fields have 10 bits.
    constexpr uint32_t field_max = 1023;
    if (scale == 0 || scale > field_max || cycle_num == 0 || cycle_num > field_max) {
        return error(errc::invalid_arg);
    }
    if (target_duty > max_ticks()) {
        return error(errc::invalid_arg);
    }
    return start_fade(
        _timer,
        _channel,
        _gen,
        target_duty,
        mode,
        lock_for_duty,
        [&](auto ledc_mode, auto ledc_ch) {
            return ledc_set_fade_step_and_start(
                ledc_mode,
                ledc_ch,
                driver_duty(_timer, target_duty),
                scale,
                cycle_num,
                LEDC_FADE_NO_WAIT
            );
        }
    );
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

    // A fade that leaves the range of the duty would jump between 0% and 100%.
    const int64_t max_duty = driver_duty(_timer, max_ticks());
    int64_t target = start_duty;
    for (size_t i = 0; i < steps.size() && target <= max_duty; ++i) {
        const int64_t delta = static_cast<int64_t>(params[i].step_num) * params[i].scale;
        target += params[i].dir != 0 ? delta : -delta;
        if (target < 0) {
            break;
        }
    }
    if (target < 0 || target > max_duty) {
        ESP_LOGD(TAG, "The fade reaches a duty that is out of range");
        return error(errc::invalid_arg);
    }

    return start_fade(
        _timer,
        _channel,
        _gen,
        static_cast<uint32_t>(target),
        mode,
        lock_for_multi_fade,
        [&](auto ledc_mode, auto ledc_ch) {
            return ledc_set_multi_fade_and_start(
                ledc_mode, ledc_ch, start_duty, params.data(), steps.size(), LEDC_FADE_NO_WAIT
            );
        }
    );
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
    if (start_duty > max_ticks() || end_duty > max_ticks()) {
        return error(errc::invalid_arg);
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
        driver_duty(_timer, start_duty),
        driver_duty(_timer, end_duty),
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

result<void> output::try_register_fade_end_callback(std::move_only_function<void()> callback) {
    std::shared_ptr<callback_mutex> mutex;
    std::shared_ptr<fade_callback> previous;
    {
        auto lock = lock_channel(_timer, _channel, _gen);
        if (!lock) {
            return error(errc::invalid_state);
        }
        auto& state = channel_of(_timer, _channel);
        std::shared_ptr<fade_callback> next;
        if (callback) {
            // This reports a fade service that is not installed.
            ledc_cbs_t cbs{.fade_cb = on_fade_end};
            if (auto err = ledc_cb_register(
                    to_ledc(_timer.speed_mode()), to_ledc(_channel), &cbs, &state.fade
                );
                err != ESP_OK) {
                return error(err);
            }
            start_callback_task();
            if (!_callback_mutex) {
                _callback_mutex = std::make_shared<callback_mutex>();
            }
            next = std::make_shared<fade_callback>(_callback_mutex, std::move(callback));
        }
        set_fade_callback(state, next);
        previous = std::exchange(_fade_cb, std::move(next));
        mutex = _callback_mutex;
    }
    finish_callback(mutex.get(), previous.get());
    return {};
}

#if SOC_LEDC_SUPPORT_FADE_STOP
result<void> output::try_fade_stop() {
    auto lock = lock_channel(_timer, _channel, _gen);
    if (!lock) {
        return error(errc::invalid_state);
    }
    stop_fade(to_ledc(_timer.speed_mode()), to_ledc(_channel), channel_of(_timer, _channel));
    return {};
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
    std::unique_lock config_lock(config_mutex);
    // No fade can start until the service is uninstalled.
    std::vector<std::unique_lock<std::mutex>> locks;
    for (int m = 0; m < LEDC_SPEED_MODE_MAX; ++m) {
        for (int c = 0; c < SOC_LEDC_CHANNEL_NUM; ++c) {
            auto& state = channels[m][c];
            locks.emplace_back(state.mutex);
#if SOC_LEDC_SUPPORT_FADE_STOP
            stop_fade(static_cast<ledc_mode_t>(m), static_cast<ledc_channel_t>(c), state);
#else
            // Only the service can continue the fade to its end, so wait for the end.
            auto waiter = std::make_unique<fade_waiter>();
            if (state.fade.add(*waiter)) {
                locks.clear();
                config_lock.unlock();
                waiter->wait();
                return uninstall_fade_service();
            }
#endif
        }
    }
    ledc_fade_func_uninstall();
}

} // namespace idfxx::pwm

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/timer>

#include <algorithm>
#include <cstring>
#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#if CONFIG_ESP_TIMER_IN_IRAM
#define TIMER_ISR_ATTR IRAM_ATTR
#else
#define TIMER_ISR_ATTR
#endif

namespace {

const char* TAG = "idfxx::timer";

// ESP-IDF does not copy the name of a timer. It keeps the pointer if CONFIG_ESP_TIMER_PROFILING is
// enabled. The name is allocated separately, so that its address stays the same when the
// idfxx::timer is moved.
std::unique_ptr<const std::string> allocate_name(std::string_view name) {
    return name.empty() ? nullptr : std::make_unique<const std::string>(name);
}

const char* name_or_null(const std::unique_ptr<const std::string>& name) {
    return name ? name->c_str() : nullptr;
}

// Frees the name of a timer that was passed to esp_timer_delete(). ESP-IDF frees the timer later,
// on the esp_timer task. If CONFIG_ESP_TIMER_PROFILING is enabled, esp_timer_dump() can read the
// name until then.
void release_name(std::unique_ptr<const std::string> name) noexcept {
#if CONFIG_ESP_TIMER_PROFILING
    if (name == nullptr) {
        return;
    }
    // The esp_timer task handles its events in the order of their times. Free the name from a timer
    // that expires now, because the deletion was due earlier.
    struct release {
        std::unique_ptr<const std::string> name;
        esp_timer_handle_t handle = nullptr;
    };
    std::unique_ptr<release> ctx{new (std::nothrow) release{}};
    esp_timer_create_args_t args{
        .callback =
            [](void* arg) {
                std::unique_ptr<release> ctx{static_cast<release*>(arg)};
                esp_timer_delete(ctx->handle);
            },
        .arg = ctx.get(),
        .dispatch_method = ESP_TIMER_TASK,
        .name = nullptr,
        .skip_unhandled_events = false,
    };
    if (ctx != nullptr && esp_timer_create(&args, &ctx->handle) == ESP_OK) {
        ctx->name = std::move(name);
        esp_timer_start_once(ctx.release()->handle, 0);
        return;
    }
    // Out of memory. Leak the name, because ESP-IDF can still read it.
    std::ignore = name.release();
#endif
}

} // namespace

namespace idfxx {

// State shared between a timer and its trampoline. Once the timer has a handle, only the trampoline
// deletes the context. ESP-IDF can already have dispatched the trampoline when the timer is
// destroyed, and that call still uses the context.
struct timer::context {
    std::move_only_function<void()> callback;
    StaticSemaphore_t mutex_storage;
    // Guards callback and retired. The trampoline holds it while the callback runs.
    SemaphoreHandle_t mutex = xSemaphoreCreateMutexStatic(&mutex_storage);
    esp_timer_handle_t handle = nullptr;
    std::unique_ptr<const std::string> name; // set when retired, ESP-IDF can still use it
    bool retired = false; // the timer is destroyed, and the trampoline must clean up

    ~context() { vSemaphoreDelete(mutex); }
};

void timer::trampoline(void* arg) {
    auto* ctx = static_cast<context*>(arg);
    xSemaphoreTake(ctx->mutex, portMAX_DELAY);
    if (ctx->callback) {
        // An exception is logged and the timer keeps running
        invoke_guarded(TAG, "Timer callback", [&] { ctx->callback(); });
    }
    bool retired = ctx->retired;
    xSemaphoreGive(ctx->mutex);

    if (retired) {
        // The esp_timer task runs one trampoline at a time, so no other call is using the context.
        // This call can be earlier than the one that _stop_and_delete() armed the timer for. Stop
        // the timer, so that there is no later call.
        esp_timer_stop(ctx->handle);
        esp_timer_delete(ctx->handle);
        release_name(std::move(ctx->name));
        delete ctx;
    }
}

result<timer> timer::make(const config& cfg, std::move_only_function<void()> callback) {
#ifdef CONFIG_ESP_TIMER_SUPPORTS_ISR_DISPATCH_METHOD
    if (cfg.dispatch == dispatch_method::isr) {
        return error(ESP_ERR_INVALID_ARG);
    }
#endif

    auto name = allocate_name(cfg.name);
    auto ctx = std::make_unique<context>();
    ctx->callback = std::move(callback);

    esp_timer_create_args_t args{
        .callback = &trampoline,
        .arg = ctx.get(),
        .dispatch_method = static_cast<esp_timer_dispatch_t>(cfg.dispatch),
        .name = name_or_null(name),
        .skip_unhandled_events = cfg.skip_unhandled_events,
    };

    esp_timer_handle_t handle;
    auto err = esp_timer_create(&args, &handle);
    if (err != ESP_OK) {
        return error(err);
    }

    ctx->handle = handle;
    return timer(handle, std::move(name), ctx.release());
}

result<timer> timer::make(const config& cfg, void (*callback)(void*), void* arg) {
    auto name = allocate_name(cfg.name);

    esp_timer_create_args_t args{
        .callback = callback,
        .arg = arg,
        .dispatch_method = static_cast<esp_timer_dispatch_t>(cfg.dispatch),
        .name = name_or_null(name),
        .skip_unhandled_events = cfg.skip_unhandled_events,
    };

    esp_timer_handle_t handle;
    auto err = esp_timer_create(&args, &handle);
    if (err != ESP_OK) {
        return error(err);
    }

    return timer(handle, std::move(name), nullptr);
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
timer::timer(const config& cfg, std::move_only_function<void()> callback)
    : timer(unwrap(make(cfg, std::move(callback)))) {}

timer::timer(const config& cfg, void (*callback)(void*), void* arg)
    : timer(unwrap(make(cfg, callback, arg))) {}
#endif

timer::timer(esp_timer_handle_t handle, std::unique_ptr<const std::string> name, context* ctx)
    : _handle(handle)
    , _name(std::move(name))
    , _context(ctx) {}

timer::timer(timer&& other) noexcept
    : _handle(std::exchange(other._handle, nullptr))
    , _name(std::move(other._name))
    , _context(std::exchange(other._context, nullptr)) {}

timer& timer::operator=(timer&& other) noexcept {
    if (this != &other) {
        _stop_and_delete();

        _handle = std::exchange(other._handle, nullptr);
        _name = std::move(other._name);
        _context = std::exchange(other._context, nullptr);
    }
    return *this;
}

timer::~timer() {
    _stop_and_delete();
}

const std::string& timer::name() const noexcept {
    static const std::string unnamed;
    return _name ? *_name : unnamed;
}

void timer::_stop_and_delete() noexcept {
    auto handle = std::exchange(_handle, nullptr);
    auto* ctx = std::exchange(_context, nullptr);

    if (handle == nullptr) {
        return;
    }

    if (ctx == nullptr) {
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
        // ESP_ERR_NOT_FINISHED means that this is the callback of another timer, and that the
        // ISR-dispatched callback of this timer is running on the other core. ESP-IDF still uses
        // the timer when that callback returns, so poll until it has.
        while (_stop_and_wait(handle, portMAX_DELAY) == ESP_ERR_NOT_FINISHED) {
        }
        esp_timer_delete(handle);
#else
        // Deletion fails if the callback started the timer again after it was stopped
        do {
            esp_timer_stop(handle);
        } while (esp_timer_delete(handle) == ESP_ERR_INVALID_STATE);
#endif
        release_name(std::move(_name));
        return;
    }

    esp_timer_stop(handle);

    if (xSemaphoreGetMutexHolder(ctx->mutex) == xTaskGetCurrentTaskHandle()) {
        // The callback is destroying its own timer. The trampoline cleans up when it returns.
        ctx->name = std::move(_name);
        ctx->retired = true;
        return;
    }

    // Wait for a running callback, then arm the timer once more so that the trampoline runs and
    // cleans up. Stop the timer first, because the callback can have started it again. The mutex is
    // held until the timer is armed, because a trampoline that is already dispatched deletes the
    // handle as soon as it sees that the timer is retired.
    //
    // The arming is only needed because ESP-IDF versions before 6.1 cannot wait for a callback.
    // When 6.1 is the minimum version, call _stop_and_wait() and esp_timer_delete() instead, and
    // delete the context here. The mutex then only detects a callback that destroys its own timer,
    // and a simple flag can replace it.
    xSemaphoreTake(ctx->mutex, portMAX_DELAY);
    // The captures are destroyed when this function returns, after the mutex is released. A
    // trampoline that waits for the mutex blocks the callbacks of all other timers.
    auto callback = std::exchange(ctx->callback, nullptr);
    ctx->name = std::move(_name);
    ctx->retired = true;
    esp_timer_stop(handle);
    esp_timer_start_once(handle, 0);
    xSemaphoreGive(ctx->mutex);
}

namespace {

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
// How many times in total start_at_or_now() makes the call.
constexpr int max_clamp_attempts = 3;

// Microseconds since boot of a time point, as taken by the esp_timer absolute-time API.
uint64_t to_alarm_us(timer::clock::time_point time) {
    return static_cast<uint64_t>(time.time_since_epoch().count());
}

// Whether the caller runs on the task that runs task-dispatched callbacks. ESP-IDF does not give
// access to the handle of the task. FreeRTOS shortens the name of a task to
// configMAX_TASK_NAME_LEN - 1 characters.
bool is_esp_timer_task() {
    return std::strncmp(pcTaskGetName(nullptr), "esp_timer", configMAX_TASK_NAME_LEN - 1) == 0;
}

// Calls start() with the alarm time in microseconds since boot, or with the current time if the
// alarm time has passed. ESP-IDF accepts a time that is no more than the minimum timer period in
// the past. It gives ESP_ERR_INVALID_ARG if the time was further in the past when the call checked
// it. In that case, read the current time again and retry.
template<typename Start>
esp_err_t start_at_or_now(timer::clock::time_point time, Start&& start) {
    esp_err_t err = ESP_ERR_INVALID_ARG;
    for (int attempt = 0; attempt < max_clamp_attempts && err == ESP_ERR_INVALID_ARG; ++attempt) {
        err = start(to_alarm_us(std::max(time, timer::clock::now())));
    }
    return err;
}
#endif

} // namespace

result<void> timer::try_start_once(clock::time_point time) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
    // esp_timer_start_once_at() rejects a time in the past with ESP_ERR_INVALID_ARG. Fire at
    // once instead, both when the time has already passed and when it passes before the call
    // checks it.
    if (time > clock::now()) {
        auto err = esp_timer_start_once_at(_handle, to_alarm_us(time));
        if (err != ESP_ERR_INVALID_ARG) {
            return wrap(err);
        }
    }
    return wrap(esp_timer_start_once(_handle, 0));
#else
    auto now = clock::now();
    return try_start_once(std::max(time, now) - now);
#endif
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
esp_err_t timer::_stop_and_wait(esp_timer_handle_t handle, TickType_t ticks) {
    // esp_timer_stop_blocking() stops the timer before it waits. If the callback started the timer
    // again before it returned, the timer is still active, so stop it again. With a time limit, a
    // repeated stop does not wait. The caller repeats the call with the time that remains.
    //
    // On the esp_timer task, a repeated stop is not needed. A timer that is still active there is
    // running the callback that made this call.
    auto err = esp_timer_stop_blocking(handle, ticks);
    while (err == ESP_OK && esp_timer_is_active(handle) && !is_esp_timer_task()) {
        err = esp_timer_stop_blocking(handle, ticks == portMAX_DELAY ? portMAX_DELAY : 0);
    }
    return err;
}

result<void> timer::try_restart(clock::time_point next) {
    // A one-shot timer reports a period of zero, which esp_timer_restart_at() ignores for it
    return _try_restart_at(next, period());
}

result<void> timer::_try_restart_at(clock::time_point next, std::chrono::microseconds period) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    // A relative restart would also replace the period of a periodic timer, so use the current time
    // for a time in the past
    auto err = start_at_or_now(next, [&](uint64_t alarm_us) {
        return esp_timer_restart_at(_handle, static_cast<uint64_t>(period.count()), alarm_us);
    });
    // esp_timer_restart_at() checks the time before it checks whether the timer is running, so
    // ESP_ERR_INVALID_STATE means that the timer must be started instead
    if (err == ESP_ERR_INVALID_STATE) {
        return try_start_once(next);
    }
    return wrap(err);
}

result<void>
timer::_try_start_periodic_at(clock::time_point first, std::chrono::microseconds interval) {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    // There is no relative call that fires a periodic timer at once, so use the current time for a
    // time in the past
    return wrap(start_at_or_now(first, [&](uint64_t alarm_us) {
        return esp_timer_start_periodic_at(
            _handle, static_cast<uint64_t>(interval.count()), alarm_us
        );
    }));
}
#endif

esp_err_t TIMER_ISR_ATTR timer::try_start_once_isr(uint64_t timeout_us) {
    if (_handle == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_timer_start_once(_handle, timeout_us);
}

esp_err_t TIMER_ISR_ATTR timer::try_start_periodic_isr(uint64_t interval_us) {
    if (_handle == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_timer_start_periodic(_handle, interval_us);
}

esp_err_t TIMER_ISR_ATTR timer::try_restart_isr(uint64_t timeout_us) {
    if (_handle == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    auto err = esp_timer_restart(_handle, timeout_us);
    if (err == ESP_ERR_INVALID_STATE) {
        return esp_timer_start_once(_handle, timeout_us);
    }
    return err;
}

esp_err_t TIMER_ISR_ATTR timer::try_stop_isr() {
    if (_handle == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_timer_stop(_handle);
}

} // namespace idfxx

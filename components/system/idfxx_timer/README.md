# idfxx_timer

High-resolution timer management for ESP32.

## Features

- **Timer lifecycle management** with automatic cleanup
- **Type-safe duration handling** with std::chrono
- **One-shot and periodic timers**, started after a delay or at an absolute time
- **Restart at an absolute time**, keeping or replacing a periodic timer's period (ESP-IDF 6.1+)
- **Stop and wait** for a running callback to finish (ESP-IDF 6.1+)
- **Task-dispatched and ISR-dispatched callbacks**
- **Monotonic uptime clock access** compatible with std::chrono

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  cleishm/idfxx_timer:
    version: "^1.1.0"
```

Or add `idfxx_timer` to the `REQUIRES` list in your component's `CMakeLists.txt`.

## Usage

### Exception-based API

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled:

```cpp
#include <idfxx/timer>
#include <idfxx/sched>
#include <idfxx/log>

using namespace std::chrono_literals;

try {
    // Create and start a one-shot timer in one step
    auto timer = idfxx::timer::start_once(
        {.name = "my_timer"}, 1s,
        []() { idfxx::log::info("timer", "Timer fired!"); });

    // Wait for timer to fire
    idfxx::delay(1500ms);

} catch (const std::system_error& e) {
    idfxx::log::error("timer", "Error: {}", e.what());
}
```

### Result-based API

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is *not* enabled:

```cpp
#include <idfxx/timer>
#include <idfxx/sched>
#include <idfxx/log>

using namespace std::chrono_literals;

// Create and start a one-shot timer in one step
auto timer = idfxx::timer::try_start_once(
    {.name = "my_timer"}, 1s,
    []() { idfxx::log::info("timer", "Timer fired!"); });

if (!timer) {
    idfxx::log::error("timer", "Failed to create timer: {}", timer.error().message());
    return;
}

// Wait for timer to fire
idfxx::delay(1500ms);
```

### Periodic Timer

```cpp
#include <idfxx/timer>
#include <idfxx/sched>

using namespace std::chrono_literals;

int count = 0;

// Create and start a periodic timer in one step
auto timer = idfxx::timer::start_periodic(
    {.name = "periodic"}, 100ms,
    [&count]() { count++; });

// Let it run for a while
idfxx::delay(1s);

// Stop the timer
timer.stop();
// count should be ~10
```

### One-Shot Timer at Absolute Time

```cpp
#include <idfxx/timer>

using namespace std::chrono_literals;

// Fire at a specific time point
auto alarm_time = idfxx::timer::clock::now() + 5s;
auto timer = idfxx::timer::start_once(
    {.name = "alarm"}, alarm_time,
    []() { idfxx::log::info("timer", "Alarm!"); });
```

### Periodic Timer at Absolute Time (ESP-IDF 6.1+)

```cpp
#include <idfxx/timer>

using namespace std::chrono_literals;

// First tick at a specific time point, then every 100ms
auto timer = idfxx::timer::start_periodic(
    {.name = "sampler"}, idfxx::timer::clock::now() + 1s, 100ms,
    []() { idfxx::log::info("timer", "Sample!"); });
```

### Stopping and Waiting for the Callback (ESP-IDF 6.1+)

`stop()` disarms the timer but does not wait for a callback that is already running. To be sure that
the callback has finished, for example before releasing state that it uses, use `stop_and_wait()`:

```cpp
// Disarm the timer and wait for a running callback to return
timer.stop_and_wait();

// Or stop waiting after 100ms (throws with idfxx::errc::timeout)
timer.stop_and_wait(100ms);
```

### Separate Creation and Start

For cases where you need to configure the timer before starting it:

```cpp
#include <idfxx/timer>

using namespace std::chrono_literals;

// Create the timer
idfxx::timer timer(
    {.name = "deferred"},
    []() { idfxx::log::info("timer", "Fired!"); });

// Start later
timer.start_once(500ms);
```

### ISR Dispatch Mode

For callbacks that need to run directly in ISR context, use the raw function pointer overload:

```cpp
#include <idfxx/timer>

void IRAM_ATTR my_isr_callback(void* arg) {
    // This runs in ISR context. Keep it short!
    auto* flag = static_cast<bool*>(arg);
    *flag = true;
}

bool flag = false;
idfxx::timer timer(
    {.name = "isr_timer", .dispatch = idfxx::timer::dispatch_method::isr},
    my_isr_callback,
    &flag
);
```

Note that `idfxx::timer::dispatch_method::isr` is only available when
`CONFIG_ESP_TIMER_SUPPORTS_ISR_DISPATCH_METHOD` is enabled.

### ISR-Safe Timer Control

For controlling timers from ISR context (when `CONFIG_ESP_TIMER_IN_IRAM` is enabled), use the `_isr`
methods. These return raw `esp_err_t` and are placed in IRAM:

```cpp
#include <idfxx/timer>

// Pre-compute timeout at compile time for ISR safety
constexpr uint64_t timeout_us = std::chrono::microseconds(100ms).count();

// In ISR context:
timer->try_start_once_isr(timeout_us);
timer->try_restart_isr(timeout_us);
timer->try_stop_isr();
```

These methods are always available, but are only ISR-safe when `CONFIG_ESP_TIMER_IN_IRAM=y`.

### Using the Clock

The timer component provides a monotonic clock compatible with std::chrono:

```cpp
#include <idfxx/timer>

// Get current time
auto now = idfxx::timer::clock::now();

// Calculate remaining time for one-shot timers
auto expiry = timer->expiry_time();
if (expiry != idfxx::timer::clock::time_point::max()) {
    auto remaining = expiry - idfxx::timer::clock::now();
    auto remaining_us = std::chrono::microseconds(remaining).count();
    idfxx::log::info("timer", "Time remaining: {} us", remaining_us);
}

// Get next alarm time across all timers
auto next = idfxx::timer::next_alarm();
```

## API Overview

### Factory+Start Methods

- `timer::start_once(config, duration, callback)` /
  `timer::try_start_once(config, duration, callback)` - Create and start a one-shot timer
- `timer::start_once(config, time_point, callback)` /
  `timer::try_start_once(config, time_point, callback)` - Create and start a one-shot timer at an
  absolute time
- `timer::start_periodic(config, duration, callback)` /
  `timer::try_start_periodic(config, duration, callback)` - Create and start a periodic timer
- `timer::start_periodic(config, time_point, duration, callback)` /
  `timer::try_start_periodic(config, time_point, duration, callback)` - Create and start a periodic
  timer with an absolute first time (ESP-IDF 6.1+)

Each has overloads for std::move_only_function and raw function pointer callbacks.

### Factory Methods

- `timer::make(config, callback)` - Create timer with std::move_only_function callback
- `timer::make(config, fn, arg)` - Create timer with raw function pointer callback

### Constructors (exception-based)

- `timer(config, callback)` - Create timer with std::move_only_function callback
- `timer(config, fn, arg)` - Create timer with raw function pointer callback

### Timer Control

- `start_once(duration)` / `try_start_once(duration)` - Start as one-shot timer
- `start_once(time_point)` / `try_start_once(time_point)` - Start as one-shot timer at an absolute
  time
- `start_periodic(duration)` / `try_start_periodic(duration)` - Start as periodic timer
- `start_periodic(time_point, duration)` / `try_start_periodic(time_point, duration)` - Start as
  periodic timer with an absolute first time (ESP-IDF 6.1+)
- `restart(duration)` / `try_restart(duration)` - Restart with new timeout
- `restart(time_point)` / `try_restart(time_point)` - Restart to fire next at an absolute time,
  keeping a periodic timer's period (ESP-IDF 6.1+)
- `restart(time_point, duration)` / `try_restart(time_point, duration)` - Restart to fire next at an
  absolute time with a new period. One-shot timers ignore the period (ESP-IDF 6.1+)
- `stop()` / `try_stop()` - Stop running timer
- `stop_and_wait()` / `try_stop_and_wait()` - Stop and wait for a running callback to finish
  (ESP-IDF 6.1+)
- `stop_and_wait(duration)` / `try_stop_and_wait(duration)` - Stop and wait, up to a timeout, for a
  running callback to finish (ESP-IDF 6.1+)
- `try_start_once_isr(us)` / `try_start_periodic_isr(us)` / `try_restart_isr(us)` /
  `try_stop_isr()` - ISR-safe methods. They return an `esp_err_t`

### Status

- `is_active()` - Check if timer is running (on ESP-IDF 6.1+ and some 5.5 releases, also while its
  callback is still executing)
- `period()` - Get periodic timer interval (duration), returns 0 for one-shot timers
- `expiry_time()` - Get one-shot expiry time (time_point), returns max() for periodic timers, timers
  that are not running, or on error
- `idf_handle()` - Get underlying esp_timer handle

### Static Methods

- `timer::clock::now()` - Get current time (time_point)
- `timer::next_alarm()` - Get time of next scheduled alarm (time_point)

## Error Handling

Timer operations use error codes from `idfxx::errc`:

- `invalid_state` - Timer already running (start) or not running (stop)
- `invalid_arg` - Invalid configuration, or a negative interval for a periodic timer
- `timeout` - A running callback did not finish within the timeout given to
  `stop_and_wait(duration)`
- `not_finished` - `stop_and_wait()` could not wait for a running callback (called from ISR context)

All `try_*` methods return `idfxx::result<T>`. Exception-based methods (without `try_` prefix) throw
`std::system_error` when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.

## Important Notes

- **ISR dispatch**: Use the raw function pointer overload with `dispatch_method::isr` for ISR-safe
  callbacks. The std::move_only_function overload allocates memory that may not be in IRAM.
- **Exceptions in callbacks**: With exceptions enabled, an exception thrown by a
  `std::move_only_function` callback is logged and otherwise ignored. The timer keeps running and
  later expiries still invoke the callback. Raw function pointer callbacks are called directly and
  must not throw
- **Non-copyable/move-only**: Timer is non-copyable and move-only.
- **Automatic cleanup**: The destructor stops the timer, waits for a running callback to return and
  deletes the timer. For raw function pointer callbacks, it only waits on ESP-IDF 6.1 or later
- **Destroying a timer from its own callback**: This is allowed. The destructor does not wait in
  this case
- **Times in the past**: Starting or restarting at a time point that has already passed, or starting
  a one-shot timer with a negative duration, fires the timer as soon as possible.
- **Restarting a periodic timer**: `restart(duration)` makes the duration both the delay and the new
  period. `restart(time_point)` keeps the current period, and `restart(time_point, duration)` sets
  the new period explicitly.
- **Stopping a timer that is not running**: `stop()` fails with `invalid_state`, while
  `stop_and_wait()` succeeds.
- **Name storage**: Timer names are copied internally and remain valid for the timer's lifetime.

## License

Apache License 2.0 - see [LICENSE](LICENSE) for details.

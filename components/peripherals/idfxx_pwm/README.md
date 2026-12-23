# idfxx_pwm

Type-safe LEDC PWM controller for ESP32.

## Features

- **Lightweight timer identifiers** with predefined constants (timer_0 through timer_3)
- **RAII output management** with automatic PWM stop on destruction
- **Type-safe configuration** with config structs and `quanta::frequency::hertz` frequency type
- **Hardware fade support** with time-based and step-based fading
- **Dual error handling** — exception-based and result-based APIs
- **High-speed mode support** on ESP32 (SOC_LEDC_SUPPORT_HS_MODE)

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  cleishm/idfxx_pwm:
    version: "^4.0.0"
```

Or add `idfxx_pwm` to the `REQUIRES` list in your component's `CMakeLists.txt`.

## Usage

### Exception-based API

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled:

```cpp
#include <idfxx/pwm>

using namespace quanta::frequency_literals;
using namespace std::chrono_literals;

// Configure a timer
auto tmr = idfxx::pwm::timer_0;
tmr.configure({.frequency = 5_kHz, .resolution_bits = 13});

// Start PWM output (RAII: the output stops on destruction)
auto led = idfxx::pwm::start(idfxx::gpio_18, tmr, idfxx::pwm::channel::ch_0);
led.set_duty(0.5f);  // 50% duty

// Fading (install fade service first)
idfxx::pwm::output::install_fade_service();
led.fade_to(0.0f, 1s);  // fade to off over 1 second
```

### Result-based API

Always available, even without exceptions:

```cpp
#include <idfxx/pwm>

using namespace quanta::frequency_literals;

auto tmr = idfxx::pwm::timer_0;
if (auto r = tmr.try_configure(5_kHz, 13); !r) {
    // handle error
}

auto led = idfxx::pwm::try_start(idfxx::gpio_18, tmr, idfxx::pwm::channel::ch_0);
if (!led) {
    // handle error
}

led->try_set_duty(0.5f);
```

## API Overview

### Timer (value type)

| Method | Description |
|--------|-------------|
| `configure(config)` | Set frequency, duty resolution, and clock source |
| `deconfigure()` | Remove the configuration, so that the timer no longer limits the clock source |
| `set_frequency(freq)` | Change the PWM frequency |
| `frequency()` | Read the current frequency from hardware |
| `set_period(duration)` | Set the PWM period (converts to frequency) |
| `period()` | Get the PWM period as a `std::chrono::nanoseconds` |
| `tick_period()` | Get the duration of a single tick |
| `clk_source()` | Get the clock source that the timer runs from |
| `resolution_bits()` | Get the configured resolution (0 if not configured) |
| `max_ticks()` | Get the maximum duty value (1 << resolution) |
| `pause()` / `resume()` / `reset()` | Timer counter control |

### Output (RAII)

| Method | Description |
|--------|-------------|
| `set_duty(ratio)` | Set PWM duty as a ratio 0.0-1.0 (thread-safe) |
| `duty()` | Read current duty as a ratio 0.0-1.0 |
| `set_duty_ticks(ticks)` | Set PWM duty in ticks (0 to max_ticks()) |
| `duty_ticks()` | Read current duty in ticks |
| `set_pulse_width(duration)` | Set PWM duty as a pulse width duration |
| `pulse_width()` | Read current pulse width as `std::chrono::nanoseconds` |
| `max_ticks()` | Maximum duty ticks for the configured resolution |
| `stop(level)` | Stop output and set idle level |
| `release()` | Release ownership without stopping (PWM continues) |
| `fade_to(target, duration)` | Fade to a duty ratio (requires fade service) |
| `fade_to_duty_ticks(target, duration)` | Fade to a duty in ticks (requires fade service) |
| `fade_to_pulse_width(target, duration)` | Fade to a pulse width (requires fade service) |
| `fade_with_step(target, scale, cycles)` | Step-based fade in ticks (requires fade service) |
| `register_fade_end_callback(callback)` | Set a callback that a task calls when a fade ends |
| `install_fade_service()` | Install global fade ISR (static) |

### Free Functions

| Function | Description |
|----------|-------------|
| `start(gpio, timer, channel)` | Start PWM output (returns `output`) |
| `try_start(gpio, timer, channel)` | Start PWM output (returns `result<output>`) |
| `stop(channel)` | Stop a channel directly (e.g. after `release()`) |
| `is_active(channel)` | Check if a channel has an active output |
| `get_timer(channel)` | Get the timer bound to an active channel |

## Error Handling

Timer and output operations return `idfxx::result<T>` or throw `std::system_error`:

- `invalid_arg` — Invalid frequency, duty resolution, GPIO, or duty value
- `invalid_state` — Timer not configured, a timer needs a different clock source than the timers
  that are already configured, the resolution of a timer with an active output changes, or an output
  no longer drives its channel
- `fail` — Requested frequency cannot be achieved, or a fade operation was called before the fade
  service was installed
- `std::errc::operation_canceled` — A fade was stopped while a fade method waited for its end

## Important Notes

- **Configure before use**: Call `timer::configure()` before creating any `output` bound to that
  timer
- **Timer persistence**: Timers are fixed hardware. Their configuration persists even after the
  timer object goes out of scope. Call `deconfigure()` to remove it
- **The resolution is fixed while an output is active**: To change the resolution of a timer,
  destroy all outputs that use it or stop them with the free function `stop(channel)`. Then
  configure the timer, and start the outputs again. The method `output::stop()` leaves the output
  active. The frequency and the clock source can change while outputs are active. The outputs keep
  their duty cycle
- **Low-speed timers share one clock**: On most targets, every timer must use the same clock source.
  On the ESP32 and ESP32-S2, `apb` and `ref_tick` can also be used together. The default,
  `clk_source::auto_select`, selects a source that works with the timers that are already
  configured. If no such source can make the new frequency and resolution, `configure()` fails with
  `invalid_state`. To prevent this, configure the timer with the highest
  `frequency * (1 << resolution_bits)` first, or give every timer the same `clk_source`. For
  example, on the ESP32-C6 a 50 Hz servo timer selects the 40 MHz crystal, and a 5 kHz timer at 13
  bits then fails because it needs `pll_div`.
- **Light sleep**: `sleep_mode::keep_alive` needs a timer that uses `clk_source::rc_fast` or
  `clk_source::xtal`. The other clock sources stop in light sleep. The ESP32 only has `rc_fast`.
- **Automatic allocation keeps its timer**: A timer that `start(gpio, config)` configured stays
  configured after the output is destroyed. Another start with the same configuration uses it again.
  Call `output.timer().deconfigure()` after the output is gone if another timer needs a different
  clock source.
- **A new duty or fade replaces a fade in progress**: `set_duty()` and `fade_to()` stop a fade that
  is in progress. A task that waits for the stopped fade with `fade_mode::wait_done` gets
  `std::errc::operation_canceled`. The ESP32 cannot stop a fade, so `set_duty()` and `fade_to()`
  wait there until the fade ends.
- **Paused timers**: A fade does not advance while its timer is paused. `multi_fade()` fails with
  `invalid_state` while the timer is paused. On the ESP32, `start()`, `set_duty()` and `fade_to()`
  also fail.
- **Output cleanup**: `output` destructor stops PWM, and the GPIO keeps driving an idle level. This
  is the level that `stop()` set, if the output is stopped. Otherwise it is low, or high if the
  output is inverted. Before another device drives the same line, make the GPIO an input with
  `gpio.set_direction(idfxx::gpio::mode::input)`
- **Fade service**: Call `output::install_fade_service()` once before using any fade operations, and
  after a timer was configured
- **Fade-end callbacks**: The callbacks of all outputs run in one task, a short time after the end
  of the fade. They can block, and they can use, release or destroy any output. They must not throw.
  Destroying or releasing an output waits until its callback returns, so do not hold a lock that the
  callback needs. The first registration creates the task. Set its stack size and priority in
  `menuconfig` under "IDFXX PWM"
- **Thread safety**: Several tasks can call `set_duty()`, `stop()` and the fade methods of the same
  output

## License

Apache-2.0. See [LICENSE](LICENSE).

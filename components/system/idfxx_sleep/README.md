# idfxx_sleep

Light and deep sleep with type-safe wake-up source configuration for ESP32.

📚 **[Full API Documentation](https://cleishm.github.io/idfxx/group__idfxx__sleep.html)**

## Features

- **Light sleep** that suspends the CPU and resumes execution in place
- **Deep sleep** that powers down the chip and restarts the application on wake
- **Declarative wake-up sources** passed directly to the sleep call
- **Timer wake-up** with std::chrono durations
- **GPIO wake-up** from light sleep on any digital pin
- **EXT0/EXT1 wake-up** on RTC-capable pins, working in deep sleep, with the internal pulls of the
  pins set toward their idle level or as requested
- **Deep-sleep GPIO wake-up** on level, or on edge where the chip supports it (ESP-IDF 6.1+)
- **Wake-cause reporting** to detect why (and whether) the chip woke from sleep, and which pins
  triggered an EXT1 or deep-sleep GPIO wake

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler
- idfxx_core, idfxx_gpio

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  cleishm/idfxx_sleep:
    version: "^1.1.0"
```

Or add `idfxx_sleep` to the `REQUIRES` list in your component's `CMakeLists.txt`.

## Usage

### Exception-based API

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled:

```cpp
#include <idfxx/sleep>
#include <idfxx/gpio>
#include <idfxx/log>

using namespace std::chrono_literals;

try {
    // Wake on a button (active low) or after 30 seconds, whichever first.
    auto cause = idfxx::sleep::light_sleep(
        idfxx::sleep::timer_wake{30s},
        idfxx::sleep::gpio_wake{idfxx::gpio_0, idfxx::gpio::level::low});

    if (cause == idfxx::sleep::wakeup_source::gpio) {
        idfxx::log::info("sleep", "button pressed");
    }

    // Low-power counterpart to std::this_thread::sleep_for:
    idfxx::sleep::light_sleep_for(5s);
} catch (const std::system_error& e) {
    idfxx::log::error("sleep", "Error: {}", e.what());
}
```

### Result-based API

Always available:

```cpp
#include <idfxx/sleep>
#include <idfxx/log>

using namespace std::chrono_literals;

auto cause = idfxx::sleep::try_light_sleep(idfxx::sleep::timer_wake{30s});
if (!cause) {
    idfxx::log::error("sleep", "Sleep rejected: {}", cause.error().message());
    return;
}
```

### Deep Sleep

Deep sleep powers down the chip. When the chip wakes, the application restarts from the beginning.
Use `wakeup_cause()` to detect the wake after the restart:

```cpp
#include <idfxx/sleep>

using namespace std::chrono_literals;

extern "C" void app_main() {
    if (auto cause = idfxx::sleep::wakeup_cause()) {
        // woke from sleep; *cause identifies the source
    } else {
        // cold boot
    }

    idfxx::sleep::deep_sleep(
        // On the original ESP32 the low trigger is ext1_mode::all_low (see Important Notes).
        idfxx::sleep::ext1_wake{{idfxx::gpio_0}, idfxx::sleep::ext1_mode::any_low},
        idfxx::sleep::timer_wake{60s}); // does not return
}
```

### Persistent wake-up sources

Sources passed to a sleep call are disarmed when it returns. To keep sources armed across many
sleeps, arm them once with `enable_wakeup`:

```cpp
idfxx::sleep::enable_wakeup(idfxx::sleep::gpio_wake{button, idfxx::gpio::level::low});
while (running) {
    auto cause = idfxx::sleep::light_sleep(); // wakes on the armed button
    // ...
}
idfxx::sleep::disable_all_wakeup_sources();
```

See [examples/light_sleep_demo](examples/light_sleep_demo/README.md) and
[examples/deep_sleep_demo](examples/deep_sleep_demo/README.md) for complete programs.

## API Overview

### Wake-up Source Specifications

| Type | Description |
|------|-------------|
| `timer_wake{duration}` | Wake after a fixed sleep duration |
| `gpio_wake{pin, level}` | Wake from light sleep on a digital pin level |
| `ext0_wake{pin, level[, pull]}` | Wake on a single RTC-capable pin (EXT0; deep-sleep capable), with an optional pull |
| `ext1_wake{{pins...}, mode[, pull]}` | Wake on multiple RTC-capable pins (EXT1; deep-sleep capable), with an optional pull |
| `deep_sleep_gpio_wake{{pins...}, mode}` | Deep-sleep pin wake on a level or (ESP-IDF 6.1+, chip-dependent) an edge |

### Entering Sleep

| Method | Description |
|--------|-------------|
| `light_sleep(sources...)` / `try_light_sleep(sources...)` | Arm the sources, sleep, disarm; returns the wake cause |
| `light_sleep_for(duration)` / `try_light_sleep_for(duration)` | Low-power `sleep_for`; returns the wake cause |
| `deep_sleep(sources...)` / `try_deep_sleep(sources...)` | Arm the sources and power down; returns only on failure |
| `deep_sleep()` / `deep_sleep(duration)` | Power down on previously armed sources; does not return |

### Persistent Configuration

| Method | Description |
|--------|-------------|
| `enable_wakeup(source)` / `try_enable_wakeup(source)` | Arm a source persistently across sleeps |
| `disable_wakeup_source(source)` / `try_disable_wakeup_source(source)` | Disarm one source class |
| `disable_all_wakeup_sources()` / `try_disable_all_wakeup_sources()` | Disarm everything |

### Status

| Method | Description |
|--------|-------------|
| `wakeup_cause()` | `std::optional<wakeup_source>`: the most recent wake cause, or `nullopt` if not a sleep wake |
| `ext1_wakeup_status()` | Mask of pins that triggered the last EXT1 wake |
| `deep_sleep_gpio_wakeup_status()` | Mask of pins that triggered the last deep-sleep GPIO wake |
| `to_string(source)` | Name of a `wakeup_source`, e.g. `"timer"` (also usable via `std::format` when `CONFIG_IDFXX_STD_FORMAT` is enabled) |

## Error Handling

Errors are reported as `idfxx::result<T>` (result-based API) or `std::system_error` (exception-based
API):

- `idfxx::errc::invalid_state` — sleep was rejected, e.g. a wake-up source triggered or a short
  timer expired before sleep was entered (`ESP_ERR_SLEEP_REJECT`), or a source being disarmed was
  never armed
- `idfxx::errc::invalid_arg` — negative duration, unconnected pin, a pin that is not capable of the
  requested wake-up, a pull on a pin without internal pulls, or a timer wake-up too short to enter
  sleep
- `idfxx::errc::not_allowed` — sleep was requested from a task whose stack is in PSRAM (ESP-IDF
  6.1+)

## Important Notes

- **At least one wake-up source must be armed** before entering light sleep, or the sleep request is
  rejected.
- **Sources passed to a sleep call are disarmed when it returns.** Sources armed with
  `enable_wakeup` stay armed until explicitly disarmed.
- **Light-sleep GPIO wake-up is level-triggered.** If the pin is already at the wake level when
  sleep is entered, the chip wakes immediately. While the pin stays at that level, the chip wakes
  immediately on every sleep attempt.
- **Digital interrupts are not delivered during light sleep.** GPIO edge interrupts that occur while
  sleeping are lost. Re-check interrupt-driven state after waking.
- **Wake-up source availability is chip-specific.** EXT0 exists on ESP32/S2/S3. EXT1 exists on
  ESP32/S2/S3/C6/H2/P4. ESP32-C3 has neither and uses `deep_sleep_gpio_wake` instead. From ESP-IDF
  6.1, `deep_sleep_gpio_wake` is also available on ESP32/S2/S3. The corresponding types are only
  declared on chips that support them (`SOC_PM_SUPPORT_EXT0_WAKEUP`,
  `SOC_PM_SUPPORT_EXT1_WAKEUP`, `SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP`).
- **Edge-triggered deep-sleep GPIO wake-up needs ESP-IDF 6.1 and a capable chip.**
  `deep_sleep_gpio_mode::wake_posedge`, `wake_negedge` and `wake_anyedge` are only defined where
  `SOC_RTC_GPIO_EDGE_WAKEUP_SUPPORTED` is set (e.g. ESP32-C5/C6/P4). Edges, like levels, must last
  at least 3 RTC slow-clock cycles (about 7.4 us on the internal RC oscillator, 30.5 us on a 32 kHz
  crystal) to be detected.
- **Sleep must be entered from a task with its stack in internal RAM.** From ESP-IDF 6.1, a
  light-sleep or `deep_sleep(sources...)` request from a task whose stack is in PSRAM is rejected
  with `errc::not_allowed`.
- **Deep sleep is not rejected for an already-active wake-up source.** The chip sleeps and wakes
  immediately, restarting with that source as the wake-up cause.
- **EXT1's low trigger is named per target.** The original ESP32 defines `ext1_mode::all_low`,
  because its hardware wakes only when all selected pins are low. Every other EXT1 chip defines
  `ext1_mode::any_low`. Only the matching enumerator compiles for a given target. Portable code
  selects it under `#if CONFIG_IDF_TARGET_ESP32`, so that it does not silently get all-low where
  any-low was intended.
- **EXT0 and EXT1 wake-ups set the internal pulls of their pins while sleeping.** By default, each
  pin is pulled toward its idle level: up when a low level triggers the wake, and down when a high
  level triggers it. Pass `idfxx::gpio::pull_mode::floating` to leave the pins without a pull, for
  example when an external circuit drives them both high and low. The pull needs time to change the
  level of a pin that has a capacitor. For such a pin, also set the pull through `idfxx::gpio`, so
  that the pin is at its idle level before sleep starts.
- **Some pins have no internal pulls.** On the original ESP32, GPIO34 to GPIO39 have none. By
  default, these pins have no pull while sleeping. Arming with an explicit pull other than
  `floating` on such a pin fails with `errc::invalid_arg`.
- **EXT0 and EXT1 pins are digital GPIOs again after a light-sleep call.** While sleeping, the chip
  uses these pins through its RTC IO and can hold their state. When a light-sleep call returns, the
  pins are not held, they have the pulls from before the call, and their digital interrupts work
  again. This also applies to sources that `enable_wakeup` armed. An edge interrupt of a pin can run
  at that time.
- **Automatic light sleep (`CONFIG_PM_ENABLE`) does not set the pulls of EXT0 and EXT1 pins.** After
  it, the digital interrupts of the pins do not work until the next light-sleep call returns or the
  source is disarmed.
- **A short light-sleep timer can fail in two ways.** When the duration, minus the estimated time
  to enter and leave sleep, is shorter than the chip's minimum sleep time, the call fails with
  `errc::invalid_arg`. When the estimate is too low, the timer expires before sleep is entered, and
  sleep is rejected with `errc::invalid_state`. The estimate is least accurate for the first light
  sleep after boot, which can reject a 10 ms timer.
- **Deep sleep does not return.** All RAM state is lost except RTC memory (`RTC_DATA_ATTR`). The
  application restarts in `app_main`.

## License

Apache-2.0

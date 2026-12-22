// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/sleep>
 * @file sleep.hpp
 * @brief Light and deep sleep with type-safe wake-up source configuration.
 *
 * @defgroup idfxx_sleep Sleep Component
 * @brief Power-saving sleep modes for ESP32.
 *
 * Light sleep suspends the CPU and resumes execution in place. Deep sleep
 * powers down most of the chip and restarts the application on wake. Wake-up
 * sources (timer, GPIO level, EXT0/EXT1 pins)
 * are passed directly to the sleep call:
 *
 * @code
 * auto cause = idfxx::sleep::light_sleep(
 *     idfxx::sleep::timer_wake{30s},
 *     idfxx::sleep::gpio_wake{button, idfxx::gpio::level::low});
 * @endcode
 *
 * A lower-level interface (`enable_wakeup()`, `disable_wakeup_source()` and
 * `disable_all_wakeup_sources()`) is also provided for arming wake-up sources
 * persistently across multiple sleeps.
 *
 * Depends on @ref idfxx_core for error handling and @ref idfxx_gpio for pin
 * types.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/error>
#include <idfxx/gpio>

#include <chrono>
#include <concepts>
#include <cstdint>
#include <esp_idf_version.h>
#include <initializer_list>
#include <optional>
#include <soc/soc_caps.h>
#include <string>
#include <type_traits>

namespace idfxx::sleep {

/**
 * @headerfile <idfxx/sleep>
 * @brief Wake-up sources and causes.
 *
 * Identifies what woke the chip from sleep (see @ref wakeup_cause), and
 * selects a configured source to disable (see @ref try_disable_wakeup_source).
 */
enum class wakeup_source : int {
    // clang-format off
    ext0       = 2,  ///< Level on a single RTC-capable pin (EXT0).
    ext1       = 3,  ///< Level on one or more RTC-capable pins (EXT1).
    timer      = 4,  ///< Sleep timer expired.
    touchpad   = 5,  ///< Touch sensor.
    ulp        = 6,  ///< ULP coprocessor program.
    gpio       = 7,  ///< Digital GPIO (light sleep; also deep sleep via deep_sleep_gpio_wake).
    uart       = 8,  ///< UART activity (light sleep only).
    wifi       = 9,  ///< Wi-Fi beacon (light sleep only).
    cocpu      = 10, ///< ULP-RISC-V coprocessor interrupt.
    cocpu_trap = 11, ///< ULP-RISC-V coprocessor crash.
    bt         = 12, ///< Bluetooth activity (light sleep only).
    other      = 13, ///< A source not represented in this enumeration (chip-specific).
    // clang-format on
};

/**
 * @headerfile <idfxx/sleep>
 * @brief Returns a string representation of a wake-up source.
 *
 * @param source The wake-up source to convert.
 * @return The source name, e.g. "timer" or "gpio", or "unknown(N)" for an
 *         unrecognized value.
 */
[[nodiscard]] std::string to_string(wakeup_source source);

// =============================================================================
// Wake-up source specifications
// =============================================================================

/**
 * @headerfile <idfxx/sleep>
 * @brief Wakes the chip after a fixed duration of sleep.
 *
 * The timer starts when sleep is entered. Reported as
 * @ref wakeup_source::timer.
 */
struct timer_wake {
    std::chrono::microseconds after; ///< Time to sleep before waking.
};

/**
 * @headerfile <idfxx/sleep>
 * @brief Wakes the chip from light sleep when a digital pin is at a level.
 *
 * Any digital GPIO may be used. The wake is level-triggered: if the pin is
 * already at the level when sleep is entered, the chip wakes immediately.
 * Reported as @ref wakeup_source::gpio.
 *
 * @note Light sleep only. Use @ref ext0_wake, @ref ext1_wake, or
 *       @ref deep_sleep_gpio_wake (chip-dependent) to wake from deep sleep.
 */
struct gpio_wake {
    idfxx::gpio pin;          ///< The pin to wake on.
    idfxx::gpio::level level; ///< The level that triggers the wake.
};

#if SOC_PM_SUPPORT_EXT0_WAKEUP
/**
 * @headerfile <idfxx/sleep>
 * @brief Wakes the chip when a single RTC-capable pin is at a level (EXT0).
 *
 * Works in both light and deep sleep. The RTC peripherals are kept powered
 * while sleeping. Reported as @ref wakeup_source::ext0.
 *
 * @note The internal pulls of the pin are set for each sleep. By default, the
 *       pin is pulled toward its idle level: pulled up when a low level
 *       triggers the wake, and pulled down when a high level triggers it. Set
 *       `pull` to `idfxx::gpio::pull_mode::floating` to leave the pin without a
 *       pull, for example when an external circuit drives it both high and low.
 * @note The pull needs time to change the level of a pin that has a capacitor.
 *       For such a pin, also set the pull through `idfxx::gpio`, so that the pin
 *       is at its idle level before sleep starts.
 * @note When a light-sleep call returns, the pin is a digital GPIO again,
 *       with the pulls from before the call. This also applies to a source that
 *       `enable_wakeup()` armed. An edge interrupt of the pin can run at that
 *       time.
 * @note An automatic light sleep (`CONFIG_PM_ENABLE`) does not set these pulls.
 *       After it, the digital interrupts of the pin do not work until the next
 *       light-sleep call returns or the source is disarmed.
 * @note Some pins have no internal pulls (GPIO34 to GPIO39 on the original
 *       ESP32). By default, these pins have no pull while sleeping. Arming
 *       with an explicit pull other than `floating` on such a pin fails.
 * @note Arming the source releases the hold of the pin.
 * @note Only available on chips with EXT0 wake-up support (`SOC_PM_SUPPORT_EXT0_WAKEUP`).
 */
struct ext0_wake {
    /// The pin to wake on. It must be RTC-capable.
    idfxx::gpio pin;
    /// The level that triggers the wake.
    idfxx::gpio::level level;
    /// The internal pull of the pin while sleeping. When empty, the pin is
    /// pulled toward its idle level: pulled up when `level` is low, and pulled
    /// down when `level` is high.
    std::optional<idfxx::gpio::pull_mode> pull = std::nullopt;
};
#endif // SOC_PM_SUPPORT_EXT0_WAKEUP

/// @cond INTERNAL
namespace detail {

/// Builds a GPIO-number bit mask from a list of pins. An unconnected pin
/// yields an empty mask, which arming rejects as invalid.
constexpr uint64_t pin_mask_of(std::initializer_list<idfxx::gpio> pins) noexcept {
    uint64_t mask = 0;
    for (const auto& pin : pins) {
        if (!pin.is_connected()) {
            return 0;
        }
        mask |= uint64_t{1} << static_cast<unsigned>(pin.num());
    }
    return mask;
}

} // namespace detail
/// @endcond

#if SOC_PM_SUPPORT_EXT1_WAKEUP
/**
 * @headerfile <idfxx/sleep>
 * @brief EXT1 wake-up trigger mode.
 *
 * The low trigger is chip-specific. Only the enumerator that matches the
 * hardware is defined for a given target. The original ESP32 wakes only when
 * **all** selected pins are low (`ext1_mode::all_low`). Every other
 * EXT1-capable chip wakes when **any** selected pin is low
 * (@ref ext1_mode::any_low). Selecting the wrong one for the target is a
 * compile error rather than a silent change in behavior. Portable code picks
 * the enumerator under `#if CONFIG_IDF_TARGET_ESP32`. For a single wake pin
 * the two are equivalent.
 */
enum class ext1_mode : int {
#if CONFIG_IDF_TARGET_ESP32
    all_low = 0, ///< Wake when all selected pins are low (original ESP32 only).
#else
    any_low = 0, ///< Wake when any selected pin goes low.
#endif
    any_high = 1, ///< Wake when any selected pin goes high.
};

/**
 * @headerfile <idfxx/sleep>
 * @brief Wakes the chip on levels of one or more RTC-capable pins (EXT1).
 *
 * Works in both light and deep sleep. Reported as @ref wakeup_source::ext1.
 * The triggering pins are available from @ref ext1_wakeup_status.
 *
 * @note The internal pulls of the pins are set for each sleep. By default, the
 *       pins are pulled toward their idle level: pulled up when a low level
 *       triggers the wake, and pulled down when a high level triggers it. Pass
 *       `idfxx::gpio::pull_mode::floating` to leave the pins without a pull,
 *       for example when an external circuit drives them both high and low.
 * @note The pull needs time to change the level of a pin that has a capacitor.
 *       For such a pin, also set the pull through `idfxx::gpio`, so that the pin
 *       is at its idle level before sleep starts.
 * @note When a light-sleep call returns, the pins are digital GPIOs again,
 *       with the pulls from before the call. This also applies to a source that
 *       `enable_wakeup()` armed. An edge interrupt of a pin can run at that
 *       time.
 * @note An automatic light sleep (`CONFIG_PM_ENABLE`) does not set these pulls.
 *       After it, the digital interrupts of the pins do not work until the next
 *       light-sleep call returns or the source is disarmed.
 * @note Some pins have no internal pulls (GPIO34 to GPIO39 on the original
 *       ESP32). By default, these pins have no pull while sleeping. Arming
 *       with an explicit pull other than `floating` on such a pin fails.
 * @note While sleeping, the chip can hold the state of the pins. Arming the
 *       source releases the hold, and so does the return of a light-sleep call.
 * @note Only available on chips with EXT1 wake-up support (`SOC_PM_SUPPORT_EXT1_WAKEUP`).
 */
class ext1_wake {
public:
    /**
     * @brief Specifies an EXT1 wake on a set of pins.
     *
     * While sleeping, the pins are pulled toward their idle level: pulled up
     * for a low trigger, and pulled down for @ref ext1_mode::any_high.
     *
     * @param pins The pins to wake on. Each must be RTC-capable and
     *             connected, or arming the specification fails.
     * @param mode Whether high or low levels trigger the wake.
     */
    constexpr ext1_wake(std::initializer_list<idfxx::gpio> pins, enum ext1_mode mode) noexcept
        : _pin_mask(detail::pin_mask_of(pins))
        , _mode(mode) {}

    /**
     * @brief Specifies an EXT1 wake on a set of pins, with the pull of the
     *        pins while sleeping.
     *
     * @param pins The pins to wake on. Each must be RTC-capable and
     *             connected, or arming the specification fails.
     * @param mode Whether high or low levels trigger the wake.
     * @param pull The internal pull of the pins while sleeping. Use
     *             `idfxx::gpio::pull_mode::floating` to leave the pins without
     *             a pull.
     */
    constexpr ext1_wake(
        std::initializer_list<idfxx::gpio> pins,
        enum ext1_mode mode,
        idfxx::gpio::pull_mode pull
    ) noexcept
        : _pin_mask(detail::pin_mask_of(pins))
        , _mode(mode)
        , _pull(pull) {}

    /**
     * @brief Specifies an EXT1 wake on a mask of pins.
     *
     * While sleeping, the pins are pulled toward their idle level: pulled up
     * for a low trigger, and pulled down for @ref ext1_mode::any_high.
     *
     * @param pin_mask Bit mask of GPIO numbers to wake on (bit n selects
     *                 GPIO n). Every selected pin must be RTC-capable.
     * @param mode     Whether high or low levels trigger the wake.
     */
    constexpr ext1_wake(uint64_t pin_mask, enum ext1_mode mode) noexcept
        : _pin_mask(pin_mask)
        , _mode(mode) {}

    /**
     * @brief Specifies an EXT1 wake on a mask of pins, with the pull of the
     *        pins while sleeping.
     *
     * @param pin_mask Bit mask of GPIO numbers to wake on (bit n selects
     *                 GPIO n). Every selected pin must be RTC-capable.
     * @param mode     Whether high or low levels trigger the wake.
     * @param pull     The internal pull of the pins while sleeping. Use
     *                 `idfxx::gpio::pull_mode::floating` to leave the pins
     *                 without a pull.
     */
    constexpr ext1_wake(
        uint64_t pin_mask,
        enum ext1_mode mode,
        idfxx::gpio::pull_mode pull
    ) noexcept
        : _pin_mask(pin_mask)
        , _mode(mode)
        , _pull(pull) {}

    /// @brief Bit mask of GPIO numbers to wake on.
    [[nodiscard]] constexpr uint64_t pin_mask() const noexcept { return _pin_mask; }

    /// @brief Whether high or low levels trigger the wake.
    [[nodiscard]] constexpr enum ext1_mode mode() const noexcept { return _mode; }

    /**
     * @brief The internal pull of the pins while sleeping.
     *
     * @return The pull, or `std::nullopt` when the pins are pulled toward their
     *         idle level.
     */
    [[nodiscard]] constexpr std::optional<idfxx::gpio::pull_mode> pull() const noexcept {
        return _pull;
    }

private:
    uint64_t _pin_mask;
    enum ext1_mode _mode;
    std::optional<idfxx::gpio::pull_mode> _pull;
};
#endif // SOC_PM_SUPPORT_EXT1_WAKEUP

#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
/**
 * @headerfile <idfxx/sleep>
 * @brief Trigger condition for deep-sleep GPIO wake-up.
 *
 * Level triggers are available on every chip with deep-sleep GPIO wake-up.
 * Edge triggers (`wake_posedge`, `wake_negedge`, `wake_anyedge`) are only
 * defined on chips whose RTC GPIOs can latch an edge while sleeping (e.g.
 * ESP32-C5, ESP32-C6, ESP32-P4), and only with ESP-IDF 6.1 or later.
 *
 * A level must be held for at least 3 RTC slow-clock cycles to be reliably
 * detected. An edge pulse must also last for at least 3 RTC slow-clock
 * cycles. The cycle length depends on the
 * RTC clock source (`CONFIG_RTC_CLK_SRC`): about 7.4 us with the internal
 * ~136 kHz RC oscillator, or about 30.5 us with a 32.768 kHz crystal.
 *
 * Unless `CONFIG_ESP_SLEEP_GPIO_ENABLE_INTERNAL_RESISTORS` is disabled, the
 * selected pins are biased toward their idle state while sleeping: pulled up
 * for `wake_low` and `wake_negedge`, pulled down for `wake_high` and
 * `wake_posedge`, and left floating for `wake_anyedge`.
 */
enum class deep_sleep_gpio_mode : int {
    wake_low = 0,  ///< Wake when a selected pin is low.
    wake_high = 1, ///< Wake when a selected pin is high.
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0) && SOC_RTC_GPIO_EDGE_WAKEUP_SUPPORTED
    /**
     * @brief Wake on a rising edge of a selected pin.
     *
     * @note Only available with ESP-IDF 6.1 or later, on chips with RTC GPIO
     *       edge wake-up support (`SOC_RTC_GPIO_EDGE_WAKEUP_SUPPORTED`).
     */
    wake_posedge = 2,
    /**
     * @brief Wake on a falling edge of a selected pin.
     *
     * @note Only available with ESP-IDF 6.1 or later, on chips with RTC GPIO
     *       edge wake-up support (`SOC_RTC_GPIO_EDGE_WAKEUP_SUPPORTED`).
     */
    wake_negedge = 3,
    /**
     * @brief Wake on either edge of a selected pin.
     *
     * @note Only available with ESP-IDF 6.1 or later, on chips with RTC GPIO
     *       edge wake-up support (`SOC_RTC_GPIO_EDGE_WAKEUP_SUPPORTED`).
     */
    wake_anyedge = 4,
#endif
};

/**
 * @headerfile <idfxx/sleep>
 * @brief Wakes the chip from deep sleep on the level or edge of one or more
 *        pins.
 *
 * This is the only pin-based deep-sleep wake-up source on chips without
 * EXT0/EXT1 support (e.g. ESP32-C3). With ESP-IDF 6.1 or later, it is also
 * available on the ESP32, ESP32-S2 and ESP32-S3. Only deep-sleep-capable pins
 * may be selected (RTC-capable GPIOs; see the chip datasheet). Reported as
 * @ref wakeup_source::gpio. The triggering pins are available from
 * @ref deep_sleep_gpio_wakeup_status.
 *
 * Edges that occur before sleep is entered are discarded, so an edge-triggered
 * wake responds only to activity while sleeping.
 *
 * @note Only available on chips with deep-sleep GPIO wake-up support
 *       (`SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP`).
 */
class deep_sleep_gpio_wake {
public:
    /**
     * @brief Specifies a deep-sleep GPIO wake on a set of pins.
     *
     * @param pins The pins to wake on. Each must be deep-sleep wake capable
     *             and connected, or arming the specification fails.
     * @param mode The level or edge that triggers the wake.
     */
    constexpr deep_sleep_gpio_wake(
        std::initializer_list<idfxx::gpio> pins,
        deep_sleep_gpio_mode mode
    ) noexcept
        : _pin_mask(detail::pin_mask_of(pins))
        , _mode(mode) {}

    /**
     * @brief Specifies a deep-sleep GPIO wake on a mask of pins.
     *
     * @param pin_mask Bit mask of GPIO numbers to wake on (bit n selects GPIO n).
     * @param mode     The level or edge that triggers the wake.
     */
    constexpr deep_sleep_gpio_wake(uint64_t pin_mask, deep_sleep_gpio_mode mode) noexcept
        : _pin_mask(pin_mask)
        , _mode(mode) {}

    /// @brief Bit mask of GPIO numbers to wake on.
    [[nodiscard]] constexpr uint64_t pin_mask() const noexcept { return _pin_mask; }

    /// @brief The level or edge that triggers the wake.
    [[nodiscard]] constexpr deep_sleep_gpio_mode mode() const noexcept { return _mode; }

private:
    uint64_t _pin_mask;
    deep_sleep_gpio_mode _mode;
};
#endif // SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP

/// @cond INTERNAL
namespace detail {

/// Serializes the calls of this component. A sleep call holds it from arming its
/// first source to disarming its last one, so that a call in another task
/// cannot change the armed sources in between. The functions of this namespace
/// do not take it.
class sleep_lock {
public:
    sleep_lock() noexcept;
    ~sleep_lock();
    sleep_lock(const sleep_lock&) = delete;
    sleep_lock& operator=(const sleep_lock&) = delete;
};

[[nodiscard]] result<void> arm(const timer_wake& source);
void disarm(const timer_wake& source) noexcept;
[[nodiscard]] result<void> arm(const gpio_wake& source);
void disarm(const gpio_wake& source) noexcept;
#if SOC_PM_SUPPORT_EXT0_WAKEUP
[[nodiscard]] result<void> arm(const ext0_wake& source);
void disarm(const ext0_wake& source) noexcept;
#endif
#if SOC_PM_SUPPORT_EXT1_WAKEUP
[[nodiscard]] result<void> arm(const ext1_wake& source);
void disarm(const ext1_wake& source) noexcept;
#endif
#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
[[nodiscard]] result<void> arm(const deep_sleep_gpio_wake& source);
void disarm(const deep_sleep_gpio_wake& source) noexcept;
#endif

/// Sets the pulls of the armed EXT0 and EXT1 pins for sleeping.
void before_sleep() noexcept;
/// Undoes before_sleep(), and makes the pins digital GPIOs again.
void after_sleep() noexcept;
[[nodiscard]] result<wakeup_source> do_light_sleep();
[[nodiscard]] result<void> check_deep_sleep_allowed();
[[noreturn]] void do_deep_sleep() noexcept;

[[nodiscard]] inline result<void> arm_all() {
    return {};
}

/// Arms each source in order. On a failure, disarms the sources that it has
/// armed.
template<typename First, typename... Rest>
[[nodiscard]] result<void> arm_all(const First& first, const Rest&... rest) {
    if (auto armed = arm(first); !armed) {
        return armed;
    }
    auto armed = arm_all(rest...);
    if (!armed) {
        disarm(first);
    }
    return armed;
}

/// Disarms every source, best effort.
template<typename... Sources>
void disarm_all(const Sources&... sources) noexcept {
    (disarm(sources), ...);
}

} // namespace detail
/// @endcond

/**
 * @headerfile <idfxx/sleep>
 * @brief A wake-up source specification accepted by the sleep functions.
 *
 * Satisfied by @ref idfxx::sleep::timer_wake "timer_wake",
 * @ref idfxx::sleep::gpio_wake "gpio_wake", and, on chips that support them,
 * @ref idfxx::sleep::ext0_wake "ext0_wake", @ref idfxx::sleep::ext1_wake "ext1_wake", and
 * @ref idfxx::sleep::deep_sleep_gpio_wake "deep_sleep_gpio_wake".
 */
template<typename T>
concept wake_spec = requires(const std::remove_cvref_t<T>& source) {
    { detail::arm(source) } -> std::same_as<result<void>>;
    detail::disarm(source);
};

// =============================================================================
// Entering sleep
// =============================================================================

template<wake_spec... Sources>
[[nodiscard]] result<wakeup_source> try_light_sleep(const Sources&... sources);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @brief Enters light sleep until one of the given wake-up sources triggers.
 *
 * Arms each source, sleeps, then disarms them again before returning. The
 * CPU is suspended and execution resumes here on wake. Peripheral and memory
 * state is retained. Digital interrupts (including GPIO edge interrupts) are
 * not delivered while sleeping. Re-check any interrupt-driven state after
 * waking.
 *
 * Wake-up sources previously armed with `enable_wakeup()` can also
 * wake the chip. With no arguments, the call sleeps on those sources only.
 * They stay armed after the call returns, except when a source of the same
 * kind (or the same pin, for pin-level sources) is passed here. In that case,
 * the passed source replaces the armed one for this sleep, and neither is
 * armed after the call returns.
 *
 * @tparam Sources Wake-up source specification types (see @ref wake_spec).
 * @param sources The sources that may wake the chip.
 * @return The source that woke the chip.
 *
 * @note At least one wake-up source must be armed, or sleep is rejected.
 * @note A short timer can fail in two ways. When the duration, minus the
 *       estimated time to enter and leave sleep, is shorter than the chip's
 *       minimum sleep time, the call fails with idfxx::errc::invalid_arg. When
 *       the estimate is too low, the timer expires before sleep is entered,
 *       and sleep is rejected with idfxx::errc::invalid_state. The estimate is
 *       least accurate for the first light sleep after boot, which can reject a
 *       10 ms timer.
 * @note With ESP-IDF 6.1 or later, sleep is also rejected when the calling
 *       task's stack is in PSRAM. Call from a task whose stack is in internal
 *       RAM.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error if a source is invalid or sleep is rejected
 *         (e.g. a wake-up source triggered before sleep was entered).
 *
 * @code
 * auto cause = idfxx::sleep::light_sleep(
 *     idfxx::sleep::timer_wake{30s},
 *     idfxx::sleep::gpio_wake{button, idfxx::gpio::level::low});
 * if (cause == idfxx::sleep::wakeup_source::gpio) {
 *     // button pressed
 * }
 * @endcode
 */
template<wake_spec... Sources>
[[nodiscard]] wakeup_source light_sleep(const Sources&... sources) {
    return unwrap(try_light_sleep(sources...));
}
#endif

/**
 * @brief Enters light sleep until one of the given wake-up sources triggers.
 *
 * Arms each source, sleeps, then disarms them again before returning. The
 * CPU is suspended and execution resumes here on wake. Peripheral and memory
 * state is retained. Digital interrupts (including GPIO edge interrupts) are
 * not delivered while sleeping. Re-check any interrupt-driven state after
 * waking.
 *
 * Wake-up sources previously armed with `try_enable_wakeup()` can also
 * wake the chip. With no arguments, the call sleeps on those sources only.
 * They stay armed after the call returns, except when a source of the same
 * kind (or the same pin, for pin-level sources) is passed here. In that case,
 * the passed source replaces the armed one for this sleep, and neither is
 * armed after the call returns.
 *
 * @tparam Sources Wake-up source specification types (see @ref wake_spec).
 * @param sources The sources that may wake the chip.
 * @return The source that woke the chip, or an error.
 * @retval idfxx::errc::invalid_arg if a source is invalid (e.g. an
 *         unconnected pin, a pull on a pin without internal pulls, a negative
 *         duration, or a timer too short to enter sleep at all).
 * @retval idfxx::errc::invalid_state if sleep was rejected (e.g. a wake-up
 *         source triggered before sleep was entered, or a short timer expired
 *         before sleep was entered).
 * @retval idfxx::errc::not_allowed if the calling task's stack is in PSRAM
 *         (ESP-IDF 6.1 or later).
 *
 * @note At least one wake-up source must be armed, or sleep is rejected.
 * @note A short timer can fail in two ways. When the duration, minus the
 *       estimated time to enter and leave sleep, is shorter than the chip's
 *       minimum sleep time, the call fails with idfxx::errc::invalid_arg. When
 *       the estimate is too low, the timer expires before sleep is entered,
 *       and sleep is rejected with idfxx::errc::invalid_state. The estimate is
 *       least accurate for the first light sleep after boot, which can reject a
 *       10 ms timer.
 * @note With ESP-IDF 6.1 or later, sleep is rejected when the calling task's
 *       stack is in PSRAM. Call from a task whose stack is in internal RAM.
 */
template<wake_spec... Sources>
[[nodiscard]] result<wakeup_source> try_light_sleep(const Sources&... sources) {
    detail::sleep_lock lock;
    if (auto armed = detail::arm_all(sources...); !armed) {
        return error(armed.error());
    }
    auto cause = detail::do_light_sleep();
    detail::disarm_all(sources...);
    return cause;
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @brief Enters light sleep for a fixed duration.
 *
 * Equivalent to `light_sleep(timer_wake{duration})`. This is a low-power
 * counterpart to `std::this_thread::sleep_for`. Wake-up sources previously
 * armed with `enable_wakeup()` may wake the chip sooner.
 *
 * @param duration Time to sleep before waking.
 * @return The source that woke the chip (normally
 *         @ref wakeup_source::timer).
 *
 * @note A short timer can fail in two ways. When the duration, minus the
 *       estimated time to enter and leave sleep, is shorter than the chip's
 *       minimum sleep time, the call fails with idfxx::errc::invalid_arg. When
 *       the estimate is too low, the timer expires before sleep is entered,
 *       and sleep is rejected with idfxx::errc::invalid_state. The estimate is
 *       least accurate for the first light sleep after boot, which can reject a
 *       10 ms timer.
 * @note With ESP-IDF 6.1 or later, sleep is also rejected when the calling
 *       task's stack is in PSRAM. Call from a task whose stack is in internal
 *       RAM.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error if the duration is invalid or sleep is rejected.
 */
[[nodiscard]] wakeup_source light_sleep_for(std::chrono::microseconds duration);
#endif

/**
 * @brief Enters light sleep for a fixed duration.
 *
 * Equivalent to `try_light_sleep(timer_wake{duration})`. This is a low-power
 * counterpart to `std::this_thread::sleep_for`. Wake-up sources previously
 * armed with `try_enable_wakeup()` may wake the chip sooner.
 *
 * @param duration Time to sleep before waking.
 * @return The source that woke the chip (normally @ref wakeup_source::timer),
 *         or an error.
 * @retval idfxx::errc::invalid_arg if the duration is negative or too short
 *         to enter sleep at all.
 * @retval idfxx::errc::invalid_state if sleep was rejected (e.g. a wake-up
 *         source triggered before sleep was entered, or a short timer expired
 *         before sleep was entered).
 * @retval idfxx::errc::not_allowed if the calling task's stack is in PSRAM
 *         (ESP-IDF 6.1 or later).
 *
 * @note A short timer can fail in two ways. When the duration, minus the
 *       estimated time to enter and leave sleep, is shorter than the chip's
 *       minimum sleep time, the call fails with idfxx::errc::invalid_arg. When
 *       the estimate is too low, the timer expires before sleep is entered,
 *       and sleep is rejected with idfxx::errc::invalid_state. The estimate is
 *       least accurate for the first light sleep after boot, which can reject a
 *       10 ms timer.
 * @note With ESP-IDF 6.1 or later, sleep is rejected when the calling task's
 *       stack is in PSRAM. Call from a task whose stack is in internal RAM.
 */
[[nodiscard]] result<wakeup_source> try_light_sleep_for(std::chrono::microseconds duration);

template<wake_spec First, wake_spec... Rest>
[[nodiscard]] result<void> try_deep_sleep(const First& first, const Rest&... rest);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @brief Enters deep sleep until one of the given wake-up sources triggers.
 *
 * Arms each source, then powers down the CPU and most peripherals. Waking
 * restarts the application from the beginning. Use @ref wakeup_cause to
 * detect the wake and its source after the restart.
 *
 * @tparam First First wake-up source specification type (see @ref wake_spec).
 * @tparam Rest  Additional wake-up source specification types.
 * @param first The source that may wake the chip.
 * @param rest  Additional sources that may wake the chip.
 *
 * @note With ESP-IDF 6.1 or later, sleep is rejected when the calling task's
 *       stack is in PSRAM. Call from a task whose stack is in internal RAM.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error if a source is invalid or sleep is not allowed
 *         from the calling task. Otherwise, the call does not return.
 *
 * @code
 * idfxx::sleep::deep_sleep(
 *     // The original ESP32 uses ext1_mode::all_low instead (see ext1_mode).
 *     idfxx::sleep::ext1_wake{{button}, idfxx::sleep::ext1_mode::any_low},
 *     idfxx::sleep::timer_wake{15min});
 * @endcode
 */
template<wake_spec First, wake_spec... Rest>
[[noreturn]] void deep_sleep(const First& first, const Rest&... rest) {
    unwrap(try_deep_sleep(first, rest...));
    detail::do_deep_sleep(); // unreachable: try_deep_sleep only returns on failure
}
#endif

/**
 * @brief Enters deep sleep until one of the given wake-up sources triggers.
 *
 * Arms each source, then powers down the CPU and most peripherals. Waking
 * restarts the application from the beginning. Use @ref wakeup_cause to
 * detect the wake and its source after the restart.
 *
 * **Returns only on failure.** On success, the chip is powered down and the
 * call never returns.
 *
 * @tparam First First wake-up source specification type (see @ref wake_spec).
 * @tparam Rest  Additional wake-up source specification types.
 * @param first The source that may wake the chip.
 * @param rest  Additional sources that may wake the chip.
 * @return The error that prevented entering sleep.
 * @retval idfxx::errc::invalid_arg if a source is invalid (e.g. an
 *         unconnected pin, a pin that cannot wake the chip from deep sleep,
 *         or a pull on a pin without internal pulls).
 * @retval idfxx::errc::not_allowed if the calling task's stack is in PSRAM
 *         (ESP-IDF 6.1 or later).
 *
 * @note With ESP-IDF 6.1 or later, sleep is rejected when the calling task's
 *       stack is in PSRAM. Call from a task whose stack is in internal RAM.
 */
template<wake_spec First, wake_spec... Rest>
[[nodiscard]] result<void> try_deep_sleep(const First& first, const Rest&... rest) {
    if (auto allowed = detail::check_deep_sleep_allowed(); !allowed) {
        return error(allowed.error());
    }
    detail::sleep_lock lock;
    if (auto armed = detail::arm_all(first, rest...); !armed) {
        return error(armed.error());
    }
    detail::do_deep_sleep();
}

/**
 * @brief Enters deep sleep until a previously armed wake-up source triggers.
 *
 * Powers down the CPU and most peripherals, waking on the sources armed with
 * `enable_wakeup()`. Waking restarts the application from the
 * beginning. Use @ref wakeup_cause to detect the wake and its source after
 * the restart.
 *
 * Does not return. With no armed (or no functioning) wake-up source, the chip
 * simply sleeps until reset.
 */
[[noreturn]] void deep_sleep() noexcept;

/**
 * @brief Enters deep sleep for a fixed duration.
 *
 * Equivalent to enabling a timer wake-up for @p duration and calling
 * @ref deep_sleep(). Any other previously armed wake-up sources remain
 * active and may wake the chip sooner.
 *
 * Powers down the CPU and most peripherals. Waking restarts the application
 * from the beginning. Use @ref wakeup_cause to detect the wake and its source
 * after the restart.
 *
 * @param duration Time to sleep before waking. Negative values are treated as
 *                 zero.
 */
[[noreturn]] void deep_sleep(std::chrono::microseconds duration) noexcept;

// =============================================================================
// Status
// =============================================================================

/**
 * @brief Returns the cause of the most recent wake from sleep.
 *
 * After waking from deep sleep (which restarts the application), this
 * identifies the wake-up source. Returns `std::nullopt` when the chip did not
 * wake from sleep (e.g. cold boot or reset).
 *
 * @return The source that woke the chip, or `std::nullopt`.
 *
 * @note If several sources triggered in the same instant, the
 *       lowest-numbered one is reported.
 *
 * @code
 * if (auto cause = idfxx::sleep::wakeup_cause()) {
 *     // woke from sleep; *cause identifies the source
 * } else {
 *     // cold boot
 * }
 * @endcode
 */
[[nodiscard]] std::optional<wakeup_source> wakeup_cause() noexcept;

#if SOC_PM_SUPPORT_EXT1_WAKEUP
/**
 * @brief Returns the pins that triggered the most recent EXT1 wake.
 *
 * @return Bit mask of GPIO numbers (bit n set means GPIO n triggered the
 *         wake). Zero if the last wake was not caused by EXT1.
 *
 * @note Only available on chips with EXT1 wake-up support (`SOC_PM_SUPPORT_EXT1_WAKEUP`).
 */
[[nodiscard]] uint64_t ext1_wakeup_status() noexcept;
#endif

#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
/**
 * @brief Returns the pins that triggered the most recent deep-sleep GPIO wake.
 *
 * Identifies which of the pins armed with @ref deep_sleep_gpio_wake woke the
 * chip.
 *
 * @return Bit mask of GPIO numbers (bit n set means GPIO n triggered the
 *         wake). Zero if the last wake was not caused by a GPIO.
 *
 * @note Only available on chips with deep-sleep GPIO wake-up support
 *       (`SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP`).
 *
 * @code
 * if (idfxx::sleep::wakeup_cause() == idfxx::sleep::wakeup_source::gpio) {
 *     auto pins = idfxx::sleep::deep_sleep_gpio_wakeup_status();
 *     if (pins & (uint64_t{1} << button.num())) {
 *         // the button woke the chip
 *     }
 * }
 * @endcode
 */
[[nodiscard]] uint64_t deep_sleep_gpio_wakeup_status() noexcept;
#endif

// =============================================================================
// Persistent wake-up source configuration
// =============================================================================

template<wake_spec Source>
[[nodiscard]] result<void> try_enable_wakeup(const Source& source);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @brief Arms a wake-up source persistently.
 *
 * The source stays armed across any number of sleeps until disarmed with
 * @ref disable_wakeup_source. Use this instead of passing sources to the
 * sleep functions when the same sources are reused across many sleep cycles.
 *
 * @tparam Source Wake-up source specification type (see @ref wake_spec).
 * @param source The source that may wake the chip.
 *
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error if the source is invalid.
 */
template<wake_spec Source>
void enable_wakeup(const Source& source) {
    unwrap(try_enable_wakeup(source));
}
#endif

/**
 * @brief Arms a wake-up source persistently.
 *
 * The source stays armed across any number of sleeps until disarmed with
 * @ref try_disable_wakeup_source. Use this instead of passing sources to the
 * sleep functions when the same sources are reused across many sleep cycles.
 *
 * @tparam Source Wake-up source specification type (see @ref wake_spec).
 * @param source The source that may wake the chip.
 *
 * @return Success, or an error.
 * @retval idfxx::errc::invalid_arg if the source is invalid (e.g. an
 *         unconnected pin, a pull on a pin without internal pulls, or a
 *         negative duration).
 */
template<wake_spec Source>
[[nodiscard]] result<void> try_enable_wakeup(const Source& source) {
    detail::sleep_lock lock;
    return detail::arm(source);
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @brief Disarms a previously armed wake-up source.
 *
 * @param source The source to disarm.
 *
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error on failure.
 */
void disable_wakeup_source(wakeup_source source);

/**
 * @brief Disarms every armed wake-up source.
 *
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error on failure.
 */
void disable_all_wakeup_sources();
#endif

/**
 * @brief Disarms a previously armed wake-up source.
 *
 * @param source The source to disarm.
 *
 * @return Success, or an error.
 * @retval idfxx::errc::invalid_arg if the source cannot be disarmed
 *         (@ref wakeup_source::other).
 * @retval idfxx::errc::invalid_state if the source was not armed.
 */
result<void> try_disable_wakeup_source(wakeup_source source);

/**
 * @brief Disarms every armed wake-up source.
 *
 * @return Success, or an error.
 */
result<void> try_disable_all_wakeup_sources();

} // namespace idfxx::sleep

/** @} */

#ifdef CONFIG_IDFXX_STD_FORMAT
/** @cond INTERNAL */
#include <algorithm>
#include <format>
namespace std {
template<>
struct formatter<idfxx::sleep::wakeup_source> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::sleep::wakeup_source source, FormatContext& ctx) const {
        auto s = to_string(source);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
} // namespace std
/** @endcond */
#endif // CONFIG_IDFXX_STD_FORMAT

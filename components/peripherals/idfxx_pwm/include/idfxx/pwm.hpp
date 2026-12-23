// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/pwm>
 * @file pwm.hpp
 * @brief PWM controller classes.
 *
 * @defgroup idfxx_pwm PWM Component
 * @brief Type-safe PWM controller for ESP32.
 *
 * Provides PWM output management with lightweight timer identifiers and
 * RAII-managed output bindings. Timers are fixed hardware resources configured
 * via methods. An output binds a timer, channel, and GPIO pin into an active
 * PWM signal, with automatic cleanup on destruction.
 *
 * Depends on @ref idfxx_core for error handling, @ref idfxx_gpio for pin
 * identifiers, and @ref idfxx_hw_support for interrupt allocation types.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/chrono>
#include <idfxx/error>
#include <idfxx/gpio>
#include <idfxx/intr_alloc>
#include <idfxx/required>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <quanta/frequency>
#include <span>
#include <string>
#include <utility>

namespace idfxx::pwm {

// ======================================================================
// Enums
// ======================================================================

/**
 * @headerfile <idfxx/pwm>
 * @brief PWM speed mode selection.
 *
 * Most targets only support low-speed mode. The original ESP32 also provides
 * a high-speed mode with hardware-driven duty updates.
 */
enum class speed_mode : int {
    low_speed = 0, ///< Low-speed mode (available on all targets)
#if SOC_LEDC_SUPPORT_HS_MODE
    high_speed, ///< High-speed mode (ESP32 only)
#endif
};

/**
 * @headerfile <idfxx/pwm>
 * @brief PWM channel slot identifiers.
 *
 * Selects the channel slot for PWM output.
 * The number of available channels is target-dependent.
 */
enum class channel : int {
    ch_0 = 0, ///< Channel 0
    ch_1,     ///< Channel 1
    ch_2,     ///< Channel 2
    ch_3,     ///< Channel 3
    ch_4,     ///< Channel 4
    ch_5,     ///< Channel 5
#if SOC_LEDC_CHANNEL_NUM > 6
    ch_6, ///< Channel 6
#endif
#if SOC_LEDC_CHANNEL_NUM > 7
    ch_7, ///< Channel 7
#endif
};

/**
 * @headerfile <idfxx/pwm>
 * @brief PWM timer clock source.
 *
 * All low-speed timers share one clock. A timer can only be configured with a source that is
 * compatible with the other configured timers:
 * - On the ESP32 and ESP32-S2, `apb` and `ref_tick` can be used together. No other sources can.
 * - On other targets, every timer must use the same source.
 *
 * The high-speed timers of the ESP32 do not share a clock.
 *
 * With `auto_select`, the timer uses the first source that can make the requested frequency and
 * resolution, and that is compatible with the other configured timers. The sources are tried in
 * this order:
 * - ESP32: `ref_tick`, `apb`, `rc_fast` (not for high-speed timers).
 * - ESP32-S2: `ref_tick`, `apb`, `xtal`, `rc_fast`.
 * - ESP32-S3 and ESP32-C3: `apb`, `xtal`, `rc_fast`.
 * - ESP32-C6, ESP32-H2 and ESP32-P4: `xtal`, `pll_div`, `rc_fast`.
 *
 * A source can make a frequency if the source's frequency divided by
 * `frequency * (1 << resolution_bits)` is from 1 to just under 1024.
 *
 * Only `rc_fast` and `xtal` can continue to run in light sleep. Use one of them with
 * `sleep_mode::keep_alive`. The ESP32 only has `rc_fast`.
 */
enum class clk_source : int {
    auto_select = 0, ///< Automatic clock source selection
#if SOC_LEDC_SUPPORT_APB_CLOCK
    apb, ///< APB clock (80 MHz)
#endif
#if SOC_LEDC_SUPPORT_REF_TICK
    ref_tick, ///< REF_TICK clock (1 MHz, ESP32 only)
#endif
#if SOC_LEDC_SUPPORT_PLL_DIV_CLOCK
    pll_div, ///< PLL divided clock (80 MHz, or 96 MHz on the ESP32-H2)
#endif
#if SOC_LEDC_SUPPORT_XTAL_CLOCK
    xtal, ///< XTAL clock (40 MHz, or 32 MHz on the ESP32-H2)
#endif
    rc_fast, ///< Internal RC oscillator (8 to 20 MHz, depending on the target). Low-speed mode
             ///< only.
};

/**
 * @headerfile <idfxx/pwm>
 * @brief Fade operation blocking mode.
 *
 * With `wait_done`, the function fails with `std::errc::operation_canceled` if the fade is stopped
 * before its end. A new duty, a new fade, output::stop(), output::fade_stop() and
 * output::uninstall_fade_service() stop a fade. A fade also stops when its output no longer drives
 * the channel (see output::is_active()).
 *
 * A fade does not advance while its timer is paused, so `wait_done` then also waits until the timer
 * is resumed.
 *
 * On the ESP32, a fade cannot be stopped. It always runs until its end, and `wait_done` waits for
 * that.
 */
enum class fade_mode : int {
    no_wait = 0, ///< Return immediately while the fade runs in the background
    wait_done,   ///< Block until the fade ends
};

/**
 * @headerfile <idfxx/pwm>
 * @brief Channel behavior during light sleep.
 */
enum class sleep_mode : int {
    no_alive_no_pd = 0, ///< No output, keep power domain on (default)
    no_alive_allow_pd,  ///< No output, allow power domain off (saves power)
    keep_alive,         ///< Maintain PWM output during light sleep (needs `rc_fast` or `xtal`)
};

/**
 * @headerfile <idfxx/pwm>
 * @brief Parameters for a single step in a multi-step hardware fade.
 */
struct fade_param {
    bool increasing;    ///< Duty change direction: true = increase, false = decrease.
    uint32_t cycle_num; ///< Number of PWM cycles per step.
    uint32_t scale;     ///< Duty change per step.
    uint32_t step_num;  ///< Total number of steps.
};

// ======================================================================
// Forward declarations
// ======================================================================

/** @cond INTERNAL */
class output;
struct output_config;
template<int N, speed_mode M>
struct timer_constant;
namespace detail {
class callback_mutex;
class fade_callback;
} // namespace detail
/** @endcond */

// ======================================================================
// timer (value type)
// ======================================================================

/**
 * @headerfile <idfxx/pwm>
 * @brief A lightweight identifier for a hardware PWM timer.
 *
 * Timers are fixed hardware resources, like GPIO pins. This class provides
 * a copyable, lightweight handle for configuring and controlling a specific
 * timer unit. Use the predefined constants (timer_0 through timer_3).
 *
 * Call configure() to set up the timer's frequency and resolution
 * before creating any output bound to it.
 *
 * @code
 * using namespace quanta::frequency_literals;
 *
 * auto tmr = idfxx::pwm::timer_0;
 * tmr.configure({.frequency = 5_kHz, .resolution_bits = 13});
 *
 * auto pwm = idfxx::pwm::start(idfxx::gpio_18, tmr, idfxx::pwm::channel::ch_0);
 * pwm.set_duty(0.5f);  // 50% duty at 13-bit resolution
 * @endcode
 */
class timer {
    template<int N, speed_mode M>
    friend struct timer_constant;
    friend std::optional<timer> get_timer(enum channel, enum speed_mode);

public:
    /**
     * @headerfile <idfxx/pwm>
     * @brief Timer configuration parameters.
     */
    struct config {
        /// PWM frequency.
        idfxx::required<quanta::frequency::hertz> frequency;
        /// Duty resolution in bits (1 to SOC_LEDC_TIMER_BIT_WIDTH).
        uint8_t resolution_bits = 13;
        /// Clock source selection. The low-speed timers share one clock, as `clk_source` describes.
        enum clk_source clk_source = clk_source::auto_select;
    };

    timer(const timer&) = default;
    timer& operator=(const timer&) = default;
    timer(timer&&) = default;
    timer& operator=(timer&&) = default;

    [[nodiscard]] constexpr bool operator==(const timer& other) const noexcept = default;

    /** @brief Returns the timer number (0-3). */
    [[nodiscard]] constexpr unsigned int num() const noexcept { return _num; }

    /** @brief Returns the speed mode. */
    [[nodiscard]] constexpr enum speed_mode speed_mode() const noexcept { return _speed_mode; }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Configures the timer with the given parameters.
     *
     * Sets up the timer's frequency, resolution, and clock source.
     * Must be called before creating any output bound to this timer.
     *
     * All low-speed timers share one clock. The timers that are already configured limit the clock
     * sources that this timer can use. If timers need different frequencies, configure the timer
     * with the highest `frequency * (1 << resolution_bits)` first, or give every timer the same
     * `clk_source`.
     *
     * A configured timer can be configured again. While an active output uses the timer, the
     * frequency and the clock source can change, but the resolution cannot. The outputs keep their
     * duty cycle. An output is active until it is destroyed or the free function stop() stops it.
     * output::stop() and output::release() leave the channel active.
     *
     * @param cfg Timer configuration.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     *
     * @code
     * auto tmr = idfxx::pwm::timer_0;
     * tmr.configure({.frequency = 5_kHz, .resolution_bits = 13});
     * @endcode
     */
    void configure(const config& cfg) { unwrap(try_configure(cfg)); }

    /**
     * @brief Configures the timer with frequency and resolution.
     *
     * Convenience overload using automatic clock source selection.
     *
     * @param frequency PWM frequency.
     * @param resolution_bits Duty resolution in bits (default: 13).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void configure(quanta::frequency::hertz frequency, uint8_t resolution_bits = 13) {
        unwrap(try_configure(frequency, resolution_bits));
    }
#endif

    /**
     * @brief Configures the timer with the given parameters.
     *
     * Sets up the timer's frequency, resolution, and clock source.
     * Must be called before creating any output bound to this timer.
     *
     * All low-speed timers share one clock. The timers that are already configured limit the clock
     * sources that this timer can use. If timers need different frequencies, configure the timer
     * with the highest `frequency * (1 << resolution_bits)` first, or give every timer the same
     * `clk_source`.
     *
     * A configured timer can be configured again. While an active output uses the timer, the
     * frequency and the clock source can change, but the resolution cannot. The outputs keep their
     * duty cycle. An output is active until it is destroyed or the free function stop() stops it.
     * output::stop() and output::release() leave the channel active.
     *
     * @param cfg Timer configuration.
     * @return Success, or an error.
     *
     * @retval invalid_arg Invalid frequency (zero) or resolution, or `clk_source::rc_fast` for a
     *         high-speed timer.
     * @retval invalid_state The timer needs a different clock source than the other configured
     *         timers, or the resolution changes while an active output uses the timer.
     * @retval fail Requested frequency cannot be achieved.
     */
    [[nodiscard]] result<void> try_configure(const config& cfg);

    /**
     * @brief Configures the timer with frequency and resolution.
     *
     * Convenience overload using automatic clock source selection.
     *
     * @param frequency PWM frequency.
     * @param resolution_bits Duty resolution in bits (default: 13).
     * @return Success, or an error.
     *
     * @retval invalid_arg Invalid frequency (zero) or resolution.
     * @retval invalid_state The timer needs a different clock source than the other configured
     *         timers, or the resolution changes while an active output uses the timer.
     * @retval fail Requested frequency cannot be achieved.
     */
    [[nodiscard]] result<void>
    try_configure(quanta::frequency::hertz frequency, uint8_t resolution_bits = 13) {
        return try_configure({.frequency = frequency, .resolution_bits = resolution_bits});
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Removes the timer's configuration.
     *
     * The timer stops, and other timers no longer have to use a clock source that is compatible
     * with it. Automatic allocation can then select the timer again. This has no effect on a timer
     * that is not configured. On the ESP32, a fade that was in progress when its output was stopped
     * cannot be ended early. This waits until such a fade on the timer ends. If the timer is
     * paused, it runs again during the wait.
     *
     * This fails if an active output uses the timer. An output is active until it is destroyed or
     * the free function stop() stops it. output::stop() and output::release() leave the channel
     * active.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void deconfigure() { unwrap(try_deconfigure()); }
#endif

    /**
     * @brief Removes the timer's configuration.
     *
     * The timer stops, and other timers no longer have to use a clock source that is compatible
     * with it. Automatic allocation can then select the timer again. This has no effect on a timer
     * that is not configured. On the ESP32, a fade that was in progress when its output was stopped
     * cannot be ended early. This waits until such a fade on the timer ends. If the timer is
     * paused, it runs again during the wait.
     *
     * This fails if an active output uses the timer. An output is active until it is destroyed or
     * the free function stop() stops it. output::stop() and output::release() leave the channel
     * active.
     *
     * @return Success, or an error.
     *
     * @retval invalid_state An active output uses the timer.
     */
    result<void> try_deconfigure();

    /**
     * @brief Returns true if the timer has been configured.
     *
     * This reflects global state. Every copy of the same timer identifier
     * sees the same configured status.
     *
     * @return True if the timer is configured.
     */
    [[nodiscard]] bool is_configured() const noexcept;

    /**
     * @brief Returns the configured resolution in bits.
     *
     * Returns 0 if the timer has not been configured via configure().
     *
     * @return Duty resolution bits, or 0 if not configured.
     */
    [[nodiscard]] uint8_t resolution_bits() const noexcept;

    /**
     * @brief Returns the clock source that the timer runs from.
     *
     * If the timer was configured with `clk_source::auto_select`, this is the source that was
     * selected.
     *
     * @return The clock source, or std::nullopt if the timer is not configured.
     */
    [[nodiscard]] std::optional<enum clk_source> clk_source() const noexcept;

    /**
     * @brief Returns the maximum duty ticks for the configured resolution.
     *
     * Equal to `1 << resolution_bits()`. Returns 1 if not configured.
     *
     * With a resolution of SOC_LEDC_TIMER_BIT_WIDTH bits, the hardware cannot output a duty cycle
     * of 100%. An output that is set to the maximum then outputs one tick less.
     *
     * @return Maximum duty ticks.
     */
    [[nodiscard]] uint32_t max_ticks() const noexcept;

    /**
     * @brief Returns the current timer frequency.
     *
     * The actual frequency may differ slightly from the requested value
     * due to rounding.
     *
     * @return Current frequency, or 0 Hz if the timer is not configured.
     */
    [[nodiscard]] quanta::frequency::hertz frequency() const;

    /**
     * @brief Returns the PWM period (1 / frequency) as a duration.
     *
     * Returns zero if the timer is not configured.
     *
     * @return PWM period in nanoseconds, or 0 if not configured.
     */
    [[nodiscard]] std::chrono::nanoseconds period() const;

    /**
     * @brief Returns the duration of a single timer tick.
     *
     * Equal to period() / max_ticks(). Returns zero if the timer is not
     * configured.
     *
     * @return Tick duration in nanoseconds, or 0 if not configured.
     */
    [[nodiscard]] std::chrono::nanoseconds tick_period() const;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Changes the timer frequency.
     *
     * The timer must have been configured first via configure(). The timer keeps its clock source.
     *
     * @param frequency New PWM frequency.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void set_frequency(quanta::frequency::hertz frequency) { unwrap(try_set_frequency(frequency)); }
#endif

    /**
     * @brief Changes the timer frequency.
     *
     * The timer must have been configured first via configure(). The timer keeps its clock source.
     *
     * @param frequency New PWM frequency.
     * @return Success, or an error.
     *
     * @retval invalid_arg Invalid frequency (zero).
     * @retval invalid_state Timer not configured.
     * @retval fail The timer's clock source cannot make the requested frequency.
     */
    [[nodiscard]] result<void> try_set_frequency(quanta::frequency::hertz frequency);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Changes the timer period.
     *
     * The timer must have been configured first via configure(). The period is set as a frequency,
     * which is rounded to the nearest whole hertz.
     *
     * @tparam Rep Duration representation type.
     * @tparam Period Duration period type.
     * @param period New PWM period.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     *
     * @code
     * using namespace std::chrono_literals;
     * tmr.set_period(20ms);  // 50 Hz
     * @endcode
     */
    template<typename Rep, typename Period>
    void set_period(const std::chrono::duration<Rep, Period>& period) {
        unwrap(try_set_period(period));
    }
#endif

    /**
     * @brief Changes the timer period.
     *
     * The timer must have been configured first via configure(). The period is set as a frequency,
     * which is rounded to the nearest whole hertz.
     *
     * @tparam Rep Duration representation type.
     * @tparam Period Duration period type.
     * @param period New PWM period.
     * @return Success, or an error.
     *
     * @retval invalid_arg Invalid period (zero or negative).
     * @retval invalid_state Timer not configured.
     * @retval fail The timer's clock source cannot make the requested period, or the period is
     *         longer than 1 second.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_set_period(const std::chrono::duration<Rep, Period>& period) {
        constexpr int64_t ns_per_second = 1'000'000'000;
        const int64_t ns =
            idfxx::chrono::detail::saturating_ceil<std::chrono::nanoseconds>(period).count();
        if (ns <= 0) {
            return error(errc::invalid_arg);
        }
        if (ns > ns_per_second) {
            return error(is_configured() ? errc::fail : errc::invalid_state);
        }
        return try_set_frequency(quanta::frequency::hertz{(ns_per_second + ns / 2) / ns});
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Pauses the timer counter.
     *
     * A fade does not advance while its timer is paused. A multi-fade cannot start, and fails with
     * `idfxx::errc::invalid_state`. On the ESP32, starting an output, setting a duty and starting a
     * fade also fail with this error while the timer is paused.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void pause() { unwrap(try_pause()); }
#endif

    /**
     * @brief Pauses the timer counter.
     *
     * A fade does not advance while its timer is paused. A multi-fade cannot start, and fails with
     * `idfxx::errc::invalid_state`. On the ESP32, starting an output, setting a duty and starting a
     * fade also fail with this error while the timer is paused.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_pause();

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Resumes the timer counter.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void resume() { unwrap(try_resume()); }
#endif

    /**
     * @brief Resumes the timer counter.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_resume();

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Resets the timer counter.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void reset() { unwrap(try_reset()); }
#endif

    /**
     * @brief Resets the timer counter.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_reset();

private:
    friend result<output> try_start(idfxx::gpio, const config&, const output_config&);

    constexpr timer(unsigned int num, enum speed_mode mode) noexcept
        : _num(num)
        , _speed_mode(mode) {}

    unsigned int _num;
    enum speed_mode _speed_mode;
};

/** @cond INTERNAL */
template<int N, speed_mode M>
struct timer_constant {
    static_assert(N >= 0 && N < SOC_LEDC_TIMER_NUM, "Invalid PWM timer number");
    static constexpr timer value{N, M};
};
/** @endcond */

/**
 * @defgroup idfxx_pwm_timers Timer Constants
 * @ingroup idfxx_pwm
 * @brief Predefined timer identifiers.
 * @{
 */
inline constexpr timer timer_0 = timer_constant<0, speed_mode::low_speed>::value;
inline constexpr timer timer_1 = timer_constant<1, speed_mode::low_speed>::value;
inline constexpr timer timer_2 = timer_constant<2, speed_mode::low_speed>::value;
inline constexpr timer timer_3 = timer_constant<3, speed_mode::low_speed>::value;

#if SOC_LEDC_SUPPORT_HS_MODE
inline constexpr timer hs_timer_0 = timer_constant<0, speed_mode::high_speed>::value;
inline constexpr timer hs_timer_1 = timer_constant<1, speed_mode::high_speed>::value;
inline constexpr timer hs_timer_2 = timer_constant<2, speed_mode::high_speed>::value;
inline constexpr timer hs_timer_3 = timer_constant<3, speed_mode::high_speed>::value;
#endif
/** @} */ // end of Timer Constants

// ======================================================================
// start / try_start — free functions for starting PWM output
// ======================================================================

/**
 * @headerfile <idfxx/pwm>
 * @brief Output configuration parameters.
 */
struct output_config {
    /// Initial duty cycle ratio, in range [0.0, 1.0]. A value outside this range is clamped to it.
    /// NaN is rejected with `invalid_arg`.
    float duty = 0.0f;
    /// High point in the PWM cycle, in ticks, in range [0, max_ticks()). A value outside this range
    /// is rejected with `invalid_arg`.
    uint32_t hpoint = 0;
    /// Invert the output signal.
    bool output_invert = false;
    /// Behavior during light sleep.
    enum sleep_mode sleep_mode = sleep_mode::no_alive_no_pd;
};

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @headerfile <idfxx/pwm>
 * @brief Starts PWM output on a GPIO pin.
 *
 * Configures the specified channel to output PWM on the given GPIO pin
 * using the provided timer's frequency and resolution.
 * An output that already uses the channel or the GPIO pin is stopped, and becomes inactive.
 * On the ESP32, a fade that was in progress when an output was stopped cannot be ended early. If
 * the channel still runs such a fade, this waits until the fade ends. This fails if the timer of
 * the fade is paused.
 *
 * @param gpio GPIO pin for the output.
 * @param tmr Configured timer to use. Must have been configured via timer::configure().
 * @param ch Channel slot to use.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
 * @throws std::system_error on failure.
 *
 * @code
 * using namespace quanta::frequency_literals;
 * using namespace std::chrono_literals;
 *
 * auto tmr = idfxx::pwm::timer_0;
 * tmr.configure({.frequency = 5_kHz, .resolution_bits = 13});
 *
 * auto pwm = idfxx::pwm::start(idfxx::gpio_18, tmr, idfxx::pwm::channel::ch_0);
 * pwm.set_duty(0.5f);  // 50% duty
 *
 * // Fade to off over 1 second (requires fade service)
 * idfxx::pwm::output::install_fade_service();
 * pwm.fade_to(0.0f, 1s);
 * @endcode
 */
[[nodiscard]] output start(idfxx::gpio gpio, const timer& tmr, enum channel ch);

/** @brief Starts PWM output on a GPIO pin with custom configuration.
 *  @throws std::system_error on failure. */
[[nodiscard]] output
start(idfxx::gpio gpio, const timer& tmr, enum channel ch, const output_config& cfg);

/**
 * @headerfile <idfxx/pwm>
 * @brief Starts PWM output with automatic timer and channel allocation.
 *
 * Finds a timer already configured with matching parameters, or allocates
 * and configures a new one. Then finds a free channel and starts PWM output.
 * If this fails, a timer that it configured is deconfigured again.
 * Only low-speed mode timers and channels are considered.
 * An output that already uses the GPIO pin is stopped, and becomes inactive.
 * `clk_source::auto_select` matches a timer with any clock source.
 * If no channel is free, an output that already uses the GPIO pin is replaced on its channel.
 * A paused timer is not reused.
 *
 * The timer stays configured after the output is destroyed. Call timer::deconfigure() on
 * output::timer() if another timer needs a different clock source.
 *
 * @param gpio GPIO pin for the output.
 * @param cfg Timer configuration (frequency, resolution, clock source).
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
 * @throws std::system_error on failure.
 *
 * @code
 * using namespace quanta::frequency_literals;
 *
 * auto pwm = idfxx::pwm::start(idfxx::gpio_18, {.frequency = 5_kHz});
 * pwm.set_duty(0.5f);
 * @endcode
 */
[[nodiscard]] output start(idfxx::gpio gpio, const timer::config& cfg);

/** @brief Starts PWM output with automatic allocation and custom output configuration.
 *  @throws std::system_error on failure. */
[[nodiscard]] output
start(idfxx::gpio gpio, const timer::config& cfg, const output_config& out_cfg);

/** @brief Stops PWM output on a channel and sets it to an idle level.
 *  @throws std::system_error on failure. */
void stop(
    enum channel ch,
    enum speed_mode mode = speed_mode::low_speed,
    idfxx::gpio::level idle_level = idfxx::gpio::level::low
);
#endif

/**
 * @headerfile <idfxx/pwm>
 * @brief Starts PWM output on a GPIO pin.
 *
 * Configures the specified channel to output PWM on the given GPIO pin
 * using the provided timer's frequency and resolution.
 * An output that already uses the channel or the GPIO pin is stopped, and becomes inactive.
 * On the ESP32, a fade that was in progress when an output was stopped cannot be ended early. If
 * the channel still runs such a fade, this waits until the fade ends. This fails if the timer of
 * the fade is paused.
 *
 * @param gpio GPIO pin for the output.
 * @param tmr Configured timer to use. Must have been configured via timer::configure().
 * @param ch Channel slot to use.
 * @return The active output, or an error.
 *
 * @retval invalid_state Timer not configured. On the ESP32, also if the timer is paused, or if the
 *         channel still runs a fade whose timer is paused.
 * @retval invalid_arg GPIO not connected or invalid channel.
 *
 * @code
 * using namespace quanta::frequency_literals;
 *
 * auto tmr = idfxx::pwm::timer_0;
 * tmr.configure({.frequency = 5_kHz, .resolution_bits = 13});
 *
 * auto pwm = idfxx::pwm::try_start(idfxx::gpio_18, tmr, idfxx::pwm::channel::ch_0);
 * if (pwm) {
 *     pwm->try_set_duty(0.5f);
 * }
 * @endcode
 */
[[nodiscard]] result<output> try_start(idfxx::gpio gpio, const timer& tmr, enum channel ch);

/**
 * @headerfile <idfxx/pwm>
 * @brief Starts PWM output on a GPIO pin with custom configuration.
 *
 * @param gpio GPIO pin for the output.
 * @param tmr Configured timer to use. Must have been configured via timer::configure().
 * @param ch Channel slot to use.
 * @param cfg Output configuration.
 * @return The active output, or an error.
 *
 * @retval invalid_state Timer not configured. On the ESP32, also if the timer is paused, or if the
 *         channel still runs a fade whose timer is paused.
 * @retval invalid_arg GPIO not connected, invalid channel, or `cfg.duty` is NaN.
 */
[[nodiscard]] result<output>
try_start(idfxx::gpio gpio, const timer& tmr, enum channel ch, const output_config& cfg);

/**
 * @headerfile <idfxx/pwm>
 * @brief Starts PWM output with automatic timer and channel allocation.
 *
 * Finds a timer already configured with matching parameters, or allocates
 * and configures a new one. Then finds a free channel and starts PWM output.
 * If this fails, a timer that it configured is deconfigured again.
 * Only low-speed mode timers and channels are considered.
 * An output that already uses the GPIO pin is stopped, and becomes inactive.
 * `clk_source::auto_select` matches a timer with any clock source.
 * If no channel is free, an output that already uses the GPIO pin is replaced on its channel.
 * A paused timer is not reused.
 *
 * The timer stays configured after the output is destroyed. Call timer::deconfigure() on
 * output::timer() if another timer needs a different clock source.
 *
 * @param gpio GPIO pin for the output.
 * @param cfg Timer configuration (frequency, resolution, clock source).
 * @return The active output, or an error.
 *
 * @retval not_found No free timer or channel available.
 * @retval invalid_arg GPIO not connected or invalid configuration.
 * @retval invalid_state A new timer needs a different clock source than the configured timers.
 * @retval fail Requested frequency cannot be achieved.
 *
 * @code
 * using namespace quanta::frequency_literals;
 *
 * auto pwm = idfxx::pwm::try_start(idfxx::gpio_18, {.frequency = 5_kHz});
 * if (pwm) {
 *     pwm->try_set_duty(0.5f);
 * }
 * @endcode
 */
[[nodiscard]] result<output> try_start(idfxx::gpio gpio, const timer::config& cfg);

/**
 * @headerfile <idfxx/pwm>
 * @brief Starts PWM output with automatic allocation and custom output configuration.
 *
 * @param gpio GPIO pin for the output.
 * @param cfg Timer configuration (frequency, resolution, clock source).
 * @param out_cfg Output configuration (initial duty, hpoint, inversion, sleep mode).
 * @return The active output, or an error.
 *
 * @retval not_found No free timer or channel available.
 * @retval invalid_arg GPIO not connected, invalid configuration, or `out_cfg.duty` is NaN.
 * @retval invalid_state A new timer needs a different clock source than the configured timers.
 * @retval fail Requested frequency cannot be achieved.
 */
[[nodiscard]] result<output>
try_start(idfxx::gpio gpio, const timer::config& cfg, const output_config& out_cfg);

/**
 * @headerfile <idfxx/pwm>
 * @brief Returns true if the specified channel currently has an active output.
 *
 * @param ch Channel to check.
 * @param mode Speed mode group (defaults to low_speed).
 * @return True if the channel has an active output.
 */
[[nodiscard]] bool is_active(enum channel ch, enum speed_mode mode = speed_mode::low_speed);

/**
 * @headerfile <idfxx/pwm>
 * @brief Returns the timer associated with an active channel, if any.
 *
 * @param ch Channel to check.
 * @param mode Speed mode group (defaults to low_speed).
 * @return The timer bound to the channel, or std::nullopt if the channel is not active.
 */
[[nodiscard]] std::optional<timer>
get_timer(enum channel ch, enum speed_mode mode = speed_mode::low_speed);

/**
 * @headerfile <idfxx/pwm>
 * @brief Stops PWM output on a channel and sets it to an idle level.
 *
 * Stops the channel regardless of whether an output object owns it.
 * Any existing output for this channel will become inactive.
 *
 * @param ch Channel to stop.
 * @param mode Speed mode group (defaults to low_speed).
 * @param idle_level Output level after stopping. The GPIO keeps driving this level. If the output
 *                   is inverted, the level is inverted too.
 * @return Success, or an error.
 */
result<void> try_stop(
    enum channel ch,
    enum speed_mode mode = speed_mode::low_speed,
    idfxx::gpio::level idle_level = idfxx::gpio::level::low
);

// ======================================================================
// output (RAII, move-only)
// ======================================================================

/**
 * @headerfile <idfxx/pwm>
 * @brief An active PWM output binding a timer, channel, and GPIO pin.
 *
 * Represents a configured PWM output that is actively driving a GPIO pin
 * with a PWM signal. This type is non-copyable and move-only. A moved-from object must not be
 * used: any operation other than destruction or assignment is undefined behavior. The destructor
 * automatically stops the PWM output.
 *
 * Create via start() or try_start(), which accept either a timer::config
 * (for automatic timer and channel allocation) or an explicit timer and
 * channel.
 *
 * @code
 * using namespace quanta::frequency_literals;
 * using namespace std::chrono_literals;
 *
 * auto pwm = idfxx::pwm::start(idfxx::gpio_18, {.frequency = 5_kHz});
 * pwm.set_duty(0.5f);  // 50% duty
 *
 * // Fade to off over 1 second
 * idfxx::pwm::output::install_fade_service();
 * pwm.fade_to(0.0f, 1s);
 * @endcode
 */
class output {
public:
    /**
     * @brief Destroys the output, stopping PWM on the bound GPIO.
     *
     * The GPIO keeps driving an idle level. This is the level that stop() set, if the output is
     * stopped. Otherwise it is low, or high if the output is inverted.
     *
     * The GPIO stays an output. Before another device drives the same line, make the GPIO an input
     * with gpio::set_direction().
     */
    ~output();

    output(const output&) = delete;
    output& operator=(const output&) = delete;
    output(output&& other) noexcept;
    output& operator=(output&& other) noexcept;

    /**
     * @brief Returns the timer that was bound to this output.
     *
     * @note This output may no longer be driving the channel.
     */
    [[nodiscard]] class timer timer() const noexcept { return _timer; }

    /**
     * @brief Returns the channel slot that was bound to this output.
     *
     * @note This output may no longer be driving the channel.
     */
    [[nodiscard]] enum channel channel() const noexcept { return _channel; }

    /** @brief Returns true if the output is still actively driving the channel. */
    [[nodiscard]] bool is_active() const noexcept;

    /** @brief Returns the maximum duty ticks for the configured resolution. */
    [[nodiscard]] uint32_t max_ticks() const noexcept;

    /**
     * @brief Returns the current duty cycle as a ratio.
     *
     * @return Duty ratio in range [0.0, 1.0], or 0 if the output no longer drives the channel.
     */
    [[nodiscard]] float duty() const;

    /**
     * @brief Returns the current duty cycle in ticks.
     *
     * Returns the duty that was set last. After a fade starts, this is the target duty of the fade.
     *
     * @return Current duty ticks, or 0 if the output no longer drives the channel.
     */
    [[nodiscard]] uint32_t duty_ticks() const;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sets the PWM duty cycle as a ratio.
     *
     * Thread-safe. The new duty takes effect on the next PWM cycle. A fade in progress is stopped,
     * and its fade-end callback is not called. On the ESP32, a fade cannot be stopped, so this
     * waits until the fade ends. On the ESP32, this fails if the timer is paused.
     *
     * @param duty Duty ratio in range [0.0, 1.0]. A value outside this range is clamped to it.
     *             NaN is rejected.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void set_duty(float duty) { unwrap(try_set_duty(duty)); }
#endif

    /**
     * @brief Sets the PWM duty cycle as a ratio.
     *
     * Thread-safe. The new duty takes effect on the next PWM cycle. A fade in progress is stopped,
     * and its fade-end callback is not called. On the ESP32, a fade cannot be stopped, so this
     * waits until the fade ends. On the ESP32, this fails if the timer is paused.
     *
     * @param duty Duty ratio in range [0.0, 1.0]. A value outside this range is clamped to it.
     *             NaN is rejected.
     * @return Success, or an error.
     *
     * @retval invalid_state The output no longer drives the channel (see is_active()).
     * @retval invalid_arg @p duty is NaN.
     */
    [[nodiscard]] result<void> try_set_duty(float duty);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sets the PWM duty cycle in ticks.
     *
     * Thread-safe. A fade in progress is stopped, as set_duty() describes.
     *
     * @param duty Duty in ticks, in range [0, max_ticks()].
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void set_duty_ticks(uint32_t duty) { unwrap(try_set_duty_ticks(duty)); }

    /**
     * @brief Sets the PWM duty cycle in ticks with high point.
     *
     * Thread-safe. A fade in progress is stopped, as set_duty() describes.
     *
     * @param duty Duty in ticks, in range [0, max_ticks()].
     * @param hpoint High point in the PWM cycle, in ticks, in range [0, max_ticks()).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error with `idfxx::errc::invalid_arg` if @p duty or @p hpoint is
     *         out of range.
     * @throws std::system_error on other failures.
     */
    void set_duty_ticks(uint32_t duty, uint32_t hpoint) {
        unwrap(try_set_duty_ticks(duty, hpoint));
    }
#endif

    /**
     * @brief Sets the PWM duty cycle in ticks.
     *
     * Thread-safe. A fade in progress is stopped, as set_duty() describes.
     *
     * @param duty Duty in ticks, in range [0, max_ticks()].
     * @return Success, or an error.
     *
     * @retval invalid_state The output no longer drives the channel (see is_active()).
     * @retval invalid_arg @p duty is out of range.
     */
    [[nodiscard]] result<void> try_set_duty_ticks(uint32_t duty);

    /**
     * @brief Sets the PWM duty cycle in ticks with high point.
     *
     * Thread-safe. A fade in progress is stopped, as set_duty() describes.
     *
     * @param duty Duty in ticks, in range [0, max_ticks()].
     * @param hpoint High point in the PWM cycle, in ticks, in range [0, max_ticks()).
     * @return Success, or an error.
     *
     * @retval invalid_state The output no longer drives the channel (see is_active()).
     * @retval invalid_arg @p duty or @p hpoint is out of range.
     */
    [[nodiscard]] result<void> try_set_duty_ticks(uint32_t duty, uint32_t hpoint);

    /**
     * @brief Returns the current pulse width as a duration.
     *
     * @return Current pulse width in nanoseconds.
     */
    [[nodiscard]] std::chrono::nanoseconds pulse_width() const;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sets the PWM duty cycle as a pulse width duration.
     *
     * Thread-safe. A fade in progress is stopped, as set_duty() describes.
     *
     * @tparam Rep Duration representation type.
     * @tparam Period Duration period type.
     * @param width Pulse width duration. A negative width is treated as zero. A width longer than
     *              the PWM period is clamped to the period.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     *
     * @code
     * using namespace std::chrono_literals;
     * pwm.set_pulse_width(1500us);  // 1.5 ms pulse width
     * @endcode
     */
    template<typename Rep, typename Period>
    void set_pulse_width(const std::chrono::duration<Rep, Period>& width) {
        unwrap(try_set_pulse_width(width));
    }
#endif

    /**
     * @brief Sets the PWM duty cycle as a pulse width duration.
     *
     * Thread-safe. A fade in progress is stopped, as set_duty() describes.
     *
     * @tparam Rep Duration representation type.
     * @tparam Period Duration period type.
     * @param width Pulse width duration. A negative width is treated as zero. A width longer than
     *              the PWM period is clamped to the period.
     * @return Success, or an error.
     *
     * @retval invalid_state Timer not configured, or the output no longer drives the channel (see
     *         is_active()).
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void>
    try_set_pulse_width(const std::chrono::duration<Rep, Period>& width) {
        return _try_set_pulse_width(
            idfxx::chrono::detail::saturating_ceil<std::chrono::nanoseconds>(width)
        );
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Fades to a target duty ratio over the specified duration.
     *
     * Requires the fade service to be installed via install_fade_service().
     *
     * Thread-safe. The fade starts from the current duty. It replaces a fade in progress, whose
     * fade-end callback is not called. On the ESP32, a fade cannot be stopped, so this first waits
     * until the fade in progress ends. On the ESP32, this fails if the timer is paused.
     *
     * @tparam Rep Duration representation type.
     * @tparam Period Duration period type.
     * @param target Duty ratio in range [0.0, 1.0]. A value outside this range is clamped to it.
     *               NaN is rejected.
     * @param duration Fade duration, rounded up to whole milliseconds. A negative duration is
     *                 treated as zero. A duration longer than the driver supports is clamped to
     *                 the longest duration that it supports.
     * @param mode Whether to block until the fade ends (see fade_mode).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    template<typename Rep, typename Period>
    void fade_to(
        float target,
        const std::chrono::duration<Rep, Period>& duration,
        enum fade_mode mode = fade_mode::no_wait
    ) {
        unwrap(try_fade_to(target, duration, mode));
    }
#endif

    /**
     * @brief Fades to a target duty ratio over the specified duration.
     *
     * Requires the fade service to be installed via install_fade_service().
     *
     * Thread-safe. The fade starts from the current duty. It replaces a fade in progress, whose
     * fade-end callback is not called. On the ESP32, a fade cannot be stopped, so this first waits
     * until the fade in progress ends. On the ESP32, this fails if the timer is paused.
     *
     * @tparam Rep Duration representation type.
     * @tparam Period Duration period type.
     * @param target Duty ratio in range [0.0, 1.0]. A value outside this range is clamped to it.
     *               NaN is rejected.
     * @param duration Fade duration, rounded up to whole milliseconds. A negative duration is
     *                 treated as zero. A duration longer than the driver supports is clamped to
     *                 the longest duration that it supports.
     * @param mode Whether to block until the fade ends (see fade_mode).
     * @return Success, or an error.
     *
     * @retval invalid_state The output no longer drives the channel (see is_active()).
     * @retval fail Fade service not installed.
     * @retval invalid_arg Invalid parameters, or @p target is NaN.
     * @retval operation_canceled The fade was stopped before its end (`std::errc`, only with
     *         `fade_mode::wait_done`).
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_fade_to(
        float target,
        const std::chrono::duration<Rep, Period>& duration,
        enum fade_mode mode = fade_mode::no_wait
    ) {
        if (std::isnan(target)) {
            return error(errc::invalid_arg);
        }
        return _try_fade_to_duty(
            static_cast<uint32_t>(std::clamp(target, 0.0f, 1.0f) * static_cast<float>(max_ticks())),
            idfxx::chrono::detail::saturating_ceil<std::chrono::milliseconds>(duration),
            mode
        );
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Fades to a target duty in ticks over the specified duration.
     *
     * Requires the fade service to be installed via install_fade_service().
     *
     * Thread-safe. The fade starts from the current duty. It replaces a fade in progress, whose
     * fade-end callback is not called. On the ESP32, a fade cannot be stopped, so this first waits
     * until the fade in progress ends. On the ESP32, this fails if the timer is paused.
     *
     * @tparam Rep Duration representation type.
     * @tparam Period Duration period type.
     * @param target_duty Duty in ticks, in range [0, max_ticks()].
     * @param duration Fade duration, rounded up to whole milliseconds. A negative duration is
     *                 treated as zero. A duration longer than the driver supports is clamped to
     *                 the longest duration that it supports.
     * @param mode Whether to block until the fade ends (see fade_mode).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    template<typename Rep, typename Period>
    void fade_to_duty_ticks(
        uint32_t target_duty,
        const std::chrono::duration<Rep, Period>& duration,
        enum fade_mode mode = fade_mode::no_wait
    ) {
        unwrap(try_fade_to_duty_ticks(target_duty, duration, mode));
    }
#endif

    /**
     * @brief Fades to a target duty in ticks over the specified duration.
     *
     * Requires the fade service to be installed via install_fade_service().
     *
     * Thread-safe. The fade starts from the current duty. It replaces a fade in progress, whose
     * fade-end callback is not called. On the ESP32, a fade cannot be stopped, so this first waits
     * until the fade in progress ends. On the ESP32, this fails if the timer is paused.
     *
     * @tparam Rep Duration representation type.
     * @tparam Period Duration period type.
     * @param target_duty Duty in ticks, in range [0, max_ticks()].
     * @param duration Fade duration, rounded up to whole milliseconds. A negative duration is
     *                 treated as zero. A duration longer than the driver supports is clamped to
     *                 the longest duration that it supports.
     * @param mode Whether to block until the fade ends (see fade_mode).
     * @return Success, or an error.
     *
     * @retval invalid_state The output no longer drives the channel (see is_active()).
     * @retval fail Fade service not installed.
     * @retval invalid_arg Invalid parameters.
     * @retval operation_canceled The fade was stopped before its end (`std::errc`, only with
     *         `fade_mode::wait_done`).
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_fade_to_duty_ticks(
        uint32_t target_duty,
        const std::chrono::duration<Rep, Period>& duration,
        enum fade_mode mode = fade_mode::no_wait
    ) {
        return _try_fade_to_duty(
            target_duty,
            idfxx::chrono::detail::saturating_ceil<std::chrono::milliseconds>(duration),
            mode
        );
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Fades to a target pulse width over the specified duration.
     *
     * Requires the fade service to be installed via install_fade_service().
     *
     * Thread-safe. The fade starts from the current duty. It replaces a fade in progress, whose
     * fade-end callback is not called. On the ESP32, a fade cannot be stopped, so this first waits
     * until the fade in progress ends. On the ESP32, this fails if the timer is paused.
     *
     * @tparam Rep1 Target width representation type.
     * @tparam Period1 Target width period type.
     * @tparam Rep2 Duration representation type.
     * @tparam Period2 Duration period type.
     * @param target_width Target pulse width. A negative width is treated as zero. A width longer
     *                     than the PWM period is clamped to the period.
     * @param duration Fade duration, rounded up to whole milliseconds. A negative duration is
     *                 treated as zero. A duration longer than the driver supports is clamped to
     *                 the longest duration that it supports.
     * @param mode Whether to block until the fade ends (see fade_mode).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    template<typename Rep1, typename Period1, typename Rep2, typename Period2>
    void fade_to_pulse_width(
        const std::chrono::duration<Rep1, Period1>& target_width,
        const std::chrono::duration<Rep2, Period2>& duration,
        enum fade_mode mode = fade_mode::no_wait
    ) {
        unwrap(try_fade_to_pulse_width(target_width, duration, mode));
    }
#endif

    /**
     * @brief Fades to a target pulse width over the specified duration.
     *
     * Requires the fade service to be installed via install_fade_service().
     *
     * Thread-safe. The fade starts from the current duty. It replaces a fade in progress, whose
     * fade-end callback is not called. On the ESP32, a fade cannot be stopped, so this first waits
     * until the fade in progress ends. On the ESP32, this fails if the timer is paused.
     *
     * @tparam Rep1 Target width representation type.
     * @tparam Period1 Target width period type.
     * @tparam Rep2 Duration representation type.
     * @tparam Period2 Duration period type.
     * @param target_width Target pulse width. A negative width is treated as zero. A width longer
     *                     than the PWM period is clamped to the period.
     * @param duration Fade duration, rounded up to whole milliseconds. A negative duration is
     *                 treated as zero. A duration longer than the driver supports is clamped to
     *                 the longest duration that it supports.
     * @param mode Whether to block until the fade ends (see fade_mode).
     * @return Success, or an error.
     *
     * @retval invalid_state The output no longer drives the channel (see is_active()).
     * @retval fail Fade service not installed.
     * @retval invalid_arg Invalid parameters.
     * @retval operation_canceled The fade was stopped before its end (`std::errc`, only with
     *         `fade_mode::wait_done`).
     */
    template<typename Rep1, typename Period1, typename Rep2, typename Period2>
    [[nodiscard]] result<void> try_fade_to_pulse_width(
        const std::chrono::duration<Rep1, Period1>& target_width,
        const std::chrono::duration<Rep2, Period2>& duration,
        enum fade_mode mode = fade_mode::no_wait
    ) {
        return _try_fade_to_pulse_width(
            idfxx::chrono::detail::saturating_ceil<std::chrono::nanoseconds>(target_width),
            idfxx::chrono::detail::saturating_ceil<std::chrono::milliseconds>(duration),
            mode
        );
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Starts a fade to a target duty in ticks with step control.
     *
     * Requires the fade service to be installed via install_fade_service().
     *
     * Thread-safe. The fade starts from the current duty. It replaces a fade in progress, whose
     * fade-end callback is not called. On the ESP32, a fade cannot be stopped, so this first waits
     * until the fade in progress ends. On the ESP32, this fails if the timer is paused.
     *
     * @param target_duty Duty in ticks, in range [0, max_ticks()].
     * @param scale Duty change per step, in ticks, in range [1, 1023].
     * @param cycle_num Number of PWM cycles per step, in range [1, 1023].
     * @param mode Whether to block until the fade ends (see fade_mode).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void fade_with_step(
        uint32_t target_duty,
        uint32_t scale,
        uint32_t cycle_num,
        enum fade_mode mode = fade_mode::no_wait
    ) {
        unwrap(try_fade_with_step(target_duty, scale, cycle_num, mode));
    }
#endif

    /**
     * @brief Starts a fade to the target duty with step control.
     *
     * Requires the fade service to be installed via install_fade_service().
     *
     * Thread-safe. The fade starts from the current duty. It replaces a fade in progress, whose
     * fade-end callback is not called. On the ESP32, a fade cannot be stopped, so this first waits
     * until the fade in progress ends. On the ESP32, this fails if the timer is paused.
     *
     * @param target_duty Target duty in ticks, in range [0, max_ticks()].
     * @param scale Duty change per step, in ticks, in range [1, 1023].
     * @param cycle_num Number of PWM cycles per step, in range [1, 1023].
     * @param mode Whether to block until the fade ends (see fade_mode).
     * @return Success, or an error.
     *
     * @retval invalid_state The output no longer drives the channel (see is_active()).
     * @retval fail Fade service not installed.
     * @retval invalid_arg Invalid parameters.
     * @retval operation_canceled The fade was stopped before its end (`std::errc`, only with
     *         `fade_mode::wait_done`).
     */
    [[nodiscard]] result<void> try_fade_with_step(
        uint32_t target_duty,
        uint32_t scale,
        uint32_t cycle_num,
        enum fade_mode mode = fade_mode::no_wait
    );

#if SOC_LEDC_GAMMA_CURVE_FADE_SUPPORTED
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Configures and starts a multi-step fade sequence.
     *
     * Each step in the sequence defines a direction, scale, cycle count, and
     * step count for one hardware fade range. Requires the fade service to be
     * installed via install_fade_service().
     *
     * Thread-safe. The sequence replaces a fade in progress, whose fade-end callback is not called.
     * This first waits for three PWM periods, so that the hardware has ended every earlier change
     * of the duty. This fails if the timer is paused.
     *
     * The duty must stay in range [0, max_ticks()] during the whole sequence. If the timer has the
     * widest resolution of the target, the duty must stay below max_ticks().
     *
     * @param start_duty Starting duty in ticks.
     * @param steps Fade steps to execute. The cycle count, scale and step count of a step are at
     *              most 1023.
     * @param mode Whether to block until the sequence ends (see fade_mode).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void multi_fade(
        uint32_t start_duty,
        std::span<const fade_param> steps,
        enum fade_mode mode = fade_mode::no_wait
    ) {
        unwrap(try_multi_fade(start_duty, steps, mode));
    }
#endif

    /**
     * @brief Configures and starts a multi-step fade sequence.
     *
     * Each step in the sequence defines a direction, scale, cycle count, and
     * step count for one hardware fade range. Requires the fade service to be
     * installed via install_fade_service().
     *
     * Thread-safe. The sequence replaces a fade in progress, whose fade-end callback is not called.
     * This first waits for three PWM periods, so that the hardware has ended every earlier change
     * of the duty. This fails if the timer is paused.
     *
     * The duty must stay in range [0, max_ticks()] during the whole sequence. If the timer has the
     * widest resolution of the target, the duty must stay below max_ticks().
     *
     * @param start_duty Starting duty in ticks.
     * @param steps Fade steps to execute. The cycle count, scale and step count of a step are at
     *              most 1023.
     * @param mode Whether to block until the sequence ends (see fade_mode).
     * @return Success, or an error.
     *
     * @retval invalid_state The output no longer drives the channel (see is_active()), or the timer
     *         is paused.
     * @retval fail Fade service not installed.
     * @retval invalid_arg Invalid parameters, or the duty leaves its range.
     * @retval operation_canceled The fade was stopped before its end (`std::errc`, only with
     *         `fade_mode::wait_done`).
     */
    [[nodiscard]] result<void> try_multi_fade(
        uint32_t start_duty,
        std::span<const fade_param> steps,
        enum fade_mode mode = fade_mode::no_wait
    );

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Reads the fade parameters for a specific range index.
     *
     * Returns the parameters stored in gamma RAM for the given range.
     *
     * @param range Range index (0 to SOC_LEDC_GAMMA_CURVE_FADE_RANGE_MAX-1).
     * @return The fade parameters for the range.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] fade_param read_fade_param(uint32_t range) const {
        return unwrap(try_read_fade_param(range));
    }
#endif

    /**
     * @brief Reads the fade parameters for a specific range index.
     *
     * Returns the parameters stored in gamma RAM for the given range.
     *
     * @param range Range index (0 to SOC_LEDC_GAMMA_CURVE_FADE_RANGE_MAX-1).
     * @return The fade parameters for the range, or an error.
     */
    [[nodiscard]] result<fade_param> try_read_fade_param(uint32_t range) const;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Fills a fade parameter list for a gamma-corrected multi-fade.
     *
     * Computes the fade parameters needed to transition from start_duty to
     * end_duty using the given gamma correction function. The result can be
     * passed to multi_fade().
     *
     * @param start_duty Starting duty (non-gamma-corrected) [0, 2^duty_resolution].
     * @param end_duty Ending duty (non-gamma-corrected) [0, 2^duty_resolution].
     * @param linear_phases Number of linear segments (1 to SOC_LEDC_GAMMA_CURVE_FADE_RANGE_MAX).
     * @param max_fade_time Maximum fade duration, rounded up to whole milliseconds. A negative
     *                      duration is treated as zero. A duration longer than the driver
     *                      supports is clamped to the longest duration that it supports.
     * @param gamma_correction Gamma correction function mapping duty to corrected duty.
     *
     * @return Vector of fade parameters.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] std::vector<fade_param> fill_multi_fade_params(
        uint32_t start_duty,
        uint32_t end_duty,
        uint32_t linear_phases,
        const std::chrono::duration<Rep, Period>& max_fade_time,
        uint32_t (*gamma_correction)(uint32_t)
    ) {
        return unwrap(try_fill_multi_fade_params(
            start_duty, end_duty, linear_phases, max_fade_time, gamma_correction
        ));
    }
#endif

    /**
     * @brief Fills a fade parameter list for a gamma-corrected multi-fade.
     *
     * Computes the fade parameters needed to transition from start_duty to
     * end_duty using the given gamma correction function. The result can be
     * passed to multi_fade().
     *
     * @param start_duty Starting duty (non-gamma-corrected) [0, 2^duty_resolution].
     * @param end_duty Ending duty (non-gamma-corrected) [0, 2^duty_resolution].
     * @param linear_phases Number of linear segments (1 to SOC_LEDC_GAMMA_CURVE_FADE_RANGE_MAX).
     * @param max_fade_time Maximum fade duration, rounded up to whole milliseconds. A negative
     *                      duration is treated as zero. A duration longer than the driver
     *                      supports is clamped to the longest duration that it supports.
     * @param gamma_correction Gamma correction function mapping duty to corrected duty.
     *
     * @return Vector of fade parameters, or an error.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<std::vector<fade_param>> try_fill_multi_fade_params(
        uint32_t start_duty,
        uint32_t end_duty,
        uint32_t linear_phases,
        const std::chrono::duration<Rep, Period>& max_fade_time,
        uint32_t (*gamma_correction)(uint32_t)
    ) {
        return _try_fill_multi_fade_params(
            start_duty,
            end_duty,
            linear_phases,
            idfxx::chrono::detail::saturating_ceil<std::chrono::milliseconds>(max_fade_time),
            gamma_correction
        );
    }
#endif // SOC_LEDC_GAMMA_CURVE_FADE_SUPPORTED

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Registers a callback for fade-end events.
     *
     * The callback is called once for each fade that reaches its end. It is not called for a fade
     * that is stopped before its end. The callback replaces the previous callback of this output.
     * It is unregistered when the output is destroyed or released, or no longer drives the channel.
     *
     * The callback runs in a task that all PWM outputs share, a short time after the end of the
     * fade. If the fade ends during a write to flash, the callback runs after the write. A function
     * that waits for the fade with fade_mode::wait_done can return before the callback runs. A
     * change of the duty, a new fade or fade_stop() after the end of the fade does not prevent the
     * call.
     *
     * The callback can block, and it can use, release or destroy any output. While it runs, no
     * other fade-end callback runs. It must not throw.
     *
     * A callback that starts another fade can start the output again after stop(), if it was
     * already called. To prevent this, register an empty callback before the call of stop().
     *
     * Destroying or releasing the output, and registering another callback, wait until a call of
     * the callback that is in progress returns. Do not hold a lock that the callback needs during
     * these operations. They do not wait if the callback itself calls them. They also do not wait
     * for a callback that assigned another output to its own output.
     *
     * The first registration creates the task, which then runs until the device restarts. Its stack
     * size and priority are set with `CONFIG_IDFXX_PWM_CALLBACK_TASK_STACK_SIZE` and
     * `CONFIG_IDFXX_PWM_CALLBACK_TASK_PRIORITY`.
     *
     * @param callback Fade-end callback. An empty callback removes the registered one.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void register_fade_end_callback(std::move_only_function<void()> callback) {
        unwrap(try_register_fade_end_callback(std::move(callback)));
    }
#endif

    /**
     * @brief Registers a callback for fade-end events.
     *
     * The callback is called once for each fade that reaches its end. It is not called for a fade
     * that is stopped before its end. The callback replaces the previous callback of this output.
     * It is unregistered when the output is destroyed or released, or no longer drives the channel.
     *
     * The callback runs in a task that all PWM outputs share, a short time after the end of the
     * fade. If the fade ends during a write to flash, the callback runs after the write. A function
     * that waits for the fade with fade_mode::wait_done can return before the callback runs. A
     * change of the duty, a new fade or fade_stop() after the end of the fade does not prevent the
     * call.
     *
     * The callback can block, and it can use, release or destroy any output. While it runs, no
     * other fade-end callback runs. It must not throw.
     *
     * A callback that starts another fade can start the output again after stop(), if it was
     * already called. To prevent this, register an empty callback before the call of stop().
     *
     * Destroying or releasing the output, and registering another callback, wait until a call of
     * the callback that is in progress returns. Do not hold a lock that the callback needs during
     * these operations. They do not wait if the callback itself calls them. They also do not wait
     * for a callback that assigned another output to its own output.
     *
     * The first registration creates the task, which then runs until the device restarts. Its stack
     * size and priority are set with `CONFIG_IDFXX_PWM_CALLBACK_TASK_STACK_SIZE` and
     * `CONFIG_IDFXX_PWM_CALLBACK_TASK_PRIORITY`.
     *
     * @param callback Fade-end callback. An empty callback removes the registered one.
     * @return Success, or an error.
     * @retval fail Fade service not installed.
     */
    [[nodiscard]] result<void>
    try_register_fade_end_callback(std::move_only_function<void()> callback);

#if SOC_LEDC_SUPPORT_FADE_STOP
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Stops an in-progress fade operation.
     *
     * The output keeps the duty that the fade reached. The duty is guaranteed to be fixed within
     * one PWM cycle after return. The fade-end callback is not called. This has no effect if no
     * fade is in progress.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void fade_stop() { unwrap(try_fade_stop()); }
#endif

    /**
     * @brief Stops an in-progress fade operation.
     *
     * The output keeps the duty that the fade reached. The duty is guaranteed to be fixed within
     * one PWM cycle after return. The fade-end callback is not called. This has no effect if no
     * fade is in progress.
     *
     * @return Success, or an error.
     */
    result<void> try_fade_stop();
#endif

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Installs the PWM fade service.
     *
     * Must be called before using any fade operations, and after a timer was configured. This is a
     * global service shared by all PWM channels.
     *
     * @param levels Interrupt priority levels to accept.
     * @param flags Behavioral flags.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    static void install_fade_service(
        idfxx::intr_levels levels = intr_level_lowmed,
        idfxx::flags<intr_flag> flags = {}
    ) {
        unwrap(try_install_fade_service(levels, flags));
    }
#endif

    /**
     * @brief Installs the PWM fade service.
     *
     * Must be called before using any fade operations, and after a timer was configured. This is a
     * global service shared by all PWM channels.
     *
     * @param levels Interrupt priority levels to accept.
     * @param flags Behavioral flags.
     * @return Success, or an error.
     *
     * @retval invalid_state Fade service already installed, or no timer was configured yet.
     */
    [[nodiscard]] static result<void> try_install_fade_service(
        idfxx::intr_levels levels = intr_level_lowmed,
        idfxx::flags<intr_flag> flags = {}
    );

    /**
     * @brief Uninstalls the PWM fade service.
     *
     * Fades in progress are stopped, and their fade-end callbacks are not called.
     *
     * On the ESP32, a fade cannot be stopped, so this waits until all fades end. A fade does not
     * end while its timer is paused.
     */
    static void uninstall_fade_service();

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Stops PWM output and sets the GPIO to an idle level.
     *
     * The GPIO keeps driving this level when the output is destroyed. The next change of the duty
     * starts the output again. A fade in progress is stopped, and its fade-end callback is not
     * called. On the ESP32, the GPIO gets the idle level, but the fade runs until its end.
     *
     * @param idle_level Output level after stopping. If the output is inverted, the level is
     *                   inverted too.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    void stop(idfxx::gpio::level idle_level = idfxx::gpio::level::low) {
        unwrap(try_stop(idle_level));
    }
#endif

    /**
     * @brief Stops PWM output and sets the GPIO to an idle level.
     *
     * The GPIO keeps driving this level when the output is destroyed. The next change of the duty
     * starts the output again. A fade in progress is stopped, and its fade-end callback is not
     * called. On the ESP32, the GPIO gets the idle level, but the fade runs until its end.
     *
     * @param idle_level Output level after stopping. If the output is inverted, the level is
     *                   inverted too.
     * @return Success, or an error.
     */
    result<void> try_stop(idfxx::gpio::level idle_level = idfxx::gpio::level::low);

    /**
     * @brief Releases ownership of the channel without stopping the PWM output.
     *
     * After calling release(), the PWM signal continues running and the
     * destructor will not stop it. Use the free function stop() to later
     * stop the channel.
     *
     * @return The channel that was released.
     */
    enum channel release() noexcept;

private:
    friend result<output>
    try_start(idfxx::gpio gpio, const class timer& tmr, enum channel ch, const output_config& cfg);
    friend result<output> try_start(idfxx::gpio, const timer::config&, const output_config&);

    [[nodiscard]] static result<output>
    _make(idfxx::gpio gpio, const class timer& tmr, enum channel ch, const output_config& cfg);

    explicit output(class timer tmr, enum channel ch, uint32_t gen) noexcept;

    [[nodiscard]] result<void> _try_set_pulse_width(std::chrono::nanoseconds width);

    [[nodiscard]] result<void> _try_fade_to_pulse_width(
        std::chrono::nanoseconds target_width,
        std::chrono::milliseconds duration,
        enum fade_mode mode
    );

    [[nodiscard]] result<void> _try_fade_to_duty(
        uint32_t target_duty,
        std::chrono::milliseconds duration,
        enum fade_mode mode
    );

#if SOC_LEDC_GAMMA_CURVE_FADE_SUPPORTED
    [[nodiscard]] result<std::vector<fade_param>> _try_fill_multi_fade_params(
        uint32_t start_duty,
        uint32_t end_duty,
        uint32_t linear_phases,
        std::chrono::milliseconds max_fade_time,
        uint32_t (*gamma_correction)(uint32_t)
    );
#endif

    void _delete() noexcept;

    class timer _timer;
    enum channel _channel;
    std::optional<uint32_t> _gen;
    std::shared_ptr<detail::callback_mutex> _callback_mutex;
    std::shared_ptr<detail::fade_callback> _fade_cb;
};

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
inline output start(idfxx::gpio gpio, const timer& tmr, enum channel ch) {
    return unwrap(try_start(gpio, tmr, ch));
}
inline output start(idfxx::gpio gpio, const timer& tmr, enum channel ch, const output_config& cfg) {
    return unwrap(try_start(gpio, tmr, ch, cfg));
}
inline output start(idfxx::gpio gpio, const timer::config& cfg) {
    return unwrap(try_start(gpio, cfg));
}
inline output start(idfxx::gpio gpio, const timer::config& cfg, const output_config& out_cfg) {
    return unwrap(try_start(gpio, cfg, out_cfg));
}
inline void stop(enum channel ch, enum speed_mode mode, idfxx::gpio::level idle_level) {
    unwrap(try_stop(ch, mode, idle_level));
}
#endif

} // namespace idfxx::pwm

/** @} */ // end of idfxx_pwm

namespace idfxx {

/**
 * @headerfile <idfxx/pwm>
 * @brief Returns a string representation of a PWM timer.
 *
 * @param t The timer to convert.
 * @return A string like "PWM_TIMER_0" or "PWM_HS_TIMER_2".
 */
[[nodiscard]] inline std::string to_string(const pwm::timer& t) {
    std::string s;
#if SOC_LEDC_SUPPORT_HS_MODE
    if (t.speed_mode() == pwm::speed_mode::high_speed) {
        s = "PWM_HS_TIMER_";
    } else {
        s = "PWM_TIMER_";
    }
#else
    s = "PWM_TIMER_";
#endif
    s += std::to_string(t.num());
    return s;
}

/**
 * @headerfile <idfxx/pwm>
 * @brief Returns a string representation of a PWM channel.
 *
 * @param ch The channel to convert.
 * @return A string like "PWM_CH_0".
 */
[[nodiscard]] inline std::string to_string(pwm::channel ch) {
    return "PWM_CH_" + std::to_string(std::to_underlying(ch));
}

/**
 * @headerfile <idfxx/pwm>
 * @brief Returns a string representation of a PWM speed mode.
 *
 * @param m The speed mode to convert.
 * @return "low_speed" or "high_speed".
 */
[[nodiscard]] inline std::string to_string(pwm::speed_mode m) {
    switch (m) {
    case pwm::speed_mode::low_speed:
        return "low_speed";
#if SOC_LEDC_SUPPORT_HS_MODE
    case pwm::speed_mode::high_speed:
        return "high_speed";
#endif
    default:
        return "unknown(" + std::to_string(std::to_underlying(m)) + ")";
    }
}

} // namespace idfxx

#ifdef CONFIG_IDFXX_STD_FORMAT
/** @cond INTERNAL */
#include <format>
namespace std {
template<>
struct formatter<idfxx::pwm::timer> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(const idfxx::pwm::timer& t, FormatContext& ctx) const {
        auto s = idfxx::to_string(t);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
template<>
struct formatter<idfxx::pwm::channel> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::pwm::channel ch, FormatContext& ctx) const {
        auto s = idfxx::to_string(ch);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
template<>
struct formatter<idfxx::pwm::speed_mode> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::pwm::speed_mode m, FormatContext& ctx) const {
        auto s = idfxx::to_string(m);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
} // namespace std
/** @endcond */
#endif // CONFIG_IDFXX_STD_FORMAT

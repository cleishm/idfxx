// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/button>
 * @file button.hpp
 * @brief GPIO push-button driver with debounce and event detection.
 *
 * @defgroup idfxx_button Button Component
 * @brief GPIO push-button input with debounce, click, long press, and autorepeat support.
 *
 * Provides push-button input handling with configurable debounce, click detection,
 * long press detection, and autorepeat. Supports both polling and interrupt-driven modes.
 *
 * Depends on @ref idfxx_core for error handling and @ref idfxx_gpio for pin management.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/error>
#include <idfxx/gpio>
#include <idfxx/required>

#include <chrono>
#include <functional>

namespace idfxx {

/**
 * @headerfile <idfxx/button>
 * @brief GPIO push-button with debounce, click, long press, and autorepeat support.
 *
 * Handles push-button input events including press, release, click, long press,
 * and autorepeat. Delivers events via a callback configured at construction time.
 *
 * This type is non-copyable and move-only.
 */
class button {
public:
    /**
     * @headerfile <idfxx/button>
     * @brief Button detection mode.
     *
     * Interrupt mode requires the GPIO ISR service to be installed first. If it is
     * installed with `intr_flag::iram`, enable CONFIG_GPIO_CTRL_FUNC_IN_IRAM so the
     * button's interrupt handler stays IRAM-safe.
     *
     * In both modes, the button reads the pin when it is made. If the pin is already at
     * `pressed_level`, the button reports `pressed` and then the other events of the press.
     * The callback can receive `pressed` before `make()` or the constructor returns.
     */
    enum class mode : int {
        poll = 0,      ///< Periodic timer polling (default)
        interrupt = 1, ///< GPIO interrupt with debounce timer
    };

    /**
     * @headerfile <idfxx/button>
     * @brief Button event type.
     *
     * When autorepeat is disabled, the event sequence for a short press is:
     *   pressed -> released -> clicked
     * and for a long press:
     *   pressed -> long_press -> released
     * and, when extended_press_time is set (non-zero), for a press held beyond it:
     *   pressed -> long_press -> extended_press -> released
     *
     * When autorepeat is enabled, long and extended press detection are disabled. Instead,
     * holding the button generates repeated clicked events:
     *   pressed -> clicked -> clicked -> ... -> released
     */
    enum class event_type : int {
        pressed = 0,        ///< Button pressed
        released = 1,       ///< Button released
        clicked = 2,        ///< Short press completed (pressed then released)
        long_press = 3,     ///< Button held beyond long-press threshold
        extended_press = 4, ///< Button held beyond extended-press threshold
    };

    /**
     * @headerfile <idfxx/button>
     * @brief Button configuration.
     *
     * Every field other than pin and callback has a sensible default.
     *
     * @code
     * idfxx::button btn({
     *     .pin = idfxx::gpio_4,
     *     .callback = [](idfxx::button::event_type ev) {
     *         if (ev == idfxx::button::event_type::clicked) {
     *             // handle click
     *         }
     *     },
     * });
     * @endcode
     */
    struct config {
        /// GPIO pin
        idfxx::required<idfxx::gpio> pin;
        /// Detection mode
        enum mode mode = mode::poll;
        /// GPIO level when pressed
        gpio::level pressed_level = gpio::level::low;
        /// Use the internal pull resistor of the pin: pull-up if pressed_level is low, pull-down if
        /// it is high. If false, the pull mode of the pin does not change.
        bool internal_pull = true;
        /// Enable autorepeat (disables long press)
        bool autorepeat = false;
        /// Debounce dead time
        std::chrono::microseconds dead_time{std::chrono::milliseconds{50}};
        /// Long press threshold
        std::chrono::microseconds long_press_time{std::chrono::milliseconds{1000}};
        /// Extended press threshold
        std::chrono::microseconds extended_press_time{0};
        /// Autorepeat start delay
        std::chrono::microseconds autorepeat_timeout{std::chrono::milliseconds{500}};
        /// Autorepeat repeat interval
        std::chrono::microseconds autorepeat_interval{std::chrono::milliseconds{250}};
        /// Polling interval
        std::chrono::microseconds poll_interval{std::chrono::milliseconds{10}};
        /**
         * @brief Event callback.
         *
         * When exceptions are enabled, an exception thrown by the callback is
         * logged and otherwise ignored, and the button keeps reporting events.
         */
        idfxx::required<std::move_only_function<void(event_type)>> callback;
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a button and begins monitoring.
     *
     * @param cfg Button configuration.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     * @throws std::system_error with errc::invalid_arg if pin is not connected, callback is empty,
     * or extended_press_time is set but not beyond long_press_time.
     */
    [[nodiscard]] explicit button(config cfg);
#endif

    /**
     * @brief Creates a button and begins monitoring.
     *
     * @param cfg Button configuration.
     * @return The new button, or an error.
     * @retval invalid_arg pin is not connected, callback is empty, or extended_press_time is set
     * but not beyond long_press_time.
     */
    [[nodiscard]] static result<button> make(config cfg);

    /**
     * @brief Destroys the button.
     *
     * Stops monitoring and releases resources. If the event callback is running,
     * waits for it to return. The event callback can destroy its own button. In
     * that case, the destructor does not wait, and the callback and its captures
     * stay valid until the callback returns.
     */
    ~button();

    button(const button&) = delete;
    button& operator=(const button&) = delete;
    button(button&& other) noexcept;
    button& operator=(button&& other) noexcept;

private:
    explicit button(void* ctx);

    void _delete() noexcept;

    void* _context = nullptr;
};

} // namespace idfxx

/** @} */ // end of idfxx_button

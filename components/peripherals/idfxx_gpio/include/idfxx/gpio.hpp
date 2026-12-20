// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/gpio>
 * @file gpio.hpp
 * @brief GPIO pin management class.
 *
 * @defgroup idfxx_gpio GPIO Component
 * @brief Type-safe GPIO pin management for ESP32.
 *
 * Provides type-safe GPIO pin management with compile-time validation
 * and ISR handler management supporting multiple handlers per pin.
 *
 * Depends on @ref idfxx_core for error handling.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/error>
#include <idfxx/flags>
#include <idfxx/intr_alloc>

#include <esp_idf_version.h>
#include <functional>
#include <hal/gpio_types.h>
#include <soc/gpio_num.h>
#include <soc/soc_caps.h>
#include <string>
#include <utility>

namespace idfxx {

/** @cond INTERNAL */
template<int N>
struct gpio_constant;
/** @endcond */

/**
 * @headerfile <idfxx/gpio>
 * @brief A GPIO pin.
 *
 * Lightweight, non-owning GPIO pin identifier. Provides type-safe
 * configuration and supports both exception-throwing and result-returning error
 * handling.
 *
 * Construction is validated: only valid GPIO numbers (or nc) are allowed.
 * Use gpio::make() for result-based construction, or the throwing constructor
 * when exceptions are enabled.
 *
 * For interrupt handling, first install the ISR service, then add handlers:
 * @code
 * idfxx::gpio::install_isr_service();
 * auto button = idfxx::gpio_28;
 * button.set_direction(idfxx::gpio::mode::input);
 * button.set_intr_type(idfxx::gpio::intr_type::negedge);
 * auto handle = button.isr_handler_add([]() { ... });
 * button.intr_enable();
 * @endcode
 */
class gpio {
    template<int N>
    friend struct gpio_constant;

public:
    /** @brief GPIO output/input level. */
    enum class level : int {
        low = 0,  ///< Logic low (0)
        high = 1, ///< Logic high (1)
    };

    /** @brief GPIO direction mode. */
    enum class mode : int {
        disable = GPIO_MODE_DISABLE,                 ///< Disable input and output
        input = GPIO_MODE_INPUT,                     ///< Input only
        output = GPIO_MODE_OUTPUT,                   ///< Output only
        output_od = GPIO_MODE_OUTPUT_OD,             ///< Output only with open-drain mode
        input_output_od = GPIO_MODE_INPUT_OUTPUT_OD, ///< Input and output with open-drain mode
        input_output = GPIO_MODE_INPUT_OUTPUT,       ///< Input and output
    };

    /** @brief Pull resistor configuration. */
    enum class pull_mode : int {
        pullup = GPIO_PULLUP_ONLY,              ///< Pin pull up
        pulldown = GPIO_PULLDOWN_ONLY,          ///< Pin pull down
        pullup_pulldown = GPIO_PULLUP_PULLDOWN, ///< Pin pull up + pull down
        floating = GPIO_FLOATING,               ///< Pin floating
    };

    /** @brief Pin drive capability (output strength). */
    enum class drive_cap : int {
        cap_0 = GPIO_DRIVE_CAP_0,             ///< Weak drive capability
        cap_1 = GPIO_DRIVE_CAP_1,             ///< Stronger drive capability
        cap_2 = GPIO_DRIVE_CAP_2,             ///< Medium drive capability
        cap_default = GPIO_DRIVE_CAP_DEFAULT, ///< Medium drive capability
        cap_3 = GPIO_DRIVE_CAP_3,             ///< Strongest drive capability
    };

    /** @brief Interrupt trigger type. */
    enum class intr_type : int {
        disable = GPIO_INTR_DISABLE,       ///< Disable GPIO interrupt
        posedge = GPIO_INTR_POSEDGE,       ///< Rising edge
        negedge = GPIO_INTR_NEGEDGE,       ///< Falling edge
        anyedge = GPIO_INTR_ANYEDGE,       ///< Both rising and falling edge
        low_level = GPIO_INTR_LOW_LEVEL,   ///< Input low level trigger
        high_level = GPIO_INTR_HIGH_LEVEL, ///< Input high level trigger
    };

#if SOC_GPIO_SUPPORT_PIN_HYS_FILTER
    /** @brief Hysteresis control mode. */
    enum class hys_ctrl_mode : int {
#if SOC_GPIO_SUPPORT_PIN_HYS_CTRL_BY_EFUSE
        efuse = GPIO_HYS_CTRL_EFUSE, ///< Pin input hysteresis control by efuse
#endif
        soft_disable = GPIO_HYS_SOFT_DISABLE, ///< Pin input hysteresis disable by software
        soft_enable = GPIO_HYS_SOFT_ENABLE,   ///< Pin input hysteresis enable by software
    };
#endif

    class unique_isr_handle;

    /**
     * @brief Handle to a registered ISR handler.
     *
     * Returned by isr_handler_add() and used to remove the handler later.
     *
     * @note Unlike most idfxx types, this handle does not provide RAII semantics. It can be
     * copied and will not disable the ISR when it goes out of scope. Use isr_handler_remove()
     * to explicitly remove the handler, or convert to unique_isr_handle for RAII semantics.
     */
    class isr_handle {
        friend class gpio;
        friend class unique_isr_handle;
        constexpr isr_handle(gpio_num_t num, uint32_t id)
            : _num(num)
            , _id(id) {}
        gpio_num_t _num;
        uint32_t _id;
    };

    /**
     * @brief RAII handle for ISR registration that removes the handler on destruction.
     *
     * Unlike isr_handle, this class provides RAII semantics: when the unique_isr_handle
     * is destroyed, the ISR handler is automatically removed.
     *
     * This class is move-only. Use release() to transfer ownership back to a
     * non-RAII isr_handle if needed.
     */
    class unique_isr_handle {
    public:
        /**
         * @brief Constructs an empty unique_isr_handle.
         *
         * Represents no ownership of any ISR handler.
         */
        explicit unique_isr_handle() noexcept
            : _num(GPIO_NUM_NC)
            , _id(0) {}

        /**
         * @brief Constructs from an isr_handle, taking ownership.
         * @param handle The isr_handle to take ownership of.
         */
        explicit unique_isr_handle(isr_handle handle) noexcept
            : _num(handle._num)
            , _id(handle._id) {}

        /**
         * @brief Move constructor.
         * @param other The handle to move from.
         */
        unique_isr_handle(unique_isr_handle&& other) noexcept
            : _num(std::exchange(other._num, GPIO_NUM_NC))
            , _id(other._id) {}

        /**
         * @brief Move assignment operator.
         * @param other The handle to move from.
         * @return Reference to this handle.
         */
        unique_isr_handle& operator=(unique_isr_handle&& other) noexcept {
            if (this != &other) {
                if (_num != GPIO_NUM_NC) {
                    gpio{_num}.try_isr_handler_remove(isr_handle{_num, _id});
                }
                _num = std::exchange(other._num, GPIO_NUM_NC);
                _id = other._id;
            }
            return *this;
        }

        unique_isr_handle(const unique_isr_handle&) = delete;
        unique_isr_handle& operator=(const unique_isr_handle&) = delete;

        /**
         * @brief Destructor. Removes the ISR handler if still owned.
         */
        ~unique_isr_handle() {
            if (_num != GPIO_NUM_NC) {
                // Removing the ISR handler will not fail, so we can ignore the result
                gpio{_num}.try_isr_handler_remove(isr_handle{_num, _id});
            }
        }

        /**
         * @brief Releases ownership of the handle without removing the ISR.
         * @return The underlying isr_handle.
         */
        [[nodiscard]] isr_handle release() noexcept {
            auto handle = isr_handle{_num, _id};
            _num = GPIO_NUM_NC;
            return handle;
        }

    private:
        gpio_num_t _num;
        uint32_t _id;
    };

    /**
     * @headerfile <idfxx/gpio>
     * @brief Configuration parameters for idfxx::configure_gpios().
     */
    struct config {
        enum mode mode = mode::disable;
        enum pull_mode pull_mode = pull_mode::floating;
        enum intr_type intr_type = intr_type::disable;
#if SOC_GPIO_SUPPORT_PIN_HYS_FILTER
        enum hys_ctrl_mode hys_ctrl_mode = hys_ctrl_mode::soft_disable;
#endif
    };

public:
    /** @brief Constructs a GPIO representing "not connected". */
    constexpr gpio()
        : _num(GPIO_NUM_NC) {}

    /**
     * @brief Creates a validated GPIO pin.
     * @param num GPIO pin number.
     * @return A gpio object or an error if the pin number is invalid.
     */
    [[nodiscard]] static result<gpio> make(int num);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Constructs a validated GPIO pin.
     * @param num GPIO pin number.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error if the pin number is invalid.
     */
    [[nodiscard]] explicit gpio(int num);
#endif

    /** @brief Returns a GPIO representing "not connected". */
    [[nodiscard]] static constexpr gpio nc() { return gpio{GPIO_NUM_NC}; }

    /** @brief Returns a GPIO for the highest valid pin number. */
    [[nodiscard]] static constexpr gpio max() {
        return gpio{static_cast<gpio_num_t>(GPIO_NUM_MAX - 1)};
    }

    // Copyable and movable
    gpio(const gpio&) = default;
    gpio(gpio&&) = default;
    gpio& operator=(const gpio&) = default;
    gpio& operator=(gpio&&) = default;

    /** @brief Compares two GPIO pins for equality. */
    [[nodiscard]] constexpr bool operator==(const gpio&) const noexcept = default;

    /** @brief Returns true if this is a valid GPIO pin. */
    [[nodiscard]] constexpr bool is_connected() const {
        return _num != GPIO_NUM_NC && _is_valid_gpio_num(_num);
    }

    /** @brief Returns true if this gpio supports output mode. */
    [[nodiscard]] constexpr bool is_output_capable() const {
        return _is_valid_output_gpio_num(_num);
    }

    /** @brief Returns true if this gpio is a valid digital I/O pin. */
    [[nodiscard]] constexpr bool is_digital_io_pin_capable() const {
        return _is_valid_digital_io_gpio_num(_num);
    }

    /** @brief Returns the underlying GPIO pin number. */
    [[nodiscard]] constexpr int num() const { return static_cast<int>(_num); }

    /** @brief Returns the underlying ESP-IDF GPIO number. */
    [[nodiscard]] constexpr gpio_num_t idf_num() const { return _num; }

    /**
     * @brief Resets the gpio to default state.
     *
     * Selects GPIO function, enables pullup, and disables input and output.
     *
     * @note Does nothing if called on an invalid gpio (e.g. gpio::nc()).
     */
    void reset();

    // Direction and pull configuration
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sets the GPIO direction mode.
     * @note This always overwrites all current modes applied to the gpio.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void set_direction(enum mode mode) { unwrap(try_set_direction(mode)); }
    /**
     * @brief Sets the pull resistor mode.
     * @note On ESP32, only GPIOs that support both input & output have integrated
     *       pull-up and pull-down resistors. Input-only GPIOs 34-39 do not.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void set_pull_mode(enum pull_mode mode) { unwrap(try_set_pull_mode(mode)); }
    /**
     * @brief Enables the internal pull-up resistor.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void pullup_enable() { unwrap(try_pullup_enable()); }
    /**
     * @brief Disables the internal pull-up resistor.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void pullup_disable() { unwrap(try_pullup_disable()); }
    /**
     * @brief Enables the internal pull-down resistor.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void pulldown_enable() { unwrap(try_pulldown_enable()); }
    /**
     * @brief Disables the internal pull-down resistor.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void pulldown_disable() { unwrap(try_pulldown_disable()); }
#endif
    /**
     * @brief Sets the GPIO direction mode.
     * @note This always overwrites all current modes applied to the gpio.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If the gpio is input-only and an output mode is requested.
     */
    result<void> try_set_direction(enum mode mode);
    /**
     * @brief Enables input on this gpio.
     * @note Does nothing if called on gpio::nc().
     */
    void input_enable();

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    /**
     * @brief Enables output on this gpio.
     * @note Does nothing if called on gpio::nc().
     */
    void output_enable();

    /**
     * @brief Disables output on this gpio.
     * @note Does nothing if called on gpio::nc().
     */
    void output_disable();

    /**
     * @brief Enables open-drain mode on this gpio.
     * @note Does nothing if called on gpio::nc().
     */
    void od_enable();

    /**
     * @brief Disables open-drain mode on this gpio.
     * @note Does nothing if called on gpio::nc().
     */
    void od_disable();
#endif

    /** @brief Current configuration state of a GPIO pin. */
    struct state {
        bool input_enabled;            ///< Input is enabled.
        bool output_enabled;           ///< Output is enabled.
        bool open_drain;               ///< Open-drain mode is enabled.
        bool pullup_enabled;           ///< Internal pull-up is enabled.
        bool pulldown_enabled;         ///< Internal pull-down is enabled.
        enum drive_cap drive_strength; ///< Drive strength.
    };

    /**
     * @brief Returns the current configuration state of this GPIO.
     *
     * Returns a zero-initialized state if called on gpio::nc().
     *
     * @return The current state.
     */
    [[nodiscard]] state get_state() const;

    /**
     * @brief Sets the pull resistor mode.
     * @note On ESP32, only GPIOs that support both input & output have integrated
     *       pull-up and pull-down resistors. Input-only GPIOs 34-39 do not.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If the GPIO doesn't support pull resistors.
     */
    result<void> try_set_pull_mode(enum pull_mode mode);
    /**
     * @brief Enables the internal pull-up resistor.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If the GPIO doesn't support pull resistors.
     */
    result<void> try_pullup_enable();
    /**
     * @brief Disables the internal pull-up resistor.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If the GPIO doesn't support pull resistors.
     */
    result<void> try_pullup_disable();
    /**
     * @brief Enables the internal pull-down resistor.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If the GPIO doesn't support pull resistors.
     */
    result<void> try_pulldown_enable();
    /**
     * @brief Disables the internal pull-down resistor.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If the GPIO doesn't support pull resistors.
     */
    result<void> try_pulldown_disable();

    // Level (input/output)
    /**
     * @brief Sets the output level.
     * @param level The level to set (gpio::level::low or gpio::level::high).
     * @note Does nothing if the gpio is not configured for output.
     * @note Safe to call from an ISR installed with `intr_flag::iram` when
     *       CONFIG_GPIO_CTRL_FUNC_IN_IRAM is enabled.
     */
    void set_level(enum level level);
    /**
     * @brief Reads the current input level.
     * @return The current input level.
     * @warning If the gpio is not configured for input, the returned value is always
     * gpio::level::low.
     * @note Returns gpio::level::low for gpio::nc().
     * @note Safe to call from an ISR installed with `intr_flag::iram` when
     *       CONFIG_GPIO_CTRL_FUNC_IN_IRAM is enabled.
     */
    [[nodiscard]] enum level get_level() const;
    /**
     * @brief Toggles the output level.
     *
     * Reads the current level and sets the output to the opposite level.
     *
     * @note Does nothing if the gpio is not configured for output.
     * @warning If the gpio is not configured for input, get_level() always returns
     *          gpio::level::low, so the output will always be set to gpio::level::high.
     */
    void toggle_level();

    // Drive capability
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sets the gpio drive capability.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void set_drive_capability(enum drive_cap strength) {
        unwrap(try_set_drive_capability(strength));
    }
    /**
     * @brief Gets the current drive capability.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] enum drive_cap get_drive_capability() const {
        return unwrap(try_get_drive_capability());
    }
#endif
    /**
     * @brief Sets the gpio drive capability.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If called on a gpio that is not output-capable.
     */
    result<void> try_set_drive_capability(enum drive_cap strength);
    /**
     * @brief Gets the current drive capability.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If called on a gpio that is not output-capable.
     */
    [[nodiscard]] result<drive_cap> try_get_drive_capability() const;

    // ISR service (must be installed before adding handlers)
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Installs the GPIO ISR service for per-gpio interrupt handlers.
     *
     * Must be called before adding handlers with isr_handler_add().
     *
     * @param levels Interrupt priority levels to accept.
     * @param flags  Behavioral flags (e.g., `intr_flag::iram`).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    static void install_isr_service(
        idfxx::intr_levels levels = intr_level_lowmed,
        idfxx::flags<intr_flag> flags = {}
    ) {
        unwrap(try_install_isr_service(levels, flags));
    }
    /**
     * @brief Installs the GPIO ISR service with default priority levels.
     *
     * Uses low/medium priority levels (1-3). Equivalent to calling
     * `install_isr_service(intr_level_lowmed, flags)`.
     *
     * @param flags Behavioral flags (e.g., `intr_flag::iram`).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    static void install_isr_service(idfxx::flags<intr_flag> flags) {
        unwrap(try_install_isr_service(flags));
    }
#endif
    /**
     * @brief Installs the GPIO ISR service for per-gpio interrupt handlers.
     *
     * Must be called before adding handlers with isr_handler_add().
     *
     * @param levels Interrupt priority levels to accept.
     * @param flags  Behavioral flags (e.g., `intr_flag::iram`).
     */
    [[nodiscard]] static result<void> try_install_isr_service(
        idfxx::intr_levels levels = intr_level_lowmed,
        idfxx::flags<intr_flag> flags = {}
    );
    /**
     * @brief Installs the GPIO ISR service with default priority levels.
     *
     * Uses low/medium priority levels (1-3). Equivalent to calling
     * `try_install_isr_service(intr_level_lowmed, flags)`.
     *
     * @param flags Behavioral flags (e.g., `intr_flag::iram`).
     */
    [[nodiscard]] static result<void> try_install_isr_service(idfxx::flags<intr_flag> flags) {
        return try_install_isr_service(intr_level_lowmed, flags);
    }
    /**
     * @brief Uninstalls the GPIO ISR service, freeing related resources.
     *
     * All registered ISR handlers are removed and internal state is reset.
     */
    static void uninstall_isr_service();

    // ISR handlers
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Adds an ISR handler for this gpio.
     *
     * The handler will be called from an ISR context. ISR handlers do not need
     * IRAM_ATTR unless `intr_flag::iram` was passed to install_isr_service().
     * The handler must not throw, as throwing is not permitted in ISR context.
     *
     * @warning This overload cannot be used if `intr_flag::iram` was passed to
     *          install_isr_service(), as std::move_only_function may allocate
     *          memory outside of IRAM. Registration will fail with not_supported.
     *          Use the raw function pointer overload instead.
     *
     * @pre install_isr_service() must have been called.
     * @param handler Function to call on interrupt.
     * @return Handle for removing this specific handler.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including not_supported if the ISR
     *         service was installed with `intr_flag::iram`.
     */
    isr_handle isr_handler_add(std::move_only_function<void() const> handler) {
        return unwrap(try_isr_handler_add(std::move(handler)));
    }
    /**
     * @brief Adds an ISR handler for this gpio.
     *
     * The handler will be called from an ISR context. ISR handlers do not need
     * IRAM_ATTR unless `intr_flag::iram` was passed to install_isr_service().
     * The handler must not throw, as throwing is not permitted in ISR context.
     *
     * @pre install_isr_service() must have been called.
     * @param fn Function to call on interrupt.
     * @param arg Argument passed to the handler.
     * @return Handle for removing this specific handler.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    isr_handle isr_handler_add(void (*fn)(void*), void* arg) {
        return unwrap(try_isr_handler_add(fn, arg));
    }
    /**
     * @brief Removes a specific ISR handler.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void isr_handler_remove(isr_handle handle) { unwrap(try_isr_handler_remove(handle)); }
#endif
    /**
     * @brief Adds an ISR handler for this gpio.
     *
     * The handler will be called from an ISR context. ISR handlers do not need
     * IRAM_ATTR unless `intr_flag::iram` was passed to install_isr_service().
     * The handler must not throw, as throwing is not permitted in ISR context.
     *
     * @warning This overload cannot be used if `intr_flag::iram` was passed to
     *          install_isr_service(), as std::move_only_function may allocate
     *          memory outside of IRAM. Registration will fail with not_supported.
     *          Use the raw function pointer overload instead.
     *
     * @pre install_isr_service() must have been called.
     * @param handler Function to call on interrupt.
     * @return Handle for removing this specific handler.
     * @retval not_supported If the ISR service was installed with `intr_flag::iram`.
     */
    result<isr_handle> try_isr_handler_add(std::move_only_function<void() const> handler);
    /**
     * @brief Adds an ISR handler for this gpio.
     *
     * The handler will be called from an ISR context. ISR handlers do not need
     * IRAM_ATTR unless `intr_flag::iram` was passed to install_isr_service().
     * The handler must not throw, as throwing is not permitted in ISR context.
     *
     * @pre install_isr_service() must have been called.
     * @param fn Function to call on interrupt.
     * @param arg Argument passed to the handler.
     * @return Handle for removing this specific handler.
     * @note Only fails if called on gpio::nc() or the ISR service is not installed.
     */
    result<isr_handle> try_isr_handler_add(void (*fn)(void*), void* arg);
    /**
     * @brief Removes a specific ISR handler.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If the handle belongs to a different gpio.
     * @retval not_found If the handler was already removed.
     */
    result<void> try_isr_handler_remove(isr_handle handle);
    /**
     * @brief Removes all ISR handlers for this gpio.
     * @note Does nothing if called on gpio::nc().
     */
    void isr_handler_remove_all();

    // Interrupt configuration
    /**
     * @brief Sets the interrupt trigger type.
     * @note Does nothing if called on gpio::nc().
     */
    void set_intr_type(enum intr_type intr_type);
    /**
     * @brief Enables interrupts for this gpio.
     * @note Does nothing if called on gpio::nc().
     */
    void intr_enable();
    /**
     * @brief Disables interrupts for this gpio.
     * @note Does nothing if called on gpio::nc().
     * @note Safe to call from an ISR installed with `intr_flag::iram` when
     *       CONFIG_GPIO_CTRL_FUNC_IN_IRAM is enabled.
     */
    void intr_disable();

    // Wakeup configuration
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Enables GPIO wake-up from light sleep.
     * @param intr_type Only low_level or high_level can be used.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void wakeup_enable(enum intr_type intr_type) { unwrap(try_wakeup_enable(intr_type)); }
    /**
     * @brief Disables GPIO wake-up.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void wakeup_disable() { unwrap(try_wakeup_disable()); }
#endif
    /**
     * @brief Enables GPIO wake-up from light sleep.
     * @param intr_type Only low_level or high_level can be used.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If intr_type is not low_level or high_level.
     */
    result<void> try_wakeup_enable(enum intr_type intr_type);
    /**
     * @brief Disables GPIO wake-up.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If the GPIO is not an RTC GPIO.
     */
    result<void> try_wakeup_disable();

    // Hold configuration (maintains state during sleep/reset)
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Enables gpio hold function.
     *
     * When enabled, the gpio's state is latched and will not change when the internal
     * signal or IO MUX/GPIO configuration is modified. Use this to retain GPIO state
     * during sleep or reset. Only applicable to output-capable GPIOs.
     *
     * @note On ESP32/S2/C3/S3/C2, this cannot hold digital GPIO state during deep sleep.
     *       Use deep_sleep_hold_enable() for that purpose.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void hold_enable() { unwrap(try_hold_enable()); }
    /**
     * @brief Disables gpio hold function.
     *
     * @warning After waking from sleep, the GPIO will be set to default mode.
     *          Configure the GPIO to the desired state before calling this.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void hold_disable() { unwrap(try_hold_disable()); }
#endif
    /**
     * @brief Enables gpio hold function.
     *
     * When enabled, the gpio's state is latched and will not change when the internal
     * signal or IO MUX/GPIO configuration is modified. Use this to retain GPIO state
     * during sleep or reset. Only applicable to output-capable GPIOs.
     *
     * @note On ESP32/S2/C3/S3/C2, this cannot hold digital GPIO state during deep sleep.
     *       Use deep_sleep_hold_enable() for that purpose.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If the GPIO doesn't support hold.
     */
    result<void> try_hold_enable();
    /**
     * @brief Disables gpio hold function.
     *
     * @warning After waking from sleep, the GPIO will be set to default mode.
     *          Configure the GPIO to the desired state before calling this.
     * @retval invalid_state If called on gpio::nc().
     * @retval not_supported If the GPIO doesn't support hold.
     */
    result<void> try_hold_disable();
// esp32p4 has no deep-sleep hold in ESP-IDF 5.5.0. Later versions have per-pin hold.
#if !SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP && !CONFIG_IDF_TARGET_ESP32P4
    /**
     * @brief Enables hold for all digital GPIOs during deep sleep.
     *
     * The hold only takes effect during deep sleep. In active mode, GPIO state can
     * still be changed. Each gpio must also have hold_enable() called for this to work.
     *
     * @note Not available on targets where SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP is
     *       set (e.g. esp32c6, esp32h2). On those targets, per-pin hold_enable() is
     *       sufficient to retain GPIO state through deep sleep. Also not available on
     *       esp32p4. ESP-IDF 5.5.0 has no deep-sleep hold on esp32p4, and later versions
     *       have per-pin hold.
     */
    static void deep_sleep_hold_enable();
    /**
     * @brief Disables hold for all digital GPIOs during deep sleep.
     *
     * @note Not available on targets where SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP is
     *       set (e.g. esp32c6, esp32h2). Also not available on esp32p4.
     */
    static void deep_sleep_hold_disable();
#endif

    // Sleep mode configuration
    /**
     * @brief Enables SLP_SEL to change GPIO status automatically in light sleep.
     * @note Does nothing if called on gpio::nc().
     */
    void sleep_sel_enable();
    /**
     * @brief Disables SLP_SEL to change GPIO status automatically in light sleep.
     * @note Does nothing if called on gpio::nc().
     */
    void sleep_sel_disable();
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sets GPIO direction at sleep.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void sleep_set_direction(enum mode mode) { unwrap(try_sleep_set_direction(mode)); }
#endif
    /**
     * @brief Sets GPIO direction at sleep.
     * @retval invalid_state If called on gpio::nc().
     * @retval invalid_arg If the gpio is input-only and an output mode is requested.
     */
    result<void> try_sleep_set_direction(enum mode mode);
    /**
     * @brief Sets pull resistor mode at sleep.
     * @note On ESP32, only GPIOs that support both input & output have integrated
     *       pull-up and pull-down resistors. Input-only GPIOs 34-39 do not.
     * @note Does nothing if called on gpio::nc().
     */
    void sleep_set_pull_mode(enum pull_mode pull);

private:
    constexpr gpio(gpio_num_t num)
        : _num(num) {}

    static constexpr bool _is_valid_gpio_num(int num) {
        return num >= 0 && num < GPIO_NUM_MAX && (SOC_GPIO_VALID_GPIO_MASK & (1ULL << num));
    }
    static constexpr bool _is_valid_output_gpio_num(int num) {
        return num >= 0 && num < GPIO_NUM_MAX && (SOC_GPIO_VALID_OUTPUT_GPIO_MASK & (1ULL << num));
    }
    static constexpr bool _is_valid_digital_io_gpio_num(int num) {
        return num >= 0 && num < GPIO_NUM_MAX &&
            (SOC_GPIO_VALID_DIGITAL_IO_PAD_MASK & (1ULL << num));
    }

    gpio_num_t _num;
};

/**
 * @headerfile <idfxx/gpio>
 * @brief Configures multiple GPIOs with the same settings.
 *
 * @param gpios Vector of GPIOs to configure.
 * @param cfg Configuration parameters.
 * @retval invalid_state If any gpio is gpio::nc().
 * @retval invalid_arg If any gpio is input-only and an output mode is requested.
 */
[[nodiscard]] result<void> try_configure_gpios(const gpio::config& cfg, std::vector<gpio> gpios);
/**
 * @headerfile <idfxx/gpio>
 * @brief Configures multiple GPIOs with the same settings.
 *
 * @param gpios GPIOs to configure.
 * @param cfg Configuration parameters.
 * @retval invalid_state If any gpio is gpio::nc().
 * @retval invalid_arg If any gpio is input-only and an output mode is requested.
 */
template<typename... Gpios>
[[nodiscard]] result<void> try_configure_gpios(const gpio::config& cfg, Gpios&&... gpios) {
    return try_configure_gpios(cfg, std::vector<gpio>{std::forward<Gpios>(gpios)...});
}
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @headerfile <idfxx/gpio>
 * @brief Configures multiple GPIOs with the same settings.
 *
 * @param gpios Vector of GPIOs to configure.
 * @param cfg Configuration parameters.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error on failure.
 */
inline void configure_gpios(const gpio::config& cfg, std::vector<gpio> gpios) {
    unwrap(try_configure_gpios(cfg, std::move(gpios)));
}
/**
 * @headerfile <idfxx/gpio>
 * @brief Configures multiple GPIOs with the same settings.
 *
 * @param gpios GPIOs to configure.
 * @param cfg Configuration parameters.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error on failure.
 */
template<typename... Gpios>
void configure_gpios(const gpio::config& cfg, Gpios&&... gpios) {
    unwrap(try_configure_gpios(cfg, std::vector<gpio>{std::forward<Gpios>(gpios)...}));
}
#endif

#if SOC_GPIO_SUPPORT_FORCE_HOLD
/**
 * @headerfile <idfxx/gpio>
 * @brief Force-holds all digital and RTC GPIO pads immediately.
 *
 * Latches the current state (input/output enable, value, drive strength) of
 * every pad regardless of active or sleep mode. The hold persists until
 * force_unhold_all_gpios() is called.
 *
 * @warning This holds flash and UART pins too. All code between
 * force_hold_all_gpios() and force_unhold_all_gpios() must reside in
 * internal RAM.
 */
void force_hold_all_gpios();

/**
 * @headerfile <idfxx/gpio>
 * @brief Releases the force-hold on all GPIO pads.
 */
void force_unhold_all_gpios();
#endif // SOC_GPIO_SUPPORT_FORCE_HOLD

/** @cond INTERNAL */
/* Validates at compile time that the GPIO number is valid.
 * Used internally to create the predefined GPIO constants.
 */
template<int N>
struct gpio_constant {
    static_assert(N == GPIO_NUM_NC || gpio::_is_valid_gpio_num(N), "Invalid GPIO number");
    static constexpr gpio value{static_cast<gpio_num_t>(N)};
};
/** @endcond */

/**
 * @headerfile <idfxx/gpio>
 * @name GPIO Constants
 * @brief Predefined GPIO instances for direct use.
 *
 * Available GPIOs depend on the target chip.
 * @{
 */

inline constexpr gpio gpio_nc = gpio_constant<GPIO_NUM_NC>::value;
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 0))
inline constexpr gpio gpio_0 = gpio_constant<0>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 1))
inline constexpr gpio gpio_1 = gpio_constant<1>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 2))
inline constexpr gpio gpio_2 = gpio_constant<2>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 3))
inline constexpr gpio gpio_3 = gpio_constant<3>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 4))
inline constexpr gpio gpio_4 = gpio_constant<4>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 5))
inline constexpr gpio gpio_5 = gpio_constant<5>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 6))
inline constexpr gpio gpio_6 = gpio_constant<6>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 7))
inline constexpr gpio gpio_7 = gpio_constant<7>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 8))
inline constexpr gpio gpio_8 = gpio_constant<8>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 9))
inline constexpr gpio gpio_9 = gpio_constant<9>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 10))
inline constexpr gpio gpio_10 = gpio_constant<10>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 11))
inline constexpr gpio gpio_11 = gpio_constant<11>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 12))
inline constexpr gpio gpio_12 = gpio_constant<12>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 13))
inline constexpr gpio gpio_13 = gpio_constant<13>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 14))
inline constexpr gpio gpio_14 = gpio_constant<14>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 15))
inline constexpr gpio gpio_15 = gpio_constant<15>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 16))
inline constexpr gpio gpio_16 = gpio_constant<16>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 17))
inline constexpr gpio gpio_17 = gpio_constant<17>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 18))
inline constexpr gpio gpio_18 = gpio_constant<18>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 19))
inline constexpr gpio gpio_19 = gpio_constant<19>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 20))
inline constexpr gpio gpio_20 = gpio_constant<20>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 21))
inline constexpr gpio gpio_21 = gpio_constant<21>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 22))
inline constexpr gpio gpio_22 = gpio_constant<22>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 23))
inline constexpr gpio gpio_23 = gpio_constant<23>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 24))
inline constexpr gpio gpio_24 = gpio_constant<24>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 25))
inline constexpr gpio gpio_25 = gpio_constant<25>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 26))
inline constexpr gpio gpio_26 = gpio_constant<26>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 27))
inline constexpr gpio gpio_27 = gpio_constant<27>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 28))
inline constexpr gpio gpio_28 = gpio_constant<28>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 29))
inline constexpr gpio gpio_29 = gpio_constant<29>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 30))
inline constexpr gpio gpio_30 = gpio_constant<30>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 31))
inline constexpr gpio gpio_31 = gpio_constant<31>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 32))
inline constexpr gpio gpio_32 = gpio_constant<32>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 33))
inline constexpr gpio gpio_33 = gpio_constant<33>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 34))
inline constexpr gpio gpio_34 = gpio_constant<34>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 35))
inline constexpr gpio gpio_35 = gpio_constant<35>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 36))
inline constexpr gpio gpio_36 = gpio_constant<36>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 37))
inline constexpr gpio gpio_37 = gpio_constant<37>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 38))
inline constexpr gpio gpio_38 = gpio_constant<38>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 39))
inline constexpr gpio gpio_39 = gpio_constant<39>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 40))
inline constexpr gpio gpio_40 = gpio_constant<40>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 41))
inline constexpr gpio gpio_41 = gpio_constant<41>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 42))
inline constexpr gpio gpio_42 = gpio_constant<42>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 43))
inline constexpr gpio gpio_43 = gpio_constant<43>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 44))
inline constexpr gpio gpio_44 = gpio_constant<44>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 45))
inline constexpr gpio gpio_45 = gpio_constant<45>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 46))
inline constexpr gpio gpio_46 = gpio_constant<46>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 47))
inline constexpr gpio gpio_47 = gpio_constant<47>::value;
#endif
#if (SOC_GPIO_VALID_GPIO_MASK & (1ULL << 48))
inline constexpr gpio gpio_48 = gpio_constant<48>::value;
#endif

/** @} */ // end of GPIO Constants

/**
 * @headerfile <idfxx/gpio>
 * @brief Returns a string representation of a GPIO pin.
 *
 * @param g The GPIO pin to convert.
 * @return "GPIO_NC" for not-connected, or "GPIO_N" where N is the pin number.
 */
[[nodiscard]] inline std::string to_string(gpio g) {
    if (!g.is_connected()) {
        return "GPIO_NC";
    }
    return "GPIO_" + std::to_string(g.num());
}

/**
 * @headerfile <idfxx/gpio>
 * @brief Returns a string representation of a GPIO level.
 *
 * @param l The GPIO level to convert.
 * @return "low" or "high".
 */
[[nodiscard]] inline std::string to_string(gpio::level l) {
    return l == gpio::level::high ? "high" : "low";
}

/**
 * @headerfile <idfxx/gpio>
 * @brief Returns a string representation of a GPIO direction mode.
 *
 * @param m The GPIO mode to convert.
 * @return The enumerator name (e.g. "input_output_od"), or "unknown(N)" for unrecognized values.
 */
[[nodiscard]] inline std::string to_string(gpio::mode m) {
    switch (m) {
    case gpio::mode::disable:
        return "disable";
    case gpio::mode::input:
        return "input";
    case gpio::mode::output:
        return "output";
    case gpio::mode::output_od:
        return "output_od";
    case gpio::mode::input_output_od:
        return "input_output_od";
    case gpio::mode::input_output:
        return "input_output";
    default:
        return "unknown(" + std::to_string(std::to_underlying(m)) + ')';
    }
}

/**
 * @headerfile <idfxx/gpio>
 * @brief Inverts a GPIO level.
 *
 * @param l The level to invert.
 * @return gpio::level::low if @p l is gpio::level::high, and vice versa.
 */
[[nodiscard]] constexpr gpio::level operator~(gpio::level l) noexcept {
    return l == gpio::level::high ? gpio::level::low : gpio::level::high;
}

} // namespace idfxx

/** @} */ // end of idfxx_gpio

#ifdef CONFIG_IDFXX_STD_FORMAT
/** @cond INTERNAL */
#include <algorithm>
#include <format>
namespace std {
template<>
struct formatter<idfxx::gpio> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::gpio g, FormatContext& ctx) const {
        auto s = to_string(g);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
template<>
struct formatter<idfxx::gpio::level> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::gpio::level l, FormatContext& ctx) const {
        auto s = to_string(l);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
template<>
struct formatter<idfxx::gpio::mode> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::gpio::mode m, FormatContext& ctx) const {
        auto s = to_string(m);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
} // namespace std
/** @endcond */
#endif // CONFIG_IDFXX_STD_FORMAT

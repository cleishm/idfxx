// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/console>
 * @file console.hpp
 * @brief Interactive console REPL and command management.
 *
 * @defgroup idfxx_console Console Component
 * @brief Interactive console with REPL and command registration.
 *
 * Provides an interactive command-line console for ESP32 devices, supporting
 * UART, USB CDC, and USB Serial JTAG transports. Commands can be registered
 * with C++ callbacks (including lambdas with captures) or raw function pointers.
 *
 * The console uses a global command registry. Commands registered via the
 * free functions in this namespace are available across all transports.
 *
 * Depends on @ref idfxx_core for error handling.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/cpu>
#include <idfxx/error>
#include <idfxx/gpio>
#include <idfxx/required>
#include <idfxx/uart>

#include <esp_console.h>
#include <esp_idf_version.h>
#include <filesystem>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>

namespace idfxx::console {

// =============================================================================
// Command types
// =============================================================================

/**
 * @headerfile <idfxx/console>
 * @brief Command handler callback type.
 *
 * Called when a registered command is executed. The callback receives the
 * argument count and argument vector, and returns an integer status code
 * (0 for success).
 *
 * When exceptions are enabled, an exception thrown by the handler is logged
 * and the command fails with status code 1.
 */
using handler = std::move_only_function<int(int argc, char** argv)>;

/**
 * @headerfile <idfxx/console>
 * @brief Command descriptor for registration.
 *
 * Describes a command to register with the console. The @c name field must
 * be non-empty and must not contain spaces. Other fields are optional.
 */
struct command {
    required<std::string_view> name; ///< Command name (non-empty, no spaces)
    std::string_view help = {};      ///< Help text (empty = hidden from help)
    std::string_view hint = {};      ///< Hint text (empty = auto-generate from argtable)
    void* argtable = nullptr;        ///< Optional argtable3 pointer for argument parsing
};

// =============================================================================
// Command registration (free functions)
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @brief Registers a command with a callback handler.
 *
 * The callback can be any callable, including lambdas with captures
 * and raw function pointers.
 * The callback and command strings are stored internally and remain valid
 * until the command is deregistered or the console is deinitialized.
 *
 * @code
 * int counter = 0;
 * idfxx::console::register_command(
 *     {.name = "count", .help = "Increment counter"},
 *     [&counter](int argc, char** argv) {
 *         ++counter;
 *         std::printf("Count: %d\n", counter);
 *         return 0;
 *     });
 * @endcode
 *
 * @param cmd Command descriptor.
 * @param callback Function to call when the command is executed.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
 * @throws std::system_error on failure, including `errc::invalid_arg` if the
 *         command name is empty or contains spaces.
 */
void register_command(const command& cmd, handler callback);

/**
 * @brief Deregisters a previously registered command.
 *
 * A command can deregister itself from inside its handler. The handler then runs to its end, and is
 * destroyed afterward.
 *
 * @param name The command name to deregister.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
 * @throws std::system_error on failure.
 */
void deregister_command(std::string_view name);

/**
 * @brief Registers the built-in 'help' command.
 *
 * The help command lists all registered commands with their help text.
 *
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
 * @throws std::system_error on failure.
 */
void register_help_command();

/**
 * @brief Deregisters the built-in 'help' command.
 *
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
 * @throws std::system_error on failure.
 */
void deregister_help_command();
#endif

/**
 * @brief Registers a command with a callback handler.
 *
 * The callback can be any callable, including lambdas with captures
 * and raw function pointers.
 * The callback and command strings are stored internally and remain valid
 * until the command is deregistered or the console is deinitialized.
 *
 * @param cmd Command descriptor.
 * @param callback Function to call when the command is executed.
 * @return Success, or an error.
 * @retval invalid_arg If the command name is empty or contains spaces.
 */
[[nodiscard]] result<void> try_register_command(const command& cmd, handler callback);

/**
 * @brief Deregisters a previously registered command.
 *
 * A command can deregister itself from inside its handler. The handler then runs to its end, and is
 * destroyed afterward.
 *
 * @param name The command name to deregister.
 * @return Success, or an error.
 * @retval invalid_arg If the command is not registered.
 */
result<void> try_deregister_command(std::string_view name);

/**
 * @brief Registers the built-in 'help' command.
 *
 * The help command lists all registered commands with their help text.
 *
 * @return Success, or an error.
 * @retval invalid_state If the console is not initialized.
 */
[[nodiscard]] result<void> try_register_help_command();

/**
 * @brief Deregisters the built-in 'help' command.
 *
 * @return Success, or an error.
 * @retval invalid_arg If the command is not registered.
 */
result<void> try_deregister_help_command();

// =============================================================================
// Low-level console (non-REPL use)
// =============================================================================

/**
 * @headerfile <idfxx/console>
 * @brief Configuration for low-level console initialization.
 *
 * Used with init() / try_init() for non-REPL console usage.
 */
struct config {
    size_t max_cmdline_length = 256; ///< Maximum command line length in bytes
    size_t max_cmdline_args = 32;    ///< Maximum number of command line arguments
    int hint_color = 39;             ///< ASCII color code for hint text
    bool hint_bold = false;          ///< Whether to display hints in bold
};

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @brief Initializes the console module.
 *
 * Call this before using command registration or run() in non-REPL mode.
 * Not needed when using the REPL, which initializes the console internally.
 *
 * @param cfg Console configuration.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
 * @throws std::system_error on failure.
 */
void init(const config& cfg = {});

/**
 * @brief Deinitializes the console module.
 *
 * Deregisters all commands and destroys their handlers. Do not call this from inside a command
 * handler.
 *
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
 * @throws std::system_error on failure.
 */
void deinit();

/**
 * @brief Runs a command line string.
 *
 * Parses and executes the given command line. The console must be
 * initialized first via init() or by creating a REPL.
 *
 * @code
 * idfxx::console::init();
 * idfxx::console::register_command(
 *     {.name = "hello", .help = "Say hello"},
 *     [](int, char**) { std::printf("Hello!\n"); return 0; });
 * int ret = idfxx::console::run("hello");
 * @endcode
 *
 * @param cmdline The command line string to execute.
 * @return The command's return code.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
 * @throws std::system_error if the command is not found or the console
 *         is not initialized.
 */
int run(std::string_view cmdline);
#endif

/**
 * @brief Initializes the console module.
 *
 * Call this before using command registration or try_run() in non-REPL mode.
 * Not needed when using the REPL, which initializes the console internally.
 *
 * @param cfg Console configuration.
 * @return Success, or an error.
 * @retval invalid_state If already initialized, or if a repl exists.
 * @retval invalid_arg If the configuration is invalid.
 */
[[nodiscard]] result<void> try_init(const config& cfg = {});

/**
 * @brief Deinitializes the console module.
 *
 * Deregisters all commands and destroys their handlers. Do not call this from inside a command
 * handler.
 *
 * @return Success, or an error.
 * @retval invalid_state If not initialized, or if a repl exists.
 */
result<void> try_deinit();

/**
 * @brief Runs a command line string.
 *
 * Parses and executes the given command line. The console must be
 * initialized first via try_init() or by creating a REPL.
 *
 * @param cmdline The command line string to execute.
 * @return The command's return code, or an error.
 * @retval invalid_arg If the command line is empty or only whitespace.
 * @retval not_found If the command is not registered.
 * @retval invalid_state If the console is not initialized.
 */
[[nodiscard]] result<int> try_run(std::string_view cmdline);

// =============================================================================
// REPL
// =============================================================================

/**
 * @headerfile <idfxx/console>
 * @brief Interactive REPL (Read-Eval-Print Loop) console.
 *
 * Provides an interactive command-line interface over UART, USB CDC,
 * USB Serial JTAG, or (with ESP-IDF 6.1 or later) the active stdio transport.
 * The REPL runs in a background FreeRTOS task and processes commands from
 * the global command registry.
 *
 * The second argument of the constructor or make() selects the transport.
 * Pass a @ref uart_config for UART, or one of the tags @ref usb_cdc,
 * @ref usb_serial_jtag or @ref stdio. An empty `{}` is a @ref uart_config,
 * so it selects UART with default settings. Which transports are available
 * depends on the ESP-IDF console configuration.
 *
 * Only one repl can exist at a time, and not while the console is initialized
 * with init().
 *
 * This type is non-copyable and move-only. A moved-from
 * object must not be used: any operation other than destruction or
 * assignment is undefined behavior.
 *
 * @code
 * // Register commands
 * idfxx::console::register_command(
 *     {.name = "hello", .help = "Say hello"},
 *     [](int, char**) { std::printf("Hello!\n"); return 0; });
 *
 * // Create UART REPL (starts accepting input immediately). It has a 'help' command.
 * idfxx::console::repl console({}, {});
 *
 * // Or, with ESP-IDF 6.1 or later, a REPL on the active stdio transport
 * // idfxx::console::repl console({}, idfxx::console::repl::stdio);
 * @endcode
 */
class repl {
    /// @cond INTERNAL
    struct _key {
        explicit _key() = default;
    };
    /// @endcond

public:
    /**
     * @headerfile <idfxx/console>
     * @brief REPL configuration parameters.
     */
    struct config {
        /// Maximum command history length
        size_t max_history_len = 32;
        /// File path for history persistence (empty = no save)
        std::filesystem::path history_save_path = {};
        /// REPL task stack size in bytes
        size_t task_stack_size = 4096;
        /// REPL task priority
        task_priority priority = 2;
        /// Core affinity (nullopt = any core)
        std::optional<core_id> core_affinity = std::nullopt;
        /// Prompt string. If std::nullopt, the driver chooses the prompt. An explicit empty string
        /// gives a blank prompt.
        std::optional<std::string_view> prompt = std::nullopt;
        /// Maximum command line length, in bytes. If std::nullopt, the driver chooses the length.
        /// An explicit value of 0 is rejected with `errc::invalid_arg` when the REPL is created.
        std::optional<size_t> max_cmdline_length = std::nullopt;
    };

    // =========================================================================
    // UART transport
    // =========================================================================

#if CONFIG_ESP_CONSOLE_UART_DEFAULT || CONFIG_ESP_CONSOLE_UART_CUSTOM || defined(__DOXYGEN__)
    /// @brief The default UART port, as configured by `CONFIG_ESP_CONSOLE_UART_NUM`.
    static constexpr uart_port default_uart_port =
        static_cast<uart_port>(CONFIG_ESP_CONSOLE_UART_NUM);

    /**
     * @headerfile <idfxx/console>
     * @brief UART-specific configuration.
     */
    struct uart_config {
        uart_port port = default_uart_port;               ///< UART port
        int baud_rate = CONFIG_ESP_CONSOLE_UART_BAUDRATE; ///< Communication baud rate
        /// TX GPIO, or std::nullopt to keep the port's default pin. An explicit `gpio::nc()` is
        /// rejected with `errc::invalid_arg` when the REPL is created.
        std::optional<gpio> tx_gpio = std::nullopt;
        /// RX GPIO, or std::nullopt to keep the port's default pin. An explicit `gpio::nc()` is
        /// rejected with `errc::invalid_arg` when the REPL is created.
        std::optional<gpio> rx_gpio = std::nullopt;
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates and starts a REPL over UART.
     *
     * The REPL starts accepting input immediately upon construction.
     *
     * @code
     * idfxx::console::repl console({}, {});
     * @endcode
     *
     * @param cfg REPL configuration.
     * @param uart UART-specific configuration.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit repl(const config& cfg, const uart_config& uart);
#endif

    /**
     * @brief Creates and starts a REPL over UART.
     *
     * The REPL starts accepting input immediately upon construction.
     *
     * @param cfg REPL configuration.
     * @param uart UART-specific configuration.
     * @return The new running REPL, or an error.
     * @retval invalid_state If another repl exists, or init() has initialized the console.
     */
    [[nodiscard]] static result<repl> make(const config& cfg, const uart_config& uart);
#endif // UART

    // =========================================================================
    // USB CDC transport
    // =========================================================================

#if CONFIG_ESP_CONSOLE_USB_CDC || (defined(__DOXYGEN__) && SOC_USB_OTG_SUPPORTED)
    /**
     * @brief Tag type selecting the USB CDC transport.
     *
     * Use the @ref usb_cdc tag object rather than constructing this type directly.
     * It cannot be constructed from `{}`, so an empty-brace argument never selects
     * this type and is not ambiguous with @ref uart_config.
     *
     * @note Only available when CONFIG_ESP_CONSOLE_USB_CDC is enabled.
     */
    struct usb_cdc_t {
        /// @cond INTERNAL
        explicit constexpr usb_cdc_t(_key) noexcept {}
        /// @endcond
    };

    /**
     * @brief Tag selecting the USB CDC transport.
     *
     * @code
     * idfxx::console::repl console({}, idfxx::console::repl::usb_cdc);
     * @endcode
     *
     * @note Only available when CONFIG_ESP_CONSOLE_USB_CDC is enabled.
     */
    static const usb_cdc_t usb_cdc;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates and starts a REPL over USB CDC.
     *
     * The REPL starts accepting input immediately upon construction.
     *
     * @code
     * idfxx::console::repl console({}, idfxx::console::repl::usb_cdc);
     * @endcode
     *
     * @param cfg REPL configuration.
     * @param transport The @ref usb_cdc tag.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS and CONFIG_ESP_CONSOLE_USB_CDC are
     * enabled.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit repl(const config& cfg, usb_cdc_t transport);
#endif

    /**
     * @brief Creates and starts a REPL over USB CDC.
     *
     * The REPL starts accepting input immediately.
     *
     * @param cfg REPL configuration.
     * @param transport The @ref usb_cdc tag.
     * @return The new running REPL, or an error.
     * @retval invalid_state If another repl exists, or init() has initialized the console.
     * @note Only available when CONFIG_ESP_CONSOLE_USB_CDC is enabled.
     */
    [[nodiscard]] static result<repl> make(const config& cfg, usb_cdc_t transport);
#endif // USB CDC

    // =========================================================================
    // USB Serial JTAG transport
    // =========================================================================

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || (defined(__DOXYGEN__) && SOC_USB_SERIAL_JTAG_SUPPORTED)
    /**
     * @brief Tag type selecting the USB Serial JTAG transport.
     *
     * Use the @ref usb_serial_jtag tag object rather than constructing this type
     * directly. It cannot be constructed from `{}`, so an empty-brace argument never
     * selects this type and is not ambiguous with @ref uart_config.
     *
     * @note Only available when CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG is enabled.
     */
    struct usb_serial_jtag_t {
        /// @cond INTERNAL
        explicit constexpr usb_serial_jtag_t(_key) noexcept {}
        /// @endcond
    };

    /**
     * @brief Tag selecting the USB Serial JTAG transport.
     *
     * @code
     * idfxx::console::repl console({}, idfxx::console::repl::usb_serial_jtag);
     * @endcode
     *
     * @note Only available when CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG is enabled.
     */
    static const usb_serial_jtag_t usb_serial_jtag;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates and starts a REPL over USB Serial JTAG.
     *
     * The REPL starts accepting input immediately upon construction.
     *
     * @code
     * idfxx::console::repl console({}, idfxx::console::repl::usb_serial_jtag);
     * @endcode
     *
     * @param cfg REPL configuration.
     * @param transport The @ref usb_serial_jtag tag.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS and
     * CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG are enabled.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit repl(const config& cfg, usb_serial_jtag_t transport);
#endif

    /**
     * @brief Creates and starts a REPL over USB Serial JTAG.
     *
     * The REPL starts accepting input immediately.
     *
     * @param cfg REPL configuration.
     * @param transport The @ref usb_serial_jtag tag.
     * @return The new running REPL, or an error.
     * @retval invalid_state If another repl exists, or init() has initialized the console.
     * @note Only available when CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG is enabled.
     */
    [[nodiscard]] static result<repl> make(const config& cfg, usb_serial_jtag_t transport);
#endif // USB Serial JTAG

    // =========================================================================
    // Stdio transport
    // =========================================================================

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0) || defined(__DOXYGEN__)
    /**
     * @brief Tag type selecting the active stdio transport.
     *
     * Use the @ref stdio tag object rather than constructing this type directly.
     * It cannot be constructed from `{}`, so an empty-brace argument never selects
     * this type and is not ambiguous with @ref uart_config.
     *
     * @note Only available when building with ESP-IDF 6.1 or later.
     */
    struct stdio_t {
        /// @cond INTERNAL
        explicit constexpr stdio_t(_key) noexcept {}
        /// @endcond
    };

    /**
     * @brief Tag selecting the active stdio transport.
     *
     * @code
     * idfxx::console::repl console({}, idfxx::console::repl::stdio);
     * @endcode
     *
     * @note Only available when building with ESP-IDF 6.1 or later.
     */
    static const stdio_t stdio;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates and starts a REPL over the active stdio transport.
     *
     * The REPL reads and writes through the stdio driver that is currently active,
     * such as UART or USB. It does not require transport-specific setup. The REPL
     * starts accepting input immediately upon construction.
     *
     * @code
     * idfxx::console::repl console({}, idfxx::console::repl::stdio);
     * @endcode
     *
     * @param cfg REPL configuration.
     * @param transport The @ref stdio tag.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled and building with
     * ESP-IDF 6.1 or later.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit repl(const config& cfg, stdio_t transport);
#endif

    /**
     * @brief Creates and starts a REPL over the active stdio transport.
     *
     * The REPL reads and writes through the stdio driver that is currently active,
     * such as UART or USB. It does not require transport-specific setup. The REPL
     * starts accepting input immediately.
     *
     * @param cfg REPL configuration.
     * @param transport The @ref stdio tag.
     * @return The new running REPL, or an error.
     * @retval invalid_state If another repl exists, or init() has initialized the console.
     * @note Only available when building with ESP-IDF 6.1 or later.
     */
    [[nodiscard]] static result<repl> make(const config& cfg, stdio_t transport);
#endif // Stdio

    // =========================================================================
    // Lifecycle
    // =========================================================================

    /**
     * @brief Destroys the REPL.
     *
     * Stops the REPL task and releases all resources.
     *
     * Do not destroy the REPL in a command handler that runs on the REPL's own task. The destructor
     * waits for that task to finish, so it would wait forever.
     */
    ~repl();

    repl(const repl&) = delete;
    repl& operator=(const repl&) = delete;

    /** @brief Move constructor. Transfers ownership of the REPL. */
    repl(repl&& other) noexcept;

    /** @brief Move assignment. Transfers ownership of the REPL. */
    repl& operator=(repl&& other) noexcept;

    /**
     * @brief Returns the underlying ESP-IDF REPL handle.
     * @return The esp_console_repl_t pointer, or nullptr if moved-from.
     */
    [[nodiscard]] esp_console_repl_t* idf_handle() const noexcept { return _handle; }

private:
    explicit repl(esp_console_repl_t* handle)
        : _handle(handle) {}

    void _stop_and_delete() noexcept;

    static result<esp_console_repl_config_t> _translate_config(const config& cfg);

    esp_console_repl_t* _handle = nullptr;
};

/// @cond INTERNAL
#if CONFIG_ESP_CONSOLE_USB_CDC || (defined(__DOXYGEN__) && SOC_USB_OTG_SUPPORTED)
inline constexpr repl::usb_cdc_t repl::usb_cdc{repl::_key{}};
#endif
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || (defined(__DOXYGEN__) && SOC_USB_SERIAL_JTAG_SUPPORTED)
inline constexpr repl::usb_serial_jtag_t repl::usb_serial_jtag{repl::_key{}};
#endif
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0) || defined(__DOXYGEN__)
inline constexpr repl::stdio_t repl::stdio{repl::_key{}};
#endif
/// @endcond

} // namespace idfxx::console

/** @} */ // end of idfxx_console

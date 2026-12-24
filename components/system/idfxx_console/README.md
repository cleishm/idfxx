# idfxx_console

Interactive console REPL and command management for ESP32.

## Features

- **REPL (Read-Eval-Print Loop)** over UART, USB CDC, USB Serial JTAG, or the active stdio
  transport (ESP-IDF 6.1+)
- **Command registration** with C++ callbacks (lambdas, captures) or raw function pointers
- **Global command registry** shared across all console transports
- **Built-in help command** with automatic registration
- **Low-level console API** for non-REPL command dispatch
- **RAII lifecycle management** for REPL instances

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  cleishm/idfxx_console:
    version: "^2.0.0"
```

Or add `idfxx_console` to the `REQUIRES` list in your component's `CMakeLists.txt`.

## Usage

### Exception-based API

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled:

```cpp
#include <idfxx/console>
#include <cstdio>

extern "C" void app_main() {
    using namespace idfxx::console;

    try {
        // Register commands
        register_command(
            {.name = "hello", .help = "Say hello"},
            [](int, char**) { std::printf("Hello!\n"); return 0; });

        register_help_command();

        // Create UART REPL (starts accepting input immediately)
        repl console({}, {});

    } catch (const std::system_error& e) {
        std::printf("Console error: %s\n", e.what());
    }
}
```

### Stdio REPL (ESP-IDF 6.1+)

With ESP-IDF 6.1 or later, a REPL can run on the stdio transport that is active:

```cpp
idfxx::console::repl console({}, idfxx::console::repl::stdio);
```

### Result-based API

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is *not* enabled:

```cpp
#include <idfxx/console>
#include <cstdio>

extern "C" void app_main() {
    using namespace idfxx::console;

    // Register commands
    auto r = try_register_command(
        {.name = "hello", .help = "Say hello"},
        [](int, char**) { std::printf("Hello!\n"); return 0; });
    if (!r) {
        std::printf("Failed to register command\n");
        return;
    }

    try_register_help_command();

    // Create UART REPL (starts accepting input immediately)
    auto console = repl::make({}, {});
    if (!console) {
        std::printf("Failed to create REPL\n");
        return;
    }
}
```

### Low-level Console (Non-REPL)

For programmatic command dispatch without an interactive REPL:

```cpp
#include <idfxx/console>

// Initialize the console
idfxx::console::init();

// Register commands
idfxx::console::register_command(
    {.name = "process", .help = "Process data"},
    [](int argc, char** argv) {
        // Process command arguments
        return 0;
    });

// Run commands programmatically
int ret = idfxx::console::run("process arg1 arg2");

// Clean up
idfxx::console::deinit();
```

## API Overview

### Command Registration

- `register_command(cmd, callback)` / `try_register_command(cmd, callback)` - Register with callback
  (such as a lambda or a function pointer)
- `deregister_command(name)` / `try_deregister_command(name)` - Remove a command
- `register_help_command()` / `try_register_help_command()` - Add built-in help
- `deregister_help_command()` / `try_deregister_help_command()` - Remove built-in help

### REPL

The second argument selects the transport. Pass a `uart_config` for UART, which has settings to
configure. Pass a tag for the other transports, which have no settings.

- `repl(config, uart_config)` / `repl::make(config, uart_config)` - Create and start UART REPL
  (`repl(config, {})` uses the defaults)
- `repl(config, repl::usb_cdc)` / `repl::make(config, repl::usb_cdc)` - Create and start USB CDC
  REPL
- `repl(config, repl::usb_serial_jtag)` / `repl::make(config, repl::usb_serial_jtag)` - Create and
  start USB Serial JTAG REPL
- `repl(config, repl::stdio)` / `repl::make(config, repl::stdio)` - Create and start a REPL on the
  active stdio transport (ESP-IDF 6.1+)

### Low-level Console

- `init(config)` / `try_init(config)` - Initialize console module
- `deinit()` / `try_deinit()` - Deinitialize console module
- `run(cmdline)` / `try_run(cmdline)` - Execute a command line string

## Error Handling

Console operations use error codes from `idfxx::errc`:

- `invalid_state` - Console not initialized, already initialized, or in use by a REPL
- `invalid_arg` - Invalid command name or empty command line, or an invalid REPL configuration (a
  `max_cmdline_length` of 0, or a UART pin set to `gpio::nc()`)
- `not_found` - Command not registered

All `try_*` methods return `idfxx::result<T>`. Exception-based methods (without `try_` prefix) throw
`std::system_error` when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.

## Important Notes

- **Global command registry**: Commands are registered globally. All REPLs and `run()` calls share
  the same registry.
- **Exceptions in handlers**: With exceptions enabled, an exception thrown by a command handler is
  logged and the command fails with status code 1. The REPL keeps running
- **String lifetime**: Command names, help text, and hint strings are copied internally and remain
  valid until deregistration.
- **REPL transports**: Only one of the UART, USB CDC and USB Serial JTAG transports is available at
  a time. Which one is available depends on the ESP-IDF console configuration, for example
  `CONFIG_ESP_CONSOLE_UART_DEFAULT` or `CONFIG_ESP_CONSOLE_USB_CDC`. The stdio transport
  (`repl::stdio`) is always available with ESP-IDF 6.1 or later. `repl(config, {})` selects UART,
  so it only compiles when UART is the console.
- **Non-copyable/move-only**: The `repl` class is non-copyable and move-only.
- **Automatic cleanup**: The `repl` destructor stops the REPL task and releases resources.

## License

Apache License 2.0 - see [LICENSE](LICENSE) for details.

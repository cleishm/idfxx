// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx console
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "test_cleanup.hpp"

#include <idfxx/console>
#include <idfxx/sched>

#include <chrono>
#include <esp_heap_caps.h>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <type_traits>
#include <unity.h>
#include <utility>

using namespace idfxx;
using namespace idfxx::console;
using namespace std::chrono_literals;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// command is not default constructible (the name must be set)
static_assert(!std::is_default_constructible_v<command>);

// repl is not default constructible
static_assert(!std::is_default_constructible_v<repl>);

// repl is not copyable
static_assert(!std::is_copy_constructible_v<repl>);
static_assert(!std::is_copy_assignable_v<repl>);

// repl is move-only
static_assert(std::is_move_constructible_v<repl>);
static_assert(std::is_move_assignable_v<repl>);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// Uses low-level init/run API to avoid REPL task conflicts in tests.
// =============================================================================

namespace {

// Whether a fixture initialized the console and has not deinitialized it yet.
bool& console_initialized() {
    static bool initialized = false;
    return initialized;
}

// Deinitializes the console if a fixture left it initialized. A failed assertion longjmps out of
// the test, and the fixture's destructor does not run. This function runs after every test, so that
// a failed test does not leave the console initialized for the tests after it.
void release_console() {
    if (console_initialized()) {
        console_initialized() = false;
        try_deinit();
    }
}

// Helper: initialize console, run test body, deinitialize
struct console_fixture {
    console_fixture() {
        idfxx::test::run_after_each_test(&release_console);
        auto r = try_init();
        console_initialized() = r.has_value();
        TEST_ASSERT_TRUE(r.has_value());
    }

    ~console_fixture() {
        console_initialized() = false;
        auto r = try_deinit();
        TEST_ASSERT_TRUE(r.has_value());
    }
};

} // namespace

TEST_CASE("console register and run command with lambda handler", "[idfxx][console]") {
    console_fixture fixture;

    int called_with_argc = -1;
    auto r = try_register_command(
        {.name = "testcmd", .help = "Test command"},
        [&called_with_argc](int argc, char** /*argv*/) {
            called_with_argc = argc;
            return 42;
        }
    );
    TEST_ASSERT_TRUE(r.has_value());

    auto run_result = try_run("testcmd");
    TEST_ASSERT_TRUE(run_result.has_value());
    TEST_ASSERT_EQUAL(42, *run_result);
    TEST_ASSERT_EQUAL(1, called_with_argc); // just the command name

    TEST_ASSERT_TRUE(try_deregister_command("testcmd").has_value());
}

TEST_CASE("console register and run command with non-capturing lambda", "[idfxx][console]") {
    console_fixture fixture;

    static int called = 0;
    called = 0;

    auto r = try_register_command(
        {.name = "noncap", .help = "Non-capturing lambda"},
        [](int /*argc*/, char** /*argv*/) -> int {
            called = 1;
            return 7;
        }
    );
    TEST_ASSERT_TRUE(r.has_value());

    auto run_result = try_run("noncap");
    TEST_ASSERT_TRUE(run_result.has_value());
    TEST_ASSERT_EQUAL(7, *run_result);
    TEST_ASSERT_EQUAL(1, called);

    TEST_ASSERT_TRUE(try_deregister_command("noncap").has_value());
}

TEST_CASE("console register help command", "[idfxx][console]") {
    console_fixture fixture;

    auto r = try_register_help_command();
    TEST_ASSERT_TRUE(r.has_value());

    // Running 'help' should succeed
    auto run_result = try_run("help");
    TEST_ASSERT_TRUE(run_result.has_value());
    TEST_ASSERT_EQUAL(0, *run_result);

    TEST_ASSERT_TRUE(try_deregister_help_command().has_value());
}

TEST_CASE("console deregister command then run returns not_found", "[idfxx][console]") {
    console_fixture fixture;

    auto r = try_register_command(
        {.name = "ephemeral", .help = "Will be removed"}, [](int, char**) { return 0; }
    );
    TEST_ASSERT_TRUE(r.has_value());

    // Should work before deregistration
    auto run_result = try_run("ephemeral");
    TEST_ASSERT_TRUE(run_result.has_value());

    // Deregister
    TEST_ASSERT_TRUE(try_deregister_command("ephemeral").has_value());

    // Should fail after deregistration
    auto run_result2 = try_run("ephemeral");
    TEST_ASSERT_FALSE(run_result2.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::not_found), run_result2.error().value());
}

namespace {

// Sets a flag when its last copy is destroyed. A handler captures it to show when the handler is
// destroyed.
std::shared_ptr<void> flag_on_destroy(bool& destroyed) {
    return {nullptr, [&destroyed](void*) { destroyed = true; }};
}

} // namespace

TEST_CASE(
    "console command that deregisters itself is destroyed after it returns",
    "[idfxx][console]"
) {
    console_fixture fixture;

    bool destroyed = false;
    bool deregistered = false;
    bool destroyed_in_handler = true;
    auto r = try_register_command(
        {.name = "once"}, [&, guard = flag_on_destroy(destroyed)](int, char**) {
            deregistered = try_deregister_command("once").has_value();
            destroyed_in_handler = destroyed;
            return 5;
        }
    );
    TEST_ASSERT_TRUE(r.has_value());

    auto first = try_run("once");
    TEST_ASSERT_TRUE(first.has_value());
    TEST_ASSERT_EQUAL(5, *first);
    TEST_ASSERT_TRUE(deregistered);
    TEST_ASSERT_FALSE(destroyed_in_handler);
    TEST_ASSERT_TRUE(destroyed);

    auto second = try_run("once");
    TEST_ASSERT_FALSE(second.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::not_found), second.error().value());
}

TEST_CASE(
    "console command that replaces itself is destroyed after it returns",
    "[idfxx][console]"
) {
    console_fixture fixture;

    bool destroyed = false;
    bool replaced = false;
    bool destroyed_in_handler = true;
    auto r = try_register_command(
        {.name = "swap"}, [&, guard = flag_on_destroy(destroyed)](int, char**) {
            replaced =
                try_register_command({.name = "swap"}, [](int, char**) { return 2; }).has_value();
            destroyed_in_handler = destroyed;
            return 1;
        }
    );
    TEST_ASSERT_TRUE(r.has_value());

    auto first = try_run("swap");
    TEST_ASSERT_TRUE(first.has_value());
    TEST_ASSERT_EQUAL(1, *first);
    TEST_ASSERT_TRUE(replaced);
    TEST_ASSERT_FALSE(destroyed_in_handler);
    TEST_ASSERT_TRUE(destroyed);

    auto second = try_run("swap");
    TEST_ASSERT_TRUE(second.has_value());
    TEST_ASSERT_EQUAL(2, *second);
}

TEST_CASE("console deinit destroys the handlers of all commands", "[idfxx][console]") {
    bool destroyed = false;
    {
        console_fixture fixture;
        auto r = try_register_command(
            {.name = "leftover"}, [guard = flag_on_destroy(destroyed)](int, char**) { return 0; }
        );
        TEST_ASSERT_TRUE(r.has_value());
        TEST_ASSERT_FALSE(destroyed);
    }
    TEST_ASSERT_TRUE(destroyed);
}

#if CONFIG_ESP_CONSOLE_UART_DEFAULT || CONFIG_ESP_CONSOLE_UART_CUSTOM
// The REPL uses uart1, so that it does not take over the console that the test app writes to.
TEST_CASE("console repl is deleted once when it is destroyed", "[idfxx][console]") {
    // The second pass shows that the first one released the console and the UART
    for (int i = 0; i < 2; ++i) {
        bool destroyed = false;
        {
            auto r = repl::make({}, {.port = uart_port::uart1});
            TEST_ASSERT_TRUE(r.has_value());
            auto reg = try_register_command(
                {.name = "leftover"},
                [guard = flag_on_destroy(destroyed)](int, char**) { return 0; }
            );
            TEST_ASSERT_TRUE(reg.has_value());
            TEST_ASSERT_FALSE(destroyed);
        }
        TEST_ASSERT_TRUE(destroyed);
        TEST_ASSERT_TRUE(heap_caps_check_integrity_all(true));
    }
}
#endif // UART

TEST_CASE("console register rejects an empty command name", "[idfxx][console]") {
    console_fixture fixture;

    auto r = try_register_command({.name = ""}, [](int, char**) { return 0; });
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), r.error().value());
}

TEST_CASE("console register rejects a command name containing a space", "[idfxx][console]") {
    console_fixture fixture;

    auto r = try_register_command({.name = "two words"}, [](int, char**) { return 0; });
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), r.error().value());

    auto run_result = try_run("two");
    TEST_ASSERT_FALSE(run_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::not_found), run_result.error().value());
}

TEST_CASE("console run unknown command returns not_found", "[idfxx][console]") {
    console_fixture fixture;

    auto run_result = try_run("nonexistent_command");
    TEST_ASSERT_FALSE(run_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::not_found), run_result.error().value());
}

TEST_CASE("console run empty string returns invalid_arg", "[idfxx][console]") {
    console_fixture fixture;

    auto run_result = try_run("");
    TEST_ASSERT_FALSE(run_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), run_result.error().value());
}

TEST_CASE("console lambda with captures works", "[idfxx][console]") {
    console_fixture fixture;

    std::string captured_value = "hello";
    auto r = try_register_command(
        {.name = "capture_test"},
        [&captured_value](int, char**) {
            captured_value = "modified";
            return 0;
        }
    );
    TEST_ASSERT_TRUE(r.has_value());

    auto run_result = try_run("capture_test");
    TEST_ASSERT_TRUE(run_result.has_value());
    TEST_ASSERT_EQUAL_STRING("modified", captured_value.c_str());

    TEST_ASSERT_TRUE(try_deregister_command("capture_test").has_value());
}

TEST_CASE("console command receives arguments", "[idfxx][console]") {
    console_fixture fixture;

    static int received_argc = 0;
    static char received_arg1[64] = {};
    received_argc = 0;
    received_arg1[0] = '\0';

    auto r = try_register_command(
        {.name = "argtest"},
        [](int argc, char** argv) -> int {
            received_argc = argc;
            if (argc > 1) {
                snprintf(received_arg1, sizeof(received_arg1), "%s", argv[1]);
            }
            return 0;
        }
    );
    TEST_ASSERT_TRUE(r.has_value());

    auto run_result = try_run("argtest myarg");
    TEST_ASSERT_TRUE(run_result.has_value());
    TEST_ASSERT_EQUAL(2, received_argc);
    TEST_ASSERT_EQUAL_STRING("myarg", received_arg1);

    TEST_ASSERT_TRUE(try_deregister_command("argtest").has_value());
}

TEST_CASE("console config default values", "[idfxx][console]") {
    console::config cfg{};
    TEST_ASSERT_EQUAL(256, cfg.max_cmdline_length);
    TEST_ASSERT_EQUAL(32, cfg.max_cmdline_args);
    TEST_ASSERT_EQUAL(39, cfg.hint_color);
    TEST_ASSERT_FALSE(cfg.hint_bold);
}

TEST_CASE("console repl config default values", "[idfxx][console]") {
    repl::config cfg{};
    TEST_ASSERT_EQUAL(32, cfg.max_history_len);
    TEST_ASSERT_EQUAL(4096, cfg.task_stack_size);
    TEST_ASSERT_EQUAL(2, cfg.priority.value());
    TEST_ASSERT_FALSE(cfg.core_affinity.has_value());
    TEST_ASSERT_FALSE(cfg.prompt.has_value());
    TEST_ASSERT_FALSE(cfg.max_cmdline_length.has_value());
}

namespace {

// A transport tag must not be constructible from `{}`, so that `repl({}, {})`
// unambiguously selects the UART transport.
template<typename T>
concept direct_constructible_from_empty_braces = requires { T{}; };

template<typename T>
concept convertible_from_empty_braces = requires(void (*fn)(T)) { fn({}); };

} // namespace

#if CONFIG_ESP_CONSOLE_UART_DEFAULT || CONFIG_ESP_CONSOLE_UART_CUSTOM
// `{}` selects the UART transport
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
static_assert(std::is_constructible_v<repl, const repl::config&, const repl::uart_config&>);
#endif
static_assert(std::is_same_v<decltype(repl::make({}, {})), result<repl>>);
#endif // UART

#if CONFIG_ESP_CONSOLE_USB_CDC
static_assert(std::is_empty_v<repl::usb_cdc_t>);
static_assert(!std::is_default_constructible_v<repl::usb_cdc_t>);
static_assert(!direct_constructible_from_empty_braces<repl::usb_cdc_t>);
static_assert(!convertible_from_empty_braces<repl::usb_cdc_t>);
static_assert(std::is_same_v<decltype(repl::usb_cdc), const repl::usb_cdc_t>);
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
static_assert(std::is_constructible_v<repl, const repl::config&, repl::usb_cdc_t>);
#endif
static_assert(std::is_same_v<decltype(repl::make(repl::config{}, repl::usb_cdc)), result<repl>>);
#endif // USB CDC

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
static_assert(std::is_empty_v<repl::usb_serial_jtag_t>);
static_assert(!std::is_default_constructible_v<repl::usb_serial_jtag_t>);
static_assert(!direct_constructible_from_empty_braces<repl::usb_serial_jtag_t>);
static_assert(!convertible_from_empty_braces<repl::usb_serial_jtag_t>);
static_assert(std::is_same_v<decltype(repl::usb_serial_jtag), const repl::usb_serial_jtag_t>);
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
static_assert(std::is_constructible_v<repl, const repl::config&, repl::usb_serial_jtag_t>);
#endif
static_assert(std::is_same_v<decltype(repl::make(repl::config{}, repl::usb_serial_jtag)), result<repl>>);
#endif // USB Serial JTAG

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
static_assert(std::is_empty_v<repl::stdio_t>);
static_assert(!std::is_default_constructible_v<repl::stdio_t>);
static_assert(!direct_constructible_from_empty_braces<repl::stdio_t>);
static_assert(!convertible_from_empty_braces<repl::stdio_t>);
static_assert(std::is_same_v<decltype(repl::stdio), const repl::stdio_t>);
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
static_assert(std::is_constructible_v<repl, const repl::config&, repl::stdio_t>);
#endif
static_assert(std::is_same_v<decltype(repl::make(repl::config{}, repl::stdio)), result<repl>>);
#endif // stdio

#if CONFIG_ESP_CONSOLE_UART_DEFAULT || CONFIG_ESP_CONSOLE_UART_CUSTOM
TEST_CASE("console uart_config default values", "[idfxx][console]") {
    repl::uart_config cfg{};
    TEST_ASSERT_EQUAL(static_cast<int>(repl::default_uart_port), static_cast<int>(cfg.port));
    TEST_ASSERT_EQUAL(CONFIG_ESP_CONSOLE_UART_BAUDRATE, cfg.baud_rate);
    TEST_ASSERT_FALSE(cfg.tx_gpio.has_value());
    TEST_ASSERT_FALSE(cfg.rx_gpio.has_value());
}

namespace {

// A failed assertion longjmps out of the test, and destructors do not run. The REPLs are held here
// instead, and release_held_repls() runs after every test, so that a failed test does not leave a
// REPL running for the tests after it.
std::optional<result<repl>>& held_repl() {
    static std::optional<result<repl>> r;
    return r;
}

std::optional<result<repl>>& held_repl2() {
    static std::optional<result<repl>> r;
    return r;
}

void release_held_repls() {
    held_repl2().reset();
    held_repl().reset();
}

// Holds the result of creating a REPL until the test ends, and returns it.
result<repl>& hold_repl(result<repl> r) {
    idfxx::test::run_after_each_test(&release_held_repls);
    return held_repl().emplace(std::move(r));
}

} // namespace

TEST_CASE("console repl make rejects invalid config", "[idfxx][console]") {
    auto& zero_cmdline = hold_repl(repl::make({.max_cmdline_length = 0}, {}));
    TEST_ASSERT_FALSE(zero_cmdline.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), zero_cmdline.error().value());

    auto& nc_tx = held_repl2().emplace(repl::make({}, {.tx_gpio = idfxx::gpio::nc()}));
    TEST_ASSERT_FALSE(nc_tx.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), nc_tx.error().value());
}

// The REPLs use uart1, so that they do not take over the console that the test app writes to.
TEST_CASE("console repl can be destroyed before its task has run", "[idfxx][console]") {
    // The task of the REPL has the lowest priority, so it does not run before the destructor starts
    for (int i = 0; i < 5; ++i) {
        auto r = repl::make({.priority = 0, .core_affinity = core_id::core_0}, {.port = uart_port::uart1});
        TEST_ASSERT_TRUE(r.has_value());
    }
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(heap_caps_check_integrity_all(true));
}

TEST_CASE("console repl keeps running when another one is created", "[idfxx][console]") {
    TEST_ASSERT_TRUE(hold_repl(repl::make({}, {.port = uart_port::uart1})).has_value());
    TEST_ASSERT_TRUE(try_register_command({.name = "kept"}, [](int, char**) { return 7; }).has_value());

    auto& second = held_repl2().emplace(repl::make({}, {.port = uart_port::uart1}));
    TEST_ASSERT_FALSE(second.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), second.error().value());
    auto init = try_init();
    TEST_ASSERT_FALSE(init.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), init.error().value());
    auto deinit = try_deinit();
    TEST_ASSERT_FALSE(deinit.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_state), deinit.error().value());

    TEST_ASSERT_EQUAL(7, try_run("kept").value_or(-1));
    TEST_ASSERT_EQUAL(0, try_run("help").value_or(-1));

    // The console is free again after the first REPL is destroyed
    release_held_repls();
    TEST_ASSERT_TRUE(try_init().has_value());
    TEST_ASSERT_TRUE(try_deinit().has_value());
}

TEST_CASE("console help command replaces and is replaced by a command", "[idfxx][console]") {
    TEST_ASSERT_TRUE(try_init().has_value());
    int calls = 0;
    bool destroyed = false;
    TEST_ASSERT_TRUE(try_register_help_command().has_value());
    TEST_ASSERT_TRUE(try_register_command(
        {.name = "help"},
        [&calls, guard = flag_on_destroy(destroyed)](int, char**) {
            ++calls;
            return 5;
        }
    ).has_value());
    TEST_ASSERT_EQUAL(5, try_run("help").value_or(-1));
    TEST_ASSERT_EQUAL(1, calls);

    TEST_ASSERT_TRUE(try_register_help_command().has_value());
    TEST_ASSERT_TRUE(destroyed);
    TEST_ASSERT_EQUAL(0, try_run("help").value_or(-1));
    TEST_ASSERT_EQUAL(1, calls);
    TEST_ASSERT_TRUE(try_deinit().has_value());
}

TEST_CASE("console help command does not leak when it is registered again", "[idfxx][console]") {
    const auto use_console = [] {
        TEST_ASSERT_TRUE(try_init().has_value());
        TEST_ASSERT_TRUE(try_register_help_command().has_value());
        TEST_ASSERT_TRUE(try_register_help_command().has_value());
        TEST_ASSERT_TRUE(try_deinit().has_value());
    };
    use_console(); // Allocations that are kept, such as locks, happen here
    idfxx::delay(50ms); // Lets the idle task free the stack of an earlier test's task
    const auto before = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    for (int i = 0; i < 10; ++i) {
        use_console();
    }
    TEST_ASSERT_EQUAL(before, heap_caps_get_free_size(MALLOC_CAP_DEFAULT));
}

TEST_CASE("console repl is deleted when the help command is not registered", "[idfxx][console]") {
    const auto create_repl = [] {
        TEST_ASSERT_TRUE(hold_repl(repl::make({}, {.port = uart_port::uart1})).has_value());
    };

    create_repl();
    TEST_ASSERT_TRUE(try_deregister_help_command().has_value());
    auto again = try_deregister_help_command();
    TEST_ASSERT_FALSE(again.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), again.error().value());
    release_held_repls();

    // Each creation shows that the REPL before it released the console and the UART
    create_repl();
    TEST_ASSERT_TRUE(try_deregister_command("help").has_value());
    release_held_repls();

    // Another command named "help" takes the place of the built-in one
    create_repl();
    TEST_ASSERT_TRUE(try_deregister_help_command().has_value());
    bool destroyed = false;
    auto custom = try_register_command(
        {.name = "help"}, [guard = flag_on_destroy(destroyed)](int, char**) { return 0; }
    );
    TEST_ASSERT_TRUE(custom.has_value());
    release_held_repls();
    TEST_ASSERT_TRUE(destroyed);

    // The console is deinitialized, so it can be initialized again
    create_repl();
    TEST_ASSERT_TRUE(try_deregister_help_command().has_value());
    TEST_ASSERT_TRUE(try_register_help_command().has_value());
    release_held_repls();
    TEST_ASSERT_TRUE(try_init().has_value());
    TEST_ASSERT_TRUE(try_deinit().has_value());
    TEST_ASSERT_TRUE(heap_caps_check_integrity_all(true));
}
#endif // UART

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS

TEST_CASE("console register_command with exception API", "[idfxx][console]") {
    console_fixture fixture;

    bool called = false;
    register_command({.name = "exc_test", .help = "Exception test"}, [&called](int, char**) {
        called = true;
        return 0;
    });

    int ret = run("exc_test");
    TEST_ASSERT_EQUAL(0, ret);
    TEST_ASSERT_TRUE(called);

    deregister_command("exc_test");
}

TEST_CASE("console register_command throws on an invalid command name", "[idfxx][console]") {
    console_fixture fixture;

    bool threw = false;
    try {
        register_command({.name = "bad name"}, [](int, char**) { return 0; });
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL(std::to_underlying(errc::invalid_arg), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);
}

TEST_CASE("console run throws on unknown command", "[idfxx][console]") {
    console_fixture fixture;

    bool threw = false;
    try {
        run("nonexistent_exc_cmd");
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL(std::to_underlying(errc::not_found), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);
}

TEST_CASE("console command fails with status 1 when its handler throws", "[idfxx][console][exceptions]") {
    console_fixture fixture;

    int calls = 0;
    auto r = try_register_command({.name = "throw_syserr"}, [&calls](int, char**) -> int {
        ++calls;
        throw std::system_error(make_error_code(errc::invalid_state));
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = try_register_command({.name = "throw_exc"}, [&calls](int, char**) -> int {
        ++calls;
        throw std::runtime_error("boom");
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = try_register_command({.name = "throw_int"}, [&calls](int, char**) -> int {
        ++calls;
        throw 42;
    });
    TEST_ASSERT_TRUE(r.has_value());
    r = try_register_command({.name = "ok_cmd"}, [](int, char**) { return 7; });
    TEST_ASSERT_TRUE(r.has_value());

    for (const char* cmd : {"throw_syserr", "throw_exc", "throw_int"}) {
        auto run_result = try_run(cmd);
        TEST_ASSERT_TRUE(run_result.has_value());
        TEST_ASSERT_EQUAL(1, *run_result);
    }
    TEST_ASSERT_EQUAL(3, calls);

    // Other commands still run normally
    auto ok_result = try_run("ok_cmd");
    TEST_ASSERT_TRUE(ok_result.has_value());
    TEST_ASSERT_EQUAL(7, *ok_result);

    TEST_ASSERT_TRUE(try_deregister_command("throw_syserr").has_value());
    TEST_ASSERT_TRUE(try_deregister_command("throw_exc").has_value());
    TEST_ASSERT_TRUE(try_deregister_command("throw_int").has_value());
    TEST_ASSERT_TRUE(try_deregister_command("ok_cmd").has_value());
}

#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

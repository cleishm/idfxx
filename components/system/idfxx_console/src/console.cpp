// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/console>
#include <idfxx/sched>

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>

namespace {
const char* TAG = "idfxx::console";
}

namespace idfxx::console {
namespace {

// Context stored for each registered command. The storage owns it while the command is registered.
// The trampoline shares the ownership during a call, so a command can deregister or replace itself.
struct command_context : std::enable_shared_from_this<command_context> {
    handler callback; // null for raw function pointer commands
    std::string name; // stored copy (must live until deregister/deinit)
    std::string help; // stored copy
    std::string hint; // stored copy
};

// What initialized the ESP-IDF console, which exists only once
enum class console_owner { none, init, repl };

// Global storage for command contexts and the state of the console
struct command_storage {
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<command_context>, std::less<>> contexts;
    // Whether the console has a command named "help" and ESP-IDF holds the arguments of its
    // built-in help command. esp_console_deregister_help_command() needs both. It fails without the
    // command, and before ESP-IDF 5.5.6 it frees the arguments again if they were already freed.
    bool help_registered = false;
    console_owner owner = console_owner::none;
    // The history path of the REPL. ESP-IDF keeps a pointer to its characters and uses it until the
    // REPL is deleted. Only the owner of the console changes it.
    std::string history_path;
};

command_storage storage;

// Releases every context. Call this after the console is deinitialized, because ESP-IDF's command
// list points to the strings in the contexts. The contexts are destroyed without the mutex held,
// because the destructor of a handler can call this component.
void release_command_contexts() {
    decltype(storage.contexts) released;
    std::lock_guard lock(storage.mutex);
    released.swap(storage.contexts);
}

// Records whether the built-in help command is registered, and returns the previous value.
bool exchange_help_registered(bool registered) {
    std::lock_guard lock(storage.mutex);
    return std::exchange(storage.help_registered, registered);
}

// Makes the caller the owner of the console. Returns false if the console already has an owner.
bool claim_console(console_owner owner) {
    std::lock_guard lock(storage.mutex);
    if (storage.owner != console_owner::none) {
        return false;
    }
    storage.owner = owner;
    return true;
}

void release_console() {
    std::lock_guard lock(storage.mutex);
    storage.owner = console_owner::none;
}

bool repl_owns_console() {
    std::lock_guard lock(storage.mutex);
    return storage.owner == console_owner::repl;
}

// Deregisters the built-in help command if it is registered, which also frees its arguments.
void release_help_command() {
    if (exchange_help_registered(false)) {
        esp_console_deregister_help_command();
    }
}

// Creates a REPL with create(), and starts it. If the REPL does not start, it is deleted.
template<typename Create>
result<esp_console_repl_t*>
start_repl(const repl::config& cfg, esp_console_repl_config_t& idf_cfg, Create create) {
    auto history_path = cfg.history_save_path.string();
    // ESP-IDF copies the prompt
    std::string prompt{cfg.prompt.value_or(std::string_view{})};
    // If the console is in use, the creation fails, but it also deinitializes the console.
    // espressif/esp-idf#19774 is a pending fix for this. The claim must stay with the fix, because
    // it also protects the history path.
    if (!claim_console(console_owner::repl)) {
        return error(errc::invalid_state);
    }
    storage.history_path = std::move(history_path);
    idf_cfg.history_save_path =
        storage.history_path.empty() ? nullptr : storage.history_path.c_str();
    idf_cfg.prompt = cfg.prompt ? prompt.c_str() : nullptr;

    // The creation registers the help command, which leaks its arguments if it is registered
    // already. espressif/esp-idf#19774 is a pending fix for this. When every supported version has
    // the fix, only call exchange_help_registered(false) here.
    release_help_command();
    esp_console_repl_t* handle = nullptr;
    auto err = create(&handle);
    if (err == ESP_OK) {
        err = esp_console_start_repl(handle);
        if (err != ESP_OK) {
            handle->del(handle);
        }
    }
    if (err != ESP_OK) {
        release_console();
        return error(err);
    }
    exchange_help_registered(true);
    return handle;
}

// Waits until the task of the REPL holds the REPL's mutex. The deletion of a REPL waits for this
// mutex to find out that the task has finished. If the task has not run yet, the deletion does not
// wait, and the task then uses the deleted REPL.
//
// The task takes the mutex right after it takes the notification that starts it, and does not block
// in between. It therefore holds the mutex once it is blocked. A task that never blocks holds the
// mutex if it has run for a few ticks after it took the notification.
//
// ESP-IDF 6.2 always waits for the end of a started task (espressif/esp-idf@4532e7e8c84). When the
// minimum is ESP-IDF 6.2, remove this function and its call.
void wait_for_repl_task() {
    // ESP-IDF gives the task this name, and does not give access to the task's handle
    const std::string name{"console_repl", 0, configMAX_TASK_NAME_LEN - 1};
    for (int started_ticks = 0; started_ticks < 10;) {
        // Found again each time, because the task of an earlier REPL can still be ending
        auto task = xTaskGetHandle(name.c_str());
        if (task == nullptr) {
            return;
        }
        auto state = eTaskGetState(task);
        if (state != eReady && state != eRunning) {
            return;
        }
        // Clears no bits, and returns the value
        if (ulTaskNotifyValueClear(task, 0) == 0) {
            ++started_ticks;
        }
        idfxx::delay(idfxx::next_tick);
    }
}

// Trampoline function that ESP-IDF calls for handler-based commands
int command_trampoline(void* context, int argc, char** argv) {
    // Keeps the context alive if the handler deregisters or replaces its command
    auto ctx = static_cast<command_context*>(context)->shared_from_this();
    // If the handler throws, the exception is logged and the command fails
    auto res = invoke_guarded(TAG, "Command handler", [&] { return ctx->callback(argc, argv); });
    return res.value_or(1);
}

} // namespace

// =============================================================================
// Command registration
// =============================================================================

result<void> try_register_command(const command& cmd, handler callback) {
    if (cmd.name->empty() || cmd.name->find(' ') != std::string_view::npos) {
        ESP_LOGD(TAG, "Field 'name' has an invalid value");
        return error(errc::invalid_arg);
    }

    auto ctx = std::make_shared<command_context>();
    ctx->callback = std::move(callback);
    ctx->name = std::string{*cmd.name};
    ctx->help = std::string{cmd.help};
    ctx->hint = std::string{cmd.hint};

    esp_console_cmd_t idf_cmd{};
    idf_cmd.command = ctx->name.c_str();
    idf_cmd.help = ctx->help.empty() ? nullptr : ctx->help.c_str();
    idf_cmd.hint = ctx->hint.empty() ? nullptr : ctx->hint.c_str();
    idf_cmd.func = nullptr;
    idf_cmd.argtable = cmd.argtable;
    idf_cmd.func_w_context = command_trampoline;
    idf_cmd.context = ctx.get();

    // ESP-IDF would keep the function of a command that is replaced, and call both functions.
    // espressif/esp-idf#19774 is a pending fix for this. When every supported version has the fix,
    // only a command with the name "help" needs this call, because it clears help_registered.
    std::ignore = try_deregister_command(*cmd.name);
    auto err = esp_console_cmd_register(&idf_cmd);
    if (err != ESP_OK) {
        return error(err);
    }

    // A context that is still stored under the name is destroyed when ctx goes out of scope, after
    // the mutex is released
    std::lock_guard lock(storage.mutex);
    storage.contexts[ctx->name].swap(ctx);
    return {};
}

result<void> try_deregister_command(std::string_view name) {
    std::string name_str{name};
    // The help command has its own function, which also frees the command's arguments
    auto err = name == "help" && exchange_help_registered(false)
        ? esp_console_deregister_help_command()
        : esp_console_cmd_deregister(name_str.c_str());
    if (err != ESP_OK) {
        return error(err);
    }

    // Declared before the lock, so that the context is destroyed after the mutex is released
    decltype(storage.contexts)::node_type removed;
    std::lock_guard lock(storage.mutex);
    removed = storage.contexts.extract(name_str);
    return {};
}

result<void> try_register_help_command() {
    // ESP-IDF would keep the function of a command that is replaced, and leak the arguments of its
    // own help command. espressif/esp-idf#19774 is a pending fix for this. The call must stay with
    // the fix, because it also releases the context of a command that is replaced.
    std::ignore = try_deregister_command("help");
    auto err = esp_console_register_help_command();
    if (err != ESP_OK) {
        return error(err);
    }
    exchange_help_registered(true);
    return {};
}

result<void> try_deregister_help_command() {
    return try_deregister_command("help");
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
void register_command(const command& cmd, handler callback) {
    unwrap(try_register_command(cmd, std::move(callback)));
}

void deregister_command(std::string_view name) {
    unwrap(try_deregister_command(name));
}

void register_help_command() {
    unwrap(try_register_help_command());
}

void deregister_help_command() {
    unwrap(try_deregister_help_command());
}
#endif

// =============================================================================
// Low-level console (non-REPL)
// =============================================================================

result<void> try_init(const config& cfg) {
    esp_console_config_t idf_cfg{};
    idf_cfg.max_cmdline_length = cfg.max_cmdline_length;
    idf_cfg.max_cmdline_args = cfg.max_cmdline_args;
    idf_cfg.heap_alloc_caps = MALLOC_CAP_DEFAULT;
    idf_cfg.hint_color = cfg.hint_color;
    idf_cfg.hint_bold = cfg.hint_bold ? 1 : 0;

    if (!claim_console(console_owner::init)) {
        return error(errc::invalid_state);
    }
    auto err = esp_console_init(&idf_cfg);
    if (err != ESP_OK) {
        release_console();
    }
    return wrap(err);
}

result<void> try_deinit() {
    if (repl_owns_console()) {
        return error(errc::invalid_state);
    }
    release_help_command();
    auto err = esp_console_deinit();
    if (err != ESP_OK) {
        return error(err);
    }
    release_command_contexts();
    release_console();
    return {};
}

result<int> try_run(std::string_view cmdline) {
    // esp_console_run needs a mutable copy (it modifies the string in place)
    std::string cmdline_str{cmdline};
    int ret = 0;
    auto err = esp_console_run(cmdline_str.c_str(), &ret);
    if (err != ESP_OK) {
        return error(err);
    }
    return ret;
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
void init(const config& cfg) {
    unwrap(try_init(cfg));
}

void deinit() {
    unwrap(try_deinit());
}

int run(std::string_view cmdline) {
    return unwrap(try_run(cmdline));
}
#endif

// =============================================================================
// REPL config translation
// =============================================================================

result<esp_console_repl_config_t> repl::_translate_config(const config& cfg) {
    if (cfg.max_cmdline_length == 0u) {
        return error(errc::invalid_arg);
    }

    esp_console_repl_config_t idf_cfg = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    idf_cfg.max_history_len = static_cast<uint32_t>(cfg.max_history_len);
    idf_cfg.task_stack_size = static_cast<uint32_t>(cfg.task_stack_size);
    idf_cfg.task_priority = static_cast<uint32_t>(cfg.priority.value());
    idf_cfg.task_core_id = cfg.core_affinity.has_value()
        ? static_cast<BaseType_t>(*cfg.core_affinity)
        : tskNO_AFFINITY;
    if (cfg.max_cmdline_length) {
        idf_cfg.max_cmdline_length = *cfg.max_cmdline_length;
    }
    // start_repl() sets history_save_path and prompt
    return idf_cfg;
}

// =============================================================================
// REPL UART transport
// =============================================================================

#if CONFIG_ESP_CONSOLE_UART_DEFAULT || CONFIG_ESP_CONSOLE_UART_CUSTOM

result<repl> repl::make(const config& cfg, const uart_config& uart) {
    if ((uart.tx_gpio && !uart.tx_gpio->is_connected()) ||
        (uart.rx_gpio && !uart.rx_gpio->is_connected())) {
        return error(errc::invalid_arg);
    }

    auto translated = _translate_config(cfg);
    if (!translated) {
        return error(translated.error());
    }
    auto& idf_cfg = *translated;

    esp_console_dev_uart_config_t dev_cfg{};
    dev_cfg.channel = static_cast<int>(uart.port);
    dev_cfg.baud_rate = uart.baud_rate;
    // -1 keeps the port's default pin
    dev_cfg.tx_gpio_num = uart.tx_gpio ? uart.tx_gpio->num() : -1;
    dev_cfg.rx_gpio_num = uart.rx_gpio ? uart.rx_gpio->num() : -1;

    return start_repl(
               cfg, idf_cfg, [&](esp_console_repl_t** handle) {
                   return esp_console_new_repl_uart(&dev_cfg, &idf_cfg, handle);
               }
    ).transform([](esp_console_repl_t* handle) { return repl(handle); });
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
repl::repl(const config& cfg, const uart_config& uart)
    : repl(unwrap(make(cfg, uart))) {}
#endif

#endif // UART

// =============================================================================
// REPL USB CDC transport
// =============================================================================

#if CONFIG_ESP_CONSOLE_USB_CDC

result<repl> repl::make(const config& cfg, usb_cdc_t /*transport*/) {
    auto translated = _translate_config(cfg);
    if (!translated) {
        return error(translated.error());
    }
    auto& idf_cfg = *translated;

    esp_console_dev_usb_cdc_config_t dev_cfg = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();

    return start_repl(
               cfg, idf_cfg, [&](esp_console_repl_t** handle) {
                   return esp_console_new_repl_usb_cdc(&dev_cfg, &idf_cfg, handle);
               }
    ).transform([](esp_console_repl_t* handle) { return repl(handle); });
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
repl::repl(const config& cfg, usb_cdc_t transport)
    : repl(unwrap(make(cfg, transport))) {}
#endif

#endif // USB CDC

// =============================================================================
// REPL USB Serial JTAG transport
// =============================================================================

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG

result<repl> repl::make(const config& cfg, usb_serial_jtag_t /*transport*/) {
    auto translated = _translate_config(cfg);
    if (!translated) {
        return error(translated.error());
    }
    auto& idf_cfg = *translated;

    esp_console_dev_usb_serial_jtag_config_t dev_cfg =
        ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();

    return start_repl(
               cfg, idf_cfg, [&](esp_console_repl_t** handle) {
                   return esp_console_new_repl_usb_serial_jtag(&dev_cfg, &idf_cfg, handle);
               }
    ).transform([](esp_console_repl_t* handle) { return repl(handle); });
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
repl::repl(const config& cfg, usb_serial_jtag_t transport)
    : repl(unwrap(make(cfg, transport))) {}
#endif

#endif // USB Serial JTAG

// =============================================================================
// REPL stdio transport
// =============================================================================

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)

result<repl> repl::make(const config& cfg, stdio_t /*transport*/) {
    auto translated = _translate_config(cfg);
    if (!translated) {
        return error(translated.error());
    }
    auto& idf_cfg = *translated;

    return start_repl(
               cfg, idf_cfg, [&](esp_console_repl_t** handle) {
                   return esp_console_new_repl_stdio(&idf_cfg, handle);
               }
    ).transform([](esp_console_repl_t* handle) { return repl(handle); });
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
repl::repl(const config& cfg, stdio_t transport)
    : repl(unwrap(make(cfg, transport))) {}
#endif

#endif // Stdio

// =============================================================================
// REPL lifecycle
// =============================================================================

repl::repl(repl&& other) noexcept
    : _handle(std::exchange(other._handle, nullptr)) {}

repl& repl::operator=(repl&& other) noexcept {
    if (this != &other) {
        _stop_and_delete();
        _handle = std::exchange(other._handle, nullptr);
    }
    return *this;
}

repl::~repl() {
    _stop_and_delete();
}

void repl::_stop_and_delete() noexcept {
    if (_handle != nullptr) {
        wait_for_repl_task();
        // ESP-IDF deregisters the help command when it stops the REPL, and does not delete the REPL
        // if that fails. If the registration fails here, the stop fails too, and logs the error.
        if (!exchange_help_registered(false)) {
            esp_console_register_help_command();
        }
        // This also deletes the REPL and deinitializes the console
        auto err = esp_console_stop_repl(_handle);
        if (err != ESP_OK) {
            auto msg = make_error_code(err).message();
            ESP_LOGE(TAG, "Failed to stop REPL: %s", msg.c_str());
            return;
        }
        release_command_contexts();
        release_console();
    }
}

} // namespace idfxx::console

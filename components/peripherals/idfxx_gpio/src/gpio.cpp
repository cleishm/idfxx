// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/gpio>
#include <idfxx/memory>

#include <algorithm>
#include <atomic>
#include <driver/gpio.h>
#include <esp_idf_version.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>

#if CONFIG_GPIO_CTRL_FUNC_IN_IRAM
#define GPIO_CTRL_ATTR IRAM_ATTR
#else
#define GPIO_CTRL_ATTR
#endif

namespace {
const char* TAG = "idfxx::gpio";
}

namespace idfxx {
namespace {

void trampoline(void* arg);

struct raw_entry {
    uint32_t id;
    void (*fn)(void*);
    void* arg;
    bool active;
};

struct functional_entry {
    uint32_t id;
    std::move_only_function<void() const> fn;
    bool active;
};

struct gpio_handlers {
    std::vector<raw_entry, dram_allocator<raw_entry>> raw;
    std::vector<functional_entry> functional;
    std::atomic<bool> activated{false};

    inline gpio_num_t num() const;
    void reserve();
    result<void> activate(uint32_t id);
    void erase(uint32_t id);
    bool compact();
};

constexpr size_t GPIO_MAX = GPIO_NUM_MAX;
gpio_handlers handlers[GPIO_MAX];

gpio_num_t gpio_handlers::num() const {
    return static_cast<gpio_num_t>(this - handlers);
}

bool gpio_handlers::compact() {
    std::erase_if(raw, [](const raw_entry& e) { return !e.active; });
    std::erase_if(functional, [](const functional_entry& e) { return !e.active; });
    if (raw.empty() && functional.empty()) {
        activated.store(false, std::memory_order_relaxed);
        return true;
    }
    return false;
}

uint32_t next_id = 1;
bool iram_isr = false;
portMUX_TYPE handlers_mux = portMUX_INITIALIZER_UNLOCKED;
portMUX_TYPE active_mux = portMUX_INITIALIZER_UNLOCKED;

// Makes each change of a pin's interrupt and wake-up settings atomic. One
// register holds all of them, and ESP-IDF enables and disables the interrupt
// without a lock. Such a change could otherwise undo a change that another task
// or an ISR makes at the same time. Taken after `handlers_mux`.
portMUX_TYPE settings_mux = portMUX_INITIALIZER_UNLOCKED;

// Allocates before the ISR is registered, so that the first handler additions
// don't allocate inside the critical section.
void gpio_handlers::reserve() {
    if (!activated.load(std::memory_order_relaxed)) {
        raw.reserve(2);
        functional.reserve(2);
    }
}

// Registers the ISR of the pin, if it is not registered yet. This enables the
// interrupt, so the new handler `id` must already be stored: a level interrupt
// without a handler would run without end. Removes the handler on failure.
result<void> gpio_handlers::activate(uint32_t id) {
    if (activated.load(std::memory_order_relaxed)) {
        return {};
    }
    auto _num = num();
    auto err = gpio_isr_handler_add(
        _num, &trampoline, reinterpret_cast<void*>(static_cast<uintptr_t>(_num))
    );
    if (err != ESP_OK) {
        erase(id);
        return error(err);
    }
    activated.store(true, std::memory_order_relaxed);
    return {};
}

void gpio_handlers::erase(uint32_t id) {
    portENTER_CRITICAL(&handlers_mux);
    portENTER_CRITICAL(&active_mux);
    std::erase_if(raw, [id](const raw_entry& e) { return e.id == id; });
    std::erase_if(functional, [id](const functional_entry& e) { return e.id == id; });
    portEXIT_CRITICAL(&active_mux);
    portEXIT_CRITICAL(&handlers_mux);
}

void IRAM_ATTR trampoline(void* arg) {
    auto pin = static_cast<gpio_num_t>(reinterpret_cast<uintptr_t>(arg));
    auto& handler = handlers[pin];

    portENTER_CRITICAL_ISR(&handlers_mux);

    for (auto& entry : handler.raw) {
        portENTER_CRITICAL_ISR(&active_mux);
        bool is_active = entry.active;
        portEXIT_CRITICAL_ISR(&active_mux);
        if (is_active) {
            entry.fn(entry.arg);
        }
    }

    if (!iram_isr) {
        for (auto& entry : handler.functional) {
            portENTER_CRITICAL_ISR(&active_mux);
            bool is_active = entry.active;
            portEXIT_CRITICAL_ISR(&active_mux);
            if (is_active) {
                entry.fn();
            }
        }
    }

    portEXIT_CRITICAL_ISR(&handlers_mux);
}

} // anonymous namespace

result<gpio> gpio::make(int num) {
    if (num == GPIO_NUM_NC) {
        return gpio{GPIO_NUM_NC};
    }
    if (!_is_valid_gpio_num(num)) {
        return error(errc::invalid_arg);
    }
    return gpio{static_cast<gpio_num_t>(num)};
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
gpio::gpio(int num)
    : gpio(unwrap(make(num))) {}
#endif

void gpio::reset() {
    if (is_connected()) {
        gpio_reset_pin(_num);
    }
}

result<void> gpio::try_set_direction(enum mode mode) {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    return wrap(gpio_set_direction(_num, static_cast<gpio_mode_t>(mode)));
}

void gpio::input_enable() {
    if (is_connected()) {
        gpio_input_enable(_num);
    }
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
void gpio::output_enable() {
    if (is_connected()) {
        gpio_output_enable(_num);
    }
}

void gpio::output_disable() {
    if (is_connected()) {
        gpio_output_disable(_num);
    }
}

void gpio::od_enable() {
    if (is_connected()) {
        gpio_od_enable(_num);
    }
}

void gpio::od_disable() {
    if (is_connected()) {
        gpio_od_disable(_num);
    }
}
#endif

gpio::state gpio::get_state() const {
    if (!is_connected()) {
        return {};
    }
    gpio_io_config_t idf_config{};
    if (auto err = gpio_get_io_config(_num, &idf_config); err != ESP_OK) {
        return {};
    }
    return state{
        .input_enabled = idf_config.ie,
        .output_enabled = idf_config.oe,
        .open_drain = idf_config.od,
        .pullup_enabled = idf_config.pu,
        .pulldown_enabled = idf_config.pd,
        .drive_strength = static_cast<drive_cap>(idf_config.drv),
    };
}

result<void> gpio::try_set_pull_mode(enum pull_mode mode) {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    return wrap(gpio_set_pull_mode(_num, static_cast<gpio_pull_mode_t>(mode)));
}

result<void> gpio::try_pullup_enable() {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    return wrap(gpio_pullup_en(_num));
}

result<void> gpio::try_pullup_disable() {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    return wrap(gpio_pullup_dis(_num));
}

result<void> gpio::try_pulldown_enable() {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    return wrap(gpio_pulldown_en(_num));
}

result<void> gpio::try_pulldown_disable() {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    return wrap(gpio_pulldown_dis(_num));
}

void GPIO_CTRL_ATTR gpio::set_level(enum level level) {
    gpio_set_level(_num, std::to_underlying(level));
}

gpio::level GPIO_CTRL_ATTR gpio::get_level() const {
    return static_cast<enum level>(gpio_get_level(_num));
}

void gpio::toggle_level() {
    set_level(get_level() == level::high ? level::low : level::high);
}

result<void> gpio::try_set_drive_capability(enum drive_cap strength) {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    return wrap(gpio_set_drive_capability(_num, static_cast<gpio_drive_cap_t>(strength)));
}

result<gpio::drive_cap> gpio::try_get_drive_capability() const {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    gpio_drive_cap_t cap;
    auto err = gpio_get_drive_capability(_num, &cap);
    return wrap(err).transform([cap]() { return static_cast<drive_cap>(cap); });
}

void gpio::set_intr_type(enum intr_type intr_type) {
    if (is_connected()) {
        portENTER_CRITICAL_SAFE(&settings_mux);
        gpio_set_intr_type(_num, static_cast<gpio_int_type_t>(intr_type));
        portEXIT_CRITICAL_SAFE(&settings_mux);
    }
}

void gpio::intr_enable() {
    if (is_connected()) {
        portENTER_CRITICAL_SAFE(&settings_mux);
        gpio_intr_enable(_num);
        portEXIT_CRITICAL_SAFE(&settings_mux);
    }
}

void GPIO_CTRL_ATTR gpio::intr_disable() {
    if (is_connected()) {
        portENTER_CRITICAL_SAFE(&settings_mux);
        gpio_intr_disable(_num);
        portEXIT_CRITICAL_SAFE(&settings_mux);
    }
}

result<void> gpio::try_wakeup_enable(enum intr_type intr_type) {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    // ESP-IDF logs an invalid type, which is not allowed in a critical section.
    if (intr_type != intr_type::low_level && intr_type != intr_type::high_level) {
        return error(errc::invalid_arg);
    }
    portENTER_CRITICAL_SAFE(&settings_mux);
    auto err = gpio_wakeup_enable(_num, static_cast<gpio_int_type_t>(intr_type));
    portEXIT_CRITICAL_SAFE(&settings_mux);
    return wrap(err);
}

result<void> gpio::try_wakeup_disable() {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    portENTER_CRITICAL_SAFE(&settings_mux);
    auto err = gpio_wakeup_disable(_num);
    portEXIT_CRITICAL_SAFE(&settings_mux);
    return wrap(err);
}

result<void> gpio::try_hold_enable() {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    return wrap(gpio_hold_en(_num));
}

result<void> gpio::try_hold_disable() {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    return wrap(gpio_hold_dis(_num));
}

#if !SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP && !CONFIG_IDF_TARGET_ESP32P4
void gpio::deep_sleep_hold_enable() {
    gpio_deep_sleep_hold_en();
}

void gpio::deep_sleep_hold_disable() {
    gpio_deep_sleep_hold_dis();
}
#endif

void gpio::sleep_sel_enable() {
    if (is_connected()) {
        gpio_sleep_sel_en(_num);
    }
}

void gpio::sleep_sel_disable() {
    if (is_connected()) {
        gpio_sleep_sel_dis(_num);
    }
}

result<void> gpio::try_sleep_set_direction(enum mode mode) {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    return wrap(gpio_sleep_set_direction(_num, static_cast<gpio_mode_t>(mode)));
}

void gpio::sleep_set_pull_mode(enum pull_mode pull) {
    if (is_connected()) {
        gpio_sleep_set_pull_mode(_num, static_cast<gpio_pull_mode_t>(pull));
    }
}

result<void> gpio::try_install_isr_service(intr_levels levels, flags<intr_flag> intr_flags) {
    int raw = to_underlying(levels) | to_underlying(intr_flags);
    return wrap(gpio_install_isr_service(raw)).transform([&]() {
        iram_isr = intr_flags.contains(intr_flag::iram);
    });
}

void gpio::uninstall_isr_service() {
    for (auto& handler : handlers) {
        if (handler.activated.load(std::memory_order_relaxed)) {
            gpio_isr_handler_remove(handler.num());
        }
        handler.raw.clear();
        handler.functional.clear();
        handler.activated.store(false, std::memory_order_relaxed);
    }
    gpio_uninstall_isr_service();
    iram_isr = false;
}

result<gpio::isr_handle> gpio::try_isr_handler_add(std::move_only_function<void() const> handler) {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    if (iram_isr) {
        return error(errc::not_supported);
    }
    auto& gpio_handler = handlers[_num];
    gpio_handler.reserve();

    portENTER_CRITICAL(&handlers_mux);
    gpio_handler.functional.reserve(gpio_handler.functional.size() + 1);

    portENTER_CRITICAL(&active_mux);
    uint32_t id = next_id++;
    gpio_handler.functional.push_back(
        functional_entry{
            .id = id,
            .fn = std::move(handler),
            .active = true,
        }
    );
    portEXIT_CRITICAL(&active_mux);

    portEXIT_CRITICAL(&handlers_mux);
    return gpio_handler.activate(id).transform([&]() { return isr_handle{_num, id}; });
}

result<gpio::isr_handle> gpio::try_isr_handler_add(void (*fn)(void*), void* arg) {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    auto& gpio_handler = handlers[_num];
    gpio_handler.reserve();

    portENTER_CRITICAL(&handlers_mux);
    gpio_handler.raw.reserve(gpio_handler.raw.size() + 1);

    portENTER_CRITICAL(&active_mux);
    uint32_t id = next_id++;
    gpio_handler.raw.push_back(
        raw_entry{
            .id = id,
            .fn = fn,
            .arg = arg,
            .active = true,
        }
    );
    portEXIT_CRITICAL(&active_mux);

    portEXIT_CRITICAL(&handlers_mux);
    return gpio_handler.activate(id).transform([&]() { return isr_handle{_num, id}; });
}

result<void> gpio::try_isr_handler_remove(isr_handle handle) {
    if (!is_connected()) {
        return error(errc::invalid_state);
    }
    if (handle._num != _num) {
        return error(errc::invalid_arg);
    }

    auto& gpio_handler = handlers[_num];
    // A handler that is already flagged inactive was removed earlier, from an ISR.
    bool found = false;

    if (xPortInIsrContext()) {
        // In ISR: handlers_mux may already be held, so only flag for removal
        portENTER_CRITICAL_ISR(&active_mux);
        for (auto& entry : gpio_handler.raw) {
            if (entry.id == handle._id) {
                found = entry.active;
                entry.active = false;
                break;
            }
        }
        for (auto& entry : gpio_handler.functional) {
            if (entry.id == handle._id) {
                found = found || entry.active;
                entry.active = false;
                break;
            }
        }
        portEXIT_CRITICAL_ISR(&active_mux);
    } else {
        // Non-ISR: acquire both locks, and remove directly
        bool needs_remove = false;
        portENTER_CRITICAL(&handlers_mux);
        portENTER_CRITICAL(&active_mux);

        auto matches = [&](const auto& e) { return e.id == handle._id; };
        auto active_match = [&](const auto& e) { return e.id == handle._id && e.active; };
        found = std::ranges::any_of(gpio_handler.raw, active_match) ||
            std::ranges::any_of(gpio_handler.functional, active_match);
        std::erase_if(gpio_handler.raw, matches);
        std::erase_if(gpio_handler.functional, matches);
        needs_remove = gpio_handler.compact();
        if (needs_remove) {
            // A level interrupt without a handler would run without end.
            intr_disable();
        }

        portEXIT_CRITICAL(&active_mux);
        portEXIT_CRITICAL(&handlers_mux);

        if (needs_remove) {
            auto err = gpio_isr_handler_remove(_num);
            if (err != ESP_OK) {
                ESP_LOGE(
                    TAG,
                    "Failed to remove ISR handler for GPIO %d: %s",
                    static_cast<int>(_num),
                    esp_err_to_name(err)
                );
            }
        }
    }

    if (!found) {
        return error(errc::not_found);
    }
    return {};
}

void gpio::isr_handler_remove_all() {
    if (!is_connected()) {
        return;
    }
    auto& gpio_handler = handlers[_num];

    if (xPortInIsrContext()) {
        // In ISR: handlers_mux may already be held, so only flag for removal
        portENTER_CRITICAL_ISR(&active_mux);
        for (auto& entry : gpio_handler.raw) {
            entry.active = false;
        }
        for (auto& entry : gpio_handler.functional) {
            entry.active = false;
        }
        portEXIT_CRITICAL_ISR(&active_mux);
    } else {
        // Non-ISR: acquire both locks, and remove directly
        bool needs_remove = false;
        portENTER_CRITICAL(&handlers_mux);
        portENTER_CRITICAL(&active_mux);

        gpio_handler.raw.clear();
        gpio_handler.functional.clear();
        needs_remove = gpio_handler.compact();
        if (needs_remove) {
            // A level interrupt without a handler would run without end.
            intr_disable();
        }

        portEXIT_CRITICAL(&active_mux);
        portEXIT_CRITICAL(&handlers_mux);

        if (needs_remove) {
            auto err = gpio_isr_handler_remove(_num);
            if (err != ESP_OK) {
                ESP_LOGE(
                    TAG,
                    "Failed to remove ISR handler for GPIO %d: %s",
                    static_cast<int>(_num),
                    esp_err_to_name(err)
                );
            }
        }
    }
}

result<void> try_configure_gpios(const gpio::config& cfg, std::vector<gpio> pins) {
    gpio_config_t gpio_config{
        .pin_bit_mask = 0,
        .mode = static_cast<gpio_mode_t>(cfg.mode),
        .pull_up_en = (cfg.pull_mode == gpio::pull_mode::pullup ||
                       cfg.pull_mode == gpio::pull_mode::pullup_pulldown)
            ? GPIO_PULLUP_ENABLE
            : GPIO_PULLUP_DISABLE,
        .pull_down_en = (cfg.pull_mode == gpio::pull_mode::pulldown ||
                         cfg.pull_mode == gpio::pull_mode::pullup_pulldown)
            ? GPIO_PULLDOWN_ENABLE
            : GPIO_PULLDOWN_DISABLE,
        .intr_type = static_cast<gpio_int_type_t>(cfg.intr_type),
#if SOC_GPIO_SUPPORT_PIN_HYS_FILTER
        .hys_ctrl_mode = static_cast<gpio_hys_ctrl_mode_t>(cfg.hys_ctrl_mode),
#endif
    };

    for (const auto& pin : pins) {
        if (!pin.is_connected()) {
            return error(errc::invalid_arg);
        }
        gpio_config.pin_bit_mask |= (1ULL << static_cast<uint32_t>(pin.idf_num()));
    }
    return wrap(::gpio_config(&gpio_config));
}

#if SOC_GPIO_SUPPORT_FORCE_HOLD
void force_hold_all_gpios() {
    gpio_force_hold_all();
}

void force_unhold_all_gpios() {
    gpio_force_unhold_all();
}
#endif

} // namespace idfxx

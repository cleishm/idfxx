// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/sleep>

#include <bit>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_idf_version.h>
#include <esp_memory_utils.h>
#include <esp_private/periph_ctrl.h>
#include <esp_sleep.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <hal/rtc_io_hal.h>
#include <optional>
#include <string>
#include <utility>

#if SOC_PM_SUPPORT_EXT0_WAKEUP || SOC_PM_SUPPORT_EXT1_WAKEUP
// The lock of the RTC IO registers. No ESP-IDF header declares it.
extern "C" portMUX_TYPE rtc_spinlock;
#endif

// Verify wakeup_source values match ESP-IDF constants. Only the values up to
// uart are the same in every IDF version. v6.0 inserted UART1/UART2 after
// uart, which shifted every later value. to_esp_source/from_esp_cause below
// translate the remaining sources instead of relying on equal values.
static_assert(std::to_underlying(idfxx::sleep::wakeup_source::ext0) == ESP_SLEEP_WAKEUP_EXT0);
static_assert(std::to_underlying(idfxx::sleep::wakeup_source::ext1) == ESP_SLEEP_WAKEUP_EXT1);
static_assert(std::to_underlying(idfxx::sleep::wakeup_source::timer) == ESP_SLEEP_WAKEUP_TIMER);
static_assert(
    std::to_underlying(idfxx::sleep::wakeup_source::touchpad) == ESP_SLEEP_WAKEUP_TOUCHPAD
);
static_assert(std::to_underlying(idfxx::sleep::wakeup_source::ulp) == ESP_SLEEP_WAKEUP_ULP);
static_assert(std::to_underlying(idfxx::sleep::wakeup_source::gpio) == ESP_SLEEP_WAKEUP_GPIO);
static_assert(std::to_underlying(idfxx::sleep::wakeup_source::uart) == ESP_SLEEP_WAKEUP_UART);

// Verify ext1_mode values match ESP-IDF constants. The low trigger is named
// all_low on the original ESP32 (it wakes only when all pins are low) and
// any_low everywhere else. Only the matching enumerator is defined per target.
#if SOC_PM_SUPPORT_EXT1_WAKEUP
#if CONFIG_IDF_TARGET_ESP32
static_assert(std::to_underlying(idfxx::sleep::ext1_mode::all_low) == ESP_EXT1_WAKEUP_ALL_LOW);
#else
static_assert(std::to_underlying(idfxx::sleep::ext1_mode::any_low) == ESP_EXT1_WAKEUP_ANY_LOW);
#endif
static_assert(std::to_underlying(idfxx::sleep::ext1_mode::any_high) == ESP_EXT1_WAKEUP_ANY_HIGH);
#endif

// Verify deep_sleep_gpio_mode values match ESP-IDF constants
#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
static_assert(
    std::to_underlying(idfxx::sleep::deep_sleep_gpio_mode::wake_low) == ESP_GPIO_WAKEUP_GPIO_LOW
);
static_assert(
    std::to_underlying(idfxx::sleep::deep_sleep_gpio_mode::wake_high) == ESP_GPIO_WAKEUP_GPIO_HIGH
);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0) && SOC_RTC_GPIO_EDGE_WAKEUP_SUPPORTED
static_assert(
    std::to_underlying(idfxx::sleep::deep_sleep_gpio_mode::wake_posedge) ==
    ESP_GPIO_WAKEUP_GPIO_POSEDGE
);
static_assert(
    std::to_underlying(idfxx::sleep::deep_sleep_gpio_mode::wake_negedge) ==
    ESP_GPIO_WAKEUP_GPIO_NEGEDGE
);
static_assert(
    std::to_underlying(idfxx::sleep::deep_sleep_gpio_mode::wake_anyedge) ==
    ESP_GPIO_WAKEUP_GPIO_ANYEDGE
);
#endif
#endif

namespace idfxx::sleep {

namespace {

/// Translates a wakeup_source to the ESP-IDF source value. Values up to uart
/// are identical. Later ones shift between IDF versions. The caller must
/// exclude wakeup_source::other.
esp_sleep_source_t to_esp_source(wakeup_source source) noexcept {
    switch (source) {
    case wakeup_source::wifi:
        return ESP_SLEEP_WAKEUP_WIFI;
    case wakeup_source::cocpu:
        return ESP_SLEEP_WAKEUP_COCPU;
    case wakeup_source::cocpu_trap:
        return ESP_SLEEP_WAKEUP_COCPU_TRAP_TRIG;
    case wakeup_source::bt:
        return ESP_SLEEP_WAKEUP_BT;
    default:
        return static_cast<esp_sleep_source_t>(source);
    }
}

/// Translates an ESP-IDF wake-up cause to a wakeup_source. The inverse of
/// to_esp_source. A cause that has no enumerator in this component is
/// reported as wakeup_source::other.
wakeup_source from_esp_cause(esp_sleep_wakeup_cause_t cause) noexcept {
    switch (cause) {
    case ESP_SLEEP_WAKEUP_EXT0:
    case ESP_SLEEP_WAKEUP_EXT1:
    case ESP_SLEEP_WAKEUP_TIMER:
    case ESP_SLEEP_WAKEUP_TOUCHPAD:
    case ESP_SLEEP_WAKEUP_ULP:
    case ESP_SLEEP_WAKEUP_GPIO:
    case ESP_SLEEP_WAKEUP_UART:
        return static_cast<wakeup_source>(cause);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    case ESP_SLEEP_WAKEUP_UART1:
        // v6.1 declares the UART2+ causes only on chips that can wake from
        // them. These guards match the ones in esp_sleep.h.
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 1, 0) ||                                              \
    ((SOC_UART_HP_NUM > 2) && !SOC_PM_RTC_NOT_SUPPORT_UART2_WAKEUP)
    case ESP_SLEEP_WAKEUP_UART2:
#endif
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0) && (SOC_UART_HP_NUM > 3)
    case ESP_SLEEP_WAKEUP_UART3:
#endif
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0) && (SOC_UART_HP_NUM > 4)
    case ESP_SLEEP_WAKEUP_UART4:
#endif
        return wakeup_source::uart;
#endif
    case ESP_SLEEP_WAKEUP_WIFI:
        return wakeup_source::wifi;
    case ESP_SLEEP_WAKEUP_COCPU:
        return wakeup_source::cocpu;
    case ESP_SLEEP_WAKEUP_COCPU_TRAP_TRIG:
        return wakeup_source::cocpu_trap;
    case ESP_SLEEP_WAKEUP_BT:
        return wakeup_source::bt;
    default:
        return wakeup_source::other;
    }
}

#if SOC_PM_SUPPORT_EXT0_WAKEUP || SOC_PM_SUPPORT_EXT1_WAKEUP
/// Returns whether a pin has internal pulls. Input-only pins (GPIO34 to GPIO39
/// on the original ESP32) have none.
bool has_internal_pulls(int num) noexcept {
    return GPIO_IS_VALID_OUTPUT_GPIO(num);
}

/// Checks the requested pull of a wake pin. An explicit pull other than
/// floating is invalid on a pin without internal pulls.
result<void> check_wake_pull(int num, std::optional<idfxx::gpio::pull_mode> pull) noexcept {
    if (!has_internal_pulls(num) && pull && *pull != idfxx::gpio::pull_mode::floating) {
        return error(errc::invalid_arg);
    }
    return {};
}

/// The internal pulls of a pad.
struct pad_pulls {
    bool up;
    bool down;
};

/// Returns the pulls of a wake pin while sleeping. When no pull is requested,
/// the pin is pulled toward its idle level: down when a high level triggers the
/// wake, and up otherwise.
pad_pulls wake_pulls(std::optional<idfxx::gpio::pull_mode> pull, bool wake_high) noexcept {
    using enum idfxx::gpio::pull_mode;
    const auto mode = pull.value_or(wake_high ? pulldown : pullup);
    return {
        .up = mode == pullup || mode == pullup_pulldown,
        .down = mode == pulldown || mode == pullup_pulldown,
    };
}

// The original ESP32 has no separate clock for the RTC IO registers. On the
// ESP32-S2 and S3, the lock of the registers also protects the clock.
#if SOC_LP_IO_CLOCK_IS_INDEPENDENT && !CONFIG_IDF_TARGET_ESP32S2 && !CONFIG_IDF_TARGET_ESP32S3
#define IDFXX_RTC_IO_CLOCK_HAS_LOCK 1
#else
#define IDFXX_RTC_IO_CLOCK_HAS_LOCK 0
#endif

/// Gives access to the RTC IO registers of a pin: locks them, and turns their
/// clock on. While the locks are held, no other task can turn the clock off.
///
/// The clock stays on, as it does after entering sleep. The clock counter of
/// ESP-IDF (io_mux_enable_lp_io_clock()) is not used, because ESP-IDF takes its
/// lock both before and after the lock of the registers, which can deadlock.
class rtc_io_access {
public:
    explicit rtc_io_access(gpio_num_t pin) noexcept
        : _pin(pin) {
        portENTER_CRITICAL(&rtc_spinlock);
#if IDFXX_RTC_IO_CLOCK_HAS_LOCK
        periph_rcc_enter();
#endif
#if SOC_LP_IO_CLOCK_IS_INDEPENDENT
        // Some targets require this name in the scope that changes the clock
        [[maybe_unused]] int __DECLARE_RCC_ATOMIC_ENV;
        rtcio_ll_enable_io_clock(true);
#endif
    }

    ~rtc_io_access() {
#if IDFXX_RTC_IO_CLOCK_HAS_LOCK
        periph_rcc_exit();
#endif
        portEXIT_CRITICAL(&rtc_spinlock);
    }

    rtc_io_access(const rtc_io_access&) = delete;
    rtc_io_access& operator=(const rtc_io_access&) = delete;

    /// Returns the pulls that apply to the pin while sleeping.
    [[nodiscard]] pad_pulls pulls() const noexcept {
#if SOC_RTCIO_INPUT_OUTPUT_SUPPORTED
        // Sleep routes the pad to the RTC IO, so the RTC pulls apply while
        // sleeping.
        const int rtc_num = rtc_io_number_get(_pin);
        return {
            .up = rtcio_hal_is_pullup_enabled(rtc_num),
            .down = rtcio_hal_is_pulldown_enabled(rtc_num),
        };
#else
        // Sleep keeps the pad digital and holds it, so the digital pulls apply
        // while sleeping.
        gpio_io_config_t config{};
        gpio_get_io_config(_pin, &config);
        return {.up = config.pu, .down = config.pd};
#endif
    }

    /// Sets the pulls that apply to the pin while sleeping. A pin without
    /// internal pulls is left as it is.
    void set_pulls(pad_pulls pulls) const noexcept {
        if (!has_internal_pulls(_pin)) {
            return;
        }
#if SOC_RTCIO_INPUT_OUTPUT_SUPPORTED
        pulls.up ? rtc_gpio_pullup_en(_pin) : rtc_gpio_pullup_dis(_pin);
        pulls.down ? rtc_gpio_pulldown_en(_pin) : rtc_gpio_pulldown_dis(_pin);
#else
        pulls.up ? gpio_pullup_en(_pin) : gpio_pullup_dis(_pin);
        pulls.down ? gpio_pulldown_en(_pin) : gpio_pulldown_dis(_pin);
#endif
    }

    /// Releases the hold of the pad. Sleep holds the pads of EXT1 pins when it
    /// powers down the RTC peripherals, and waking from light sleep does not
    /// release them. A pull written to a held pad takes effect only when the
    /// hold is released.
    void release_hold() const noexcept {
#if SOC_RTCIO_HOLD_SUPPORTED
        rtc_gpio_hold_dis(_pin);
#endif
    }

    /// Routes the pad to the digital GPIO. Entering sleep routes it to the RTC
    /// IO, and waking from light sleep does not route it back. Until then, the
    /// digital GPIO does not see the level of the pin.
    void route_to_digital() const noexcept {
        rtcio_hal_function_select(rtc_io_number_get(_pin), RTCIO_LL_FUNC_DIGITAL);
    }

private:
    gpio_num_t _pin;
};

/// Calls `fn` with each pin of a mask.
template<typename Fn>
void for_each_pin(uint64_t mask, Fn&& fn) {
    for (uint64_t bits = mask; bits != 0; bits &= bits - 1) {
        fn(static_cast<gpio_num_t>(std::countr_zero(bits)));
    }
}

/// The pulls of a set of pins.
class pull_map {
public:
    void set(gpio_num_t pin, pad_pulls pulls) noexcept {
        const uint64_t bit = uint64_t{1} << pin;
        _up = pulls.up ? _up | bit : _up & ~bit;
        _down = pulls.down ? _down | bit : _down & ~bit;
    }

    [[nodiscard]] pad_pulls get(gpio_num_t pin) const noexcept {
        const uint64_t bit = uint64_t{1} << pin;
        return {.up = (_up & bit) != 0, .down = (_down & bit) != 0};
    }

private:
    uint64_t _up = 0;
    uint64_t _down = 0;
};

/// The pins that the armed EXT0 and EXT1 sources use.
class wake_pins {
public:
    /// Sets the pin of the armed EXT0 source, and its pulls while sleeping.
    void arm_ext0(gpio_num_t pin, pad_pulls pulls) noexcept {
        _ext0_pulls = pulls;
        _update(uint64_t{1} << pin, _ext1);
        _ext1_is_latest &= ~_ext0;
        rtc_io_access{pin}.release_hold();
    }

    /// Adds pins to the armed EXT1 source, and sets their pulls while sleeping.
    void arm_ext1(uint64_t mask, pad_pulls pulls) noexcept {
        _update(_ext0, _ext1 | mask);
        _ext1_is_latest |= mask;
        for_each_pin(mask, [&](gpio_num_t pin) {
            _ext1_pulls.set(pin, pulls);
            rtc_io_access{pin}.release_hold();
        });
    }

    /// Removes the pin of the EXT0 source.
    void disarm_ext0() noexcept { _update(0, _ext1); }

    /// Removes pins from the EXT1 source.
    void disarm_ext1(uint64_t mask = ~uint64_t{0}) noexcept { _update(_ext0, _ext1 & ~mask); }

    /// Sets the pulls of the pins for sleeping, and keeps the ones that they had.
    void before_sleep() noexcept {
        for_each_pin(_ext0 | _ext1, [this](gpio_num_t pin) {
            const rtc_io_access io{pin};
            _awake_pulls.set(pin, io.pulls());
            io.release_hold();
            io.set_pulls(_sleep_pulls(pin));
        });
    }

    /// Restores the pulls of the pins after light sleep, and makes the pins
    /// digital GPIOs again.
    void after_sleep() const noexcept {
        for_each_pin(_ext0 | _ext1, [this](gpio_num_t pin) {
            const rtc_io_access io{pin};
            io.set_pulls(_awake_pulls.get(pin));
            io.release_hold();
            io.route_to_digital();
        });
    }

private:
    [[nodiscard]] pad_pulls _sleep_pulls(gpio_num_t pin) const noexcept {
        // The source that was armed last sets the pulls of a pin that both use
        const uint64_t uses_ext1 = _ext1 & (_ext1_is_latest | ~_ext0);
        return (uses_ext1 >> pin & 1) != 0 ? _ext1_pulls.get(pin) : _ext0_pulls;
    }

    void _update(uint64_t ext0, uint64_t ext1) noexcept {
        const uint64_t before = _ext0 | _ext1;
        _ext0 = ext0;
        _ext1 = ext1;
        // An automatic light sleep leaves the pads routed to the RTC IO.
        for_each_pin(before & ~(_ext0 | _ext1), [](gpio_num_t pin) {
            const rtc_io_access io{pin};
            io.release_hold();
            io.route_to_digital();
        });
    }

    uint64_t _ext0 = 0;
    uint64_t _ext1 = 0;
    // The pins that the EXT1 source armed after the EXT0 source
    uint64_t _ext1_is_latest = 0;
    pad_pulls _ext0_pulls{};
    pull_map _ext1_pulls;
    pull_map _awake_pulls;
};

wake_pins armed_pins;
#endif // SOC_PM_SUPPORT_EXT0_WAKEUP || SOC_PM_SUPPORT_EXT1_WAKEUP

/// The mutex of detail::sleep_lock. It uses no heap, so that a device that has
/// run out of memory can still sleep. It is not a function-local static, because
/// the first use of one can allocate.
StaticSemaphore_t sleep_mutex_storage;
const SemaphoreHandle_t sleep_mutex = xSemaphoreCreateMutexStatic(&sleep_mutex_storage);

} // namespace

// =============================================================================
// Wake-up source arming
// =============================================================================

namespace detail {

sleep_lock::sleep_lock() noexcept {
    xSemaphoreTake(sleep_mutex, portMAX_DELAY);
}

sleep_lock::~sleep_lock() {
    xSemaphoreGive(sleep_mutex);
}

result<void> arm(const timer_wake& source) {
    if (source.after < std::chrono::microseconds::zero()) {
        return error(errc::invalid_arg);
    }
    return wrap(esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(source.after.count())));
}

void disarm(const timer_wake& /*source*/) noexcept {
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
}

result<void> arm(const gpio_wake& source) {
    if (!source.pin.is_connected()) {
        return error(errc::invalid_arg);
    }
    const auto intr = source.level == idfxx::gpio::level::high ? idfxx::gpio::intr_type::high_level
                                                               : idfxx::gpio::intr_type::low_level;
    auto pin = source.pin;
    if (auto e = pin.try_wakeup_enable(intr); !e) {
        return e;
    }
    if (auto e = wrap(esp_sleep_enable_gpio_wakeup()); !e) {
        disarm(source);
        return e;
    }
    return {};
}

void disarm(const gpio_wake& source) noexcept {
    // Disarms only the pin. The GPIO wake-up source itself stays enabled. It
    // has no effect when no pins are armed, and other pins may still be armed.
    auto pin = source.pin;
    pin.try_wakeup_disable();
}

#if SOC_PM_SUPPORT_EXT0_WAKEUP
result<void> arm(const ext0_wake& source) {
    if (!source.pin.is_connected()) {
        return error(errc::invalid_arg);
    }
    const int num = source.pin.num();
    if (auto e = check_wake_pull(num, source.pull); !e) {
        return e;
    }
    if (auto e = wrap(
            esp_sleep_enable_ext0_wakeup(source.pin.idf_num(), std::to_underlying(source.level))
        );
        !e) {
        return e;
    }
    armed_pins.arm_ext0(
        source.pin.idf_num(), wake_pulls(source.pull, source.level == idfxx::gpio::level::high)
    );
    return {};
}

void disarm(const ext0_wake& /*source*/) noexcept {
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT0);
    armed_pins.disarm_ext0();
}
#endif // SOC_PM_SUPPORT_EXT0_WAKEUP

#if SOC_PM_SUPPORT_EXT1_WAKEUP
result<void> arm(const ext1_wake& source) {
    const uint64_t mask = source.pin_mask();
    if (mask == 0) {
        return error(errc::invalid_arg);
    }
    for (uint64_t bits = mask; bits != 0; bits &= bits - 1) {
        if (auto e = check_wake_pull(std::countr_zero(bits), source.pull()); !e) {
            return e;
        }
    }
    if (auto e = wrap(esp_sleep_enable_ext1_wakeup_io(
            mask, static_cast<esp_sleep_ext1_wakeup_mode_t>(source.mode())
        ));
        !e) {
        return e;
    }
    armed_pins.arm_ext1(mask, wake_pulls(source.pull(), source.mode() == ext1_mode::any_high));
    return {};
}

void disarm(const ext1_wake& source) noexcept {
    esp_sleep_disable_ext1_wakeup_io(source.pin_mask());
    armed_pins.disarm_ext1(source.pin_mask());
}
#endif // SOC_PM_SUPPORT_EXT1_WAKEUP

#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
result<void> arm(const deep_sleep_gpio_wake& source) {
    if (source.pin_mask() == 0) {
        return error(errc::invalid_arg);
    }
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    return wrap(esp_sleep_enable_gpio_wakeup_on_hp_periph_powerdown(
        source.pin_mask(), static_cast<esp_sleep_gpio_wake_up_mode_t>(source.mode())
    ));
#else
    return wrap(esp_deep_sleep_enable_gpio_wakeup(
        source.pin_mask(), static_cast<esp_deepsleep_gpio_wake_up_mode_t>(source.mode())
    ));
#endif
}

void disarm(const deep_sleep_gpio_wake& /*source*/) noexcept {
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
}
#endif // SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP

void before_sleep() noexcept {
#if SOC_PM_SUPPORT_EXT0_WAKEUP || SOC_PM_SUPPORT_EXT1_WAKEUP
    armed_pins.before_sleep();
#endif
}

void after_sleep() noexcept {
#if SOC_PM_SUPPORT_EXT0_WAKEUP || SOC_PM_SUPPORT_EXT1_WAKEUP
    armed_pins.after_sleep();
#endif
}

result<wakeup_source> do_light_sleep() {
    before_sleep();
    auto slept = wrap(esp_light_sleep_start());
    // A rejected sleep can also leave the pads routed to the RTC IO.
    after_sleep();
    if (!slept) {
        return error(slept.error());
    }
    // A completed light sleep always has a cause. `other` covers the
    // (unexpected) case where the chip cannot report one.
    return wakeup_cause().value_or(wakeup_source::other);
}

result<void> check_deep_sleep_allowed() {
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0) && CONFIG_SPIRAM &&                            \
    CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    // Entering sleep disables the cache, so the stack must be in internal RAM.
    // esp_deep_sleep_start() only logs this and sleeps anyway.
    if (!esp_task_stack_is_sane_cache_disabled()) {
        return error(errc::not_allowed);
    }
#endif
    return {};
}

void do_deep_sleep() noexcept {
    before_sleep();
    esp_deep_sleep_start();
}

} // namespace detail

// =============================================================================
// Entering sleep
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
wakeup_source light_sleep_for(std::chrono::microseconds duration) {
    return unwrap(try_light_sleep_for(duration));
}
#endif

result<wakeup_source> try_light_sleep_for(std::chrono::microseconds duration) {
    return try_light_sleep(timer_wake{duration});
}

void deep_sleep() noexcept {
    detail::sleep_lock lock;
    detail::do_deep_sleep();
}

void deep_sleep(std::chrono::microseconds duration) noexcept {
    detail::sleep_lock lock;
    const auto clamped =
        duration < std::chrono::microseconds::zero() ? std::chrono::microseconds::zero() : duration;
    esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(clamped.count()));
    detail::do_deep_sleep();
}

// =============================================================================
// Status
// =============================================================================

std::string to_string(wakeup_source source) {
    switch (source) {
    case wakeup_source::ext0:
        return "ext0";
    case wakeup_source::ext1:
        return "ext1";
    case wakeup_source::timer:
        return "timer";
    case wakeup_source::touchpad:
        return "touchpad";
    case wakeup_source::ulp:
        return "ulp";
    case wakeup_source::gpio:
        return "gpio";
    case wakeup_source::uart:
        return "uart";
    case wakeup_source::wifi:
        return "wifi";
    case wakeup_source::cocpu:
        return "cocpu";
    case wakeup_source::cocpu_trap:
        return "cocpu_trap";
    case wakeup_source::bt:
        return "bt";
    case wakeup_source::other:
        return "other";
    }
    return "unknown(" + std::to_string(std::to_underlying(source)) + ")";
}

std::optional<wakeup_source> wakeup_cause() noexcept {
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    // esp_sleep_get_wakeup_cause() is deprecated in v6. The replacement
    // returns a bitmap with bit n set for cause n.
    const uint32_t causes = esp_sleep_get_wakeup_causes();
    if (causes == 0 || (causes & (uint32_t{1} << ESP_SLEEP_WAKEUP_UNDEFINED)) != 0) {
        return std::nullopt;
    }
    return from_esp_cause(static_cast<esp_sleep_wakeup_cause_t>(std::countr_zero(causes)));
#else
    const auto cause = esp_sleep_get_wakeup_cause();
    if (cause == ESP_SLEEP_WAKEUP_UNDEFINED) {
        return std::nullopt;
    }
    return from_esp_cause(cause);
#endif
}

#if SOC_PM_SUPPORT_EXT1_WAKEUP
uint64_t ext1_wakeup_status() noexcept {
    return esp_sleep_get_ext1_wakeup_status();
}
#endif

#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
uint64_t deep_sleep_gpio_wakeup_status() noexcept {
    uint64_t status = esp_sleep_get_gpio_wakeup_status();
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
    // v6.1 reports RTC IO numbers, which differ from GPIO numbers on some
    // chips (e.g. the original ESP32). Translate each to its GPIO.
    uint64_t gpio_mask = 0;
    while (status != 0) {
        const auto num =
            esp_sleep_wakeup_io_bit2num(static_cast<uint32_t>(std::countr_zero(status)));
        if (num != GPIO_NUM_NC) {
            gpio_mask |= uint64_t{1} << static_cast<unsigned>(num);
        }
        status &= status - 1;
    }
    return gpio_mask;
#else
    // Before v6.1 the mask also uses RTC IO numbers. Every chip that offers
    // this wake-up source numbers its RTC IOs the same as its GPIOs, or has no
    // RTC IO and reports GPIO numbers directly.
    return status;
#endif
}
#endif

// =============================================================================
// Persistent wake-up source configuration
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
void disable_wakeup_source(wakeup_source source) {
    unwrap(try_disable_wakeup_source(source));
}

void disable_all_wakeup_sources() {
    unwrap(try_disable_all_wakeup_sources());
}
#endif

result<void> try_disable_wakeup_source(wakeup_source source) {
    if (source == wakeup_source::other) {
        return error(errc::invalid_arg);
    }
    detail::sleep_lock lock;
    auto disabled = wrap(esp_sleep_disable_wakeup_source(to_esp_source(source)));
#if SOC_PM_SUPPORT_EXT0_WAKEUP
    if (source == wakeup_source::ext0) {
        armed_pins.disarm_ext0();
    }
#endif
#if SOC_PM_SUPPORT_EXT1_WAKEUP
    if (source == wakeup_source::ext1) {
        armed_pins.disarm_ext1();
    }
#endif
    return disabled;
}

result<void> try_disable_all_wakeup_sources() {
    detail::sleep_lock lock;
    auto disabled = wrap(esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL));
#if SOC_PM_SUPPORT_EXT0_WAKEUP
    armed_pins.disarm_ext0();
#endif
#if SOC_PM_SUPPORT_EXT1_WAKEUP
    // ESP_SLEEP_WAKEUP_ALL keeps the EXT1 pins, and arming other pins later
    // would arm them again.
    esp_sleep_disable_ext1_wakeup_io(0);
    armed_pins.disarm_ext1();
#endif
    return disabled;
}

} // namespace idfxx::sleep

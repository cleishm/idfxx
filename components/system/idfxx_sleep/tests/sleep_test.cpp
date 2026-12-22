// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx sleep
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "test_cleanup.hpp"

#include <idfxx/sleep>
#include <unity.h>

#include <array>
#include <atomic>
#include <chrono>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_idf_version.h>
#include <esp_private/io_mux.h>
#include <esp_rom_sys.h>
#include <esp_sleep.h>
#include <string>
#include <utility>

#if SOC_RTCIO_INPUT_OUTPUT_SUPPORTED
#include <hal/rtc_io_ll.h>
#endif
#if CONFIG_IDF_TARGET_ESP32S3
#include <soc/rtc_cntl_reg.h>
#endif

using namespace idfxx;
using namespace std::chrono_literals;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// wakeup_source values up to uart match ESP-IDF constants in every IDF version.
// IDF v6.0 inserted UART1/UART2 after uart, which shifted every later value.
// The implementation translates the later sources instead of relying on equal
// values.
static_assert(std::to_underlying(sleep::wakeup_source::ext0) == ESP_SLEEP_WAKEUP_EXT0);
static_assert(std::to_underlying(sleep::wakeup_source::ext1) == ESP_SLEEP_WAKEUP_EXT1);
static_assert(std::to_underlying(sleep::wakeup_source::timer) == ESP_SLEEP_WAKEUP_TIMER);
static_assert(std::to_underlying(sleep::wakeup_source::touchpad) == ESP_SLEEP_WAKEUP_TOUCHPAD);
static_assert(std::to_underlying(sleep::wakeup_source::ulp) == ESP_SLEEP_WAKEUP_ULP);
static_assert(std::to_underlying(sleep::wakeup_source::gpio) == ESP_SLEEP_WAKEUP_GPIO);
static_assert(std::to_underlying(sleep::wakeup_source::uart) == ESP_SLEEP_WAKEUP_UART);

#if SOC_PM_SUPPORT_EXT1_WAKEUP
// ext1_mode's low trigger is named all_low on the original ESP32 (the only
// chip where it wakes on all selected pins) and any_low everywhere else. Only
// the matching enumerator is defined per target.
#if CONFIG_IDF_TARGET_ESP32
static_assert(std::to_underlying(sleep::ext1_mode::all_low) == ESP_EXT1_WAKEUP_ALL_LOW);
#else
static_assert(std::to_underlying(sleep::ext1_mode::any_low) == ESP_EXT1_WAKEUP_ANY_LOW);
#endif
static_assert(std::to_underlying(sleep::ext1_mode::any_high) == ESP_EXT1_WAKEUP_ANY_HIGH);
#endif

#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
// deep_sleep_gpio_mode values match ESP-IDF constants
static_assert(std::to_underlying(sleep::deep_sleep_gpio_mode::wake_low) == ESP_GPIO_WAKEUP_GPIO_LOW);
static_assert(std::to_underlying(sleep::deep_sleep_gpio_mode::wake_high) == ESP_GPIO_WAKEUP_GPIO_HIGH);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0) && SOC_RTC_GPIO_EDGE_WAKEUP_SUPPORTED
static_assert(std::to_underlying(sleep::deep_sleep_gpio_mode::wake_posedge) == ESP_GPIO_WAKEUP_GPIO_POSEDGE);
static_assert(std::to_underlying(sleep::deep_sleep_gpio_mode::wake_negedge) == ESP_GPIO_WAKEUP_GPIO_NEGEDGE);
static_assert(std::to_underlying(sleep::deep_sleep_gpio_mode::wake_anyedge) == ESP_GPIO_WAKEUP_GPIO_ANYEDGE);

// Edge-triggered deep-sleep GPIO wake specifications carry their mode
static_assert(
    sleep::deep_sleep_gpio_wake{uint64_t{1}, sleep::deep_sleep_gpio_mode::wake_anyedge}.mode()
    == sleep::deep_sleep_gpio_mode::wake_anyedge
);
#endif
#endif

// wake_spec is satisfied by exactly the wake-up source specification types
static_assert(sleep::wake_spec<sleep::timer_wake>);
static_assert(sleep::wake_spec<sleep::gpio_wake>);
#if SOC_PM_SUPPORT_EXT0_WAKEUP
static_assert(sleep::wake_spec<sleep::ext0_wake>);
#endif
#if SOC_PM_SUPPORT_EXT1_WAKEUP
static_assert(sleep::wake_spec<sleep::ext1_wake>);
#endif
#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
static_assert(sleep::wake_spec<sleep::deep_sleep_gpio_wake>);
#endif
static_assert(!sleep::wake_spec<int>);
static_assert(!sleep::wake_spec<sleep::wakeup_source>);

#if SOC_PM_SUPPORT_EXT0_WAKEUP
// An EXT0 wake without a pull pulls its pin toward the idle level
static_assert(!sleep::ext0_wake{gpio_2, gpio::level::low}.pull.has_value());
static_assert(sleep::ext0_wake{gpio_2, gpio::level::low, gpio::pull_mode::floating}.pull == gpio::pull_mode::floating);
#endif

#if SOC_PM_SUPPORT_EXT1_WAKEUP
// An EXT1 wake without a pull pulls its pins toward the idle level. An explicit pull is kept.
static_assert(!sleep::ext1_wake{{gpio_2}, sleep::ext1_mode::any_high}.pull().has_value());
static_assert(!sleep::ext1_wake{uint64_t{1} << 2, sleep::ext1_mode::any_high}.pull().has_value());
static_assert(
    sleep::ext1_wake{{gpio_2}, sleep::ext1_mode::any_high, gpio::pull_mode::floating}.pull()
    == gpio::pull_mode::floating
);
static_assert(
    sleep::ext1_wake{uint64_t{1} << 2, sleep::ext1_mode::any_high, gpio::pull_mode::pullup}.pull()
    == gpio::pull_mode::pullup
);
static_assert(
    sleep::ext1_wake{uint64_t{1} << 2, sleep::ext1_mode::any_high, gpio::pull_mode::pullup}.pin_mask()
    == (uint64_t{1} << 2)
);
#endif

// =============================================================================
// Runtime tests
// =============================================================================

TEST_CASE("first boot reports no wakeup cause", "[sleep]") {
    TEST_ASSERT_FALSE(sleep::wakeup_cause().has_value());
}

TEST_CASE("timer wakeup can be armed and disarmed", "[sleep]") {
    auto enabled = sleep::try_enable_wakeup(sleep::timer_wake{10ms});
    TEST_ASSERT_TRUE(enabled.has_value());

    auto disabled = sleep::try_disable_wakeup_source(sleep::wakeup_source::timer);
    TEST_ASSERT_TRUE(disabled.has_value());
}

TEST_CASE("negative timer wakeup duration is rejected", "[sleep]") {
    auto enabled = sleep::try_enable_wakeup(sleep::timer_wake{-1ms});
    TEST_ASSERT_FALSE(enabled.has_value());
    TEST_ASSERT_TRUE(enabled.error() == errc::invalid_arg);
}

TEST_CASE("light sleep rejects an invalid wake source without sleeping", "[sleep]") {
    auto cause = sleep::try_light_sleep(sleep::gpio_wake{gpio::nc(), gpio::level::low});
    TEST_ASSERT_FALSE(cause.has_value());
    TEST_ASSERT_TRUE(cause.error() == errc::invalid_arg);
}

#if SOC_PM_SUPPORT_EXT1_WAKEUP
TEST_CASE("ext1 wakeup rejects unconnected pins", "[sleep]") {
    auto enabled = sleep::try_enable_wakeup(sleep::ext1_wake{{gpio::nc()}, sleep::ext1_mode::any_high});
    TEST_ASSERT_FALSE(enabled.has_value());
    TEST_ASSERT_TRUE(enabled.error() == errc::invalid_arg);
}
#endif

TEST_CASE("light sleep with an invalid source keeps the sources that are armed", "[sleep]") {
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::timer_wake{10s}).has_value());
    auto cause = sleep::try_light_sleep(sleep::gpio_wake{gpio::nc(), gpio::level::low}, sleep::timer_wake{50ms});
    TEST_ASSERT_FALSE(cause.has_value());
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::timer).has_value());

    // A source that the failed call has armed is disarmed
    cause = sleep::try_light_sleep(sleep::timer_wake{50ms}, sleep::gpio_wake{gpio::nc(), gpio::level::low});
    TEST_ASSERT_FALSE(cause.has_value());
    TEST_ASSERT_FALSE(sleep::try_disable_wakeup_source(sleep::wakeup_source::timer).has_value());
}

#if SOC_RTCIO_INPUT_OUTPUT_SUPPORTED && SOC_PM_SUPPORT_EXT1_WAKEUP
TEST_CASE("light sleep with an invalid ext1 wakeup keeps the armed ext1 pins", "[sleep]") {
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext1_wake{{gpio_2}, sleep::ext1_mode::any_high}).has_value());
    auto cause = sleep::try_light_sleep(sleep::ext1_wake{{gpio::nc()}, sleep::ext1_mode::any_high});
    TEST_ASSERT_FALSE(cause.has_value());
    TEST_ASSERT_TRUE(cause.error() == errc::invalid_arg);

    // Disarming fails if the source is not armed
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
    TEST_ASSERT_FALSE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
}

TEST_CASE("light sleep with a pin that cannot wake keeps the armed ext1 pins", "[sleep]") {
    const uint64_t other_pin = uint64_t{1} << 45;
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext1_wake{{gpio_2}, sleep::ext1_mode::any_high}).has_value());
    auto cause = sleep::try_light_sleep(sleep::ext1_wake{other_pin | (uint64_t{1} << 2), sleep::ext1_mode::any_high});
    TEST_ASSERT_FALSE(cause.has_value());
    TEST_ASSERT_TRUE(cause.error() == errc::invalid_arg);
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
}

TEST_CASE("disabling all wakeup sources forgets the ext1 pins", "[sleep]") {
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext1_wake{{gpio_2}, sleep::ext1_mode::any_high}).has_value());
    TEST_ASSERT_TRUE(sleep::try_disable_all_wakeup_sources().has_value());

    // If GPIO2 were still selected, the source would stay armed without GPIO4
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext1_wake{{gpio_4}, sleep::ext1_mode::any_high}).has_value());
    TEST_ASSERT_EQUAL(ESP_OK, esp_sleep_disable_ext1_wakeup_io(uint64_t{1} << 4));
    TEST_ASSERT_FALSE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
}
#endif

// The tests below read the RTC IO registers back. QEMU does not emulate these registers (they
// always read as zero), so the tests run only on hardware.
#if SOC_RTCIO_INPUT_OUTPUT_SUPPORTED && (SOC_PM_SUPPORT_EXT0_WAKEUP || SOC_PM_SUPPORT_EXT1_WAKEUP)
namespace {

struct rtc_pulls {
    bool pullup;
    bool pulldown;
};

rtc_pulls read_rtc_pulls(gpio_num_t num) {
    const int rtc_num = rtc_io_number_get(num);
    return {rtcio_ll_is_pullup_enabled(rtc_num), rtcio_ll_is_pulldown_enabled(rtc_num)};
}

void write_rtc_pulls(gpio_num_t num, rtc_pulls pulls) {
    if (pulls.pullup) {
        rtc_gpio_pullup_en(num);
    } else {
        rtc_gpio_pullup_dis(num);
    }
    if (pulls.pulldown) {
        rtc_gpio_pulldown_en(num);
    } else {
        rtc_gpio_pulldown_dis(num);
    }
}

bool rtc_pullup_enabled(gpio_num_t num) {
    return read_rtc_pulls(num).pullup;
}

bool rtc_pulldown_enabled(gpio_num_t num) {
    return read_rtc_pulls(num).pulldown;
}

// The RTC pulls of GPIO2 and GPIO4 before the first test that changed them
const std::array<rtc_pulls, 2>& initial_pulls() {
    static const std::array<rtc_pulls, 2> pulls{read_rtc_pulls(GPIO_NUM_2), read_rtc_pulls(GPIO_NUM_4)};
    return pulls;
}

bool& wake_pins_in_use() {
    static bool in_use = false;
    return in_use;
}

// Keeps the clock of the RTC IO on, so that the tests can use its registers while no source is armed
void enable_rtc_io([[maybe_unused]] bool enable) {
#if SOC_LP_IO_CLOCK_IS_INDEPENDENT
    io_mux_enable_lp_io_clock(GPIO_NUM_2, enable);
#endif
}

// Releases the hold of GPIO2 and GPIO4 and restores their RTC pulls, after a test that used them
void restore_wake_pins() {
    if (!wake_pins_in_use()) {
        return;
    }
    wake_pins_in_use() = false;
    // A failed test can leave the pins armed
    sleep::try_disable_all_wakeup_sources();
    rtc_gpio_hold_dis(GPIO_NUM_2);
    rtc_gpio_hold_dis(GPIO_NUM_4);
    gpio_isr_handler_remove(GPIO_NUM_2);
    // This also turns off the clock of the RTC IO
    gpio_reset_pin(GPIO_NUM_2);
    enable_rtc_io(true);
    write_rtc_pulls(GPIO_NUM_2, initial_pulls()[0]);
    write_rtc_pulls(GPIO_NUM_4, initial_pulls()[1]);
    enable_rtc_io(false);
}

// Saves the RTC pulls of GPIO2 and GPIO4, and restores them after the test, whether it passes or
// fails
void use_wake_pins() {
    enable_rtc_io(true);
    initial_pulls();
    wake_pins_in_use() = true;
    idfxx::test::run_after_each_test(&restore_wake_pins);
}

} // namespace
#endif

#if SOC_RTCIO_INPUT_OUTPUT_SUPPORTED && SOC_PM_SUPPORT_EXT1_WAKEUP
#if CONFIG_IDF_TARGET_ESP32
constexpr auto ext1_low = sleep::ext1_mode::all_low;
#else
constexpr auto ext1_low = sleep::ext1_mode::any_low;
#endif

TEST_CASE("ext1 wakeup sets the RTC pulls of its pins", "[sleep][hw]") {
    use_wake_pins();

    // A low trigger pulls the pin up by default
    const sleep::ext1_wake low{{gpio_2}, ext1_low};
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(low).has_value());
    sleep::detail::before_sleep();
    TEST_ASSERT_TRUE(rtc_pullup_enabled(GPIO_NUM_2));
    TEST_ASSERT_FALSE(rtc_pulldown_enabled(GPIO_NUM_2));
    sleep::detail::after_sleep();
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());

    // An explicit floating pull disables both pulls
    const sleep::ext1_wake floating{{gpio_2}, ext1_low, gpio::pull_mode::floating};
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(floating).has_value());
    sleep::detail::before_sleep();
    TEST_ASSERT_FALSE(rtc_pullup_enabled(GPIO_NUM_2));
    TEST_ASSERT_FALSE(rtc_pulldown_enabled(GPIO_NUM_2));
    sleep::detail::after_sleep();
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());

    // A high trigger pulls the pin down by default
    const sleep::ext1_wake high{{gpio_2}, sleep::ext1_mode::any_high};
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(high).has_value());
    sleep::detail::before_sleep();
    TEST_ASSERT_FALSE(rtc_pullup_enabled(GPIO_NUM_2));
    TEST_ASSERT_TRUE(rtc_pulldown_enabled(GPIO_NUM_2));
    sleep::detail::after_sleep();
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());

    // An explicit pull-up and pull-down enables both pulls
    const sleep::ext1_wake both{{gpio_2}, sleep::ext1_mode::any_high, gpio::pull_mode::pullup_pulldown};
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(both).has_value());
    sleep::detail::before_sleep();
    TEST_ASSERT_TRUE(rtc_pullup_enabled(GPIO_NUM_2));
    TEST_ASSERT_TRUE(rtc_pulldown_enabled(GPIO_NUM_2));
    sleep::detail::after_sleep();
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
}

TEST_CASE("ext1 wakeup sets the pulls of every selected pin", "[sleep][hw]") {
    use_wake_pins();

    const sleep::ext1_wake low{(uint64_t{1} << 2) | (uint64_t{1} << 4), ext1_low};
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(low).has_value());
    sleep::detail::before_sleep();
    TEST_ASSERT_TRUE(rtc_pullup_enabled(GPIO_NUM_2));
    TEST_ASSERT_FALSE(rtc_pulldown_enabled(GPIO_NUM_2));
    TEST_ASSERT_TRUE(rtc_pullup_enabled(GPIO_NUM_4));
    TEST_ASSERT_FALSE(rtc_pulldown_enabled(GPIO_NUM_4));
    sleep::detail::after_sleep();
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
}

TEST_CASE("an ext1 wakeup changes the pulls of its pins only while sleeping", "[sleep][hw]") {
    use_wake_pins();
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext1_wake{{gpio_2}, sleep::ext1_mode::any_high}).has_value());

    // The application can set the pulls while the source is armed
    write_rtc_pulls(GPIO_NUM_2, {.pullup = true, .pulldown = false});
    sleep::detail::before_sleep();
    TEST_ASSERT_FALSE(rtc_pullup_enabled(GPIO_NUM_2));
    TEST_ASSERT_TRUE(rtc_pulldown_enabled(GPIO_NUM_2));
    sleep::detail::after_sleep();
    TEST_ASSERT_TRUE(rtc_pullup_enabled(GPIO_NUM_2));
    TEST_ASSERT_FALSE(rtc_pulldown_enabled(GPIO_NUM_2));

    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
    TEST_ASSERT_TRUE(rtc_pullup_enabled(GPIO_NUM_2));
    TEST_ASSERT_FALSE(rtc_pulldown_enabled(GPIO_NUM_2));
}

#if SOC_PM_SUPPORT_EXT0_WAKEUP
TEST_CASE("the last armed source sets the pull of a pin that ext0 and ext1 use", "[sleep][hw]") {
    use_wake_pins();
    const sleep::ext0_wake pulled_up{gpio_2, gpio::level::low};
    const sleep::ext1_wake floating{{gpio_2}, ext1_low, gpio::pull_mode::floating};

    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(pulled_up).has_value());
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(floating).has_value());
    sleep::detail::before_sleep();
    TEST_ASSERT_FALSE(rtc_pullup_enabled(GPIO_NUM_2));
    TEST_ASSERT_FALSE(rtc_pulldown_enabled(GPIO_NUM_2));
    sleep::detail::after_sleep();

    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(pulled_up).has_value());
    sleep::detail::before_sleep();
    TEST_ASSERT_TRUE(rtc_pullup_enabled(GPIO_NUM_2));
    sleep::detail::after_sleep();
    TEST_ASSERT_TRUE(sleep::try_disable_all_wakeup_sources().has_value());
}

TEST_CASE("an ext1 pin keeps its pull when an ext0 wakeup of the same pin is disarmed", "[sleep][hw]") {
    use_wake_pins();
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext1_wake{{gpio_2}, sleep::ext1_mode::any_high}).has_value());
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext0_wake{gpio_2, gpio::level::low}).has_value());
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext0).has_value());

    sleep::detail::before_sleep();
    TEST_ASSERT_FALSE(rtc_pullup_enabled(GPIO_NUM_2));
    TEST_ASSERT_TRUE(rtc_pulldown_enabled(GPIO_NUM_2));
    sleep::detail::after_sleep();
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
}
#endif

TEST_CASE("ext1 pins deliver digital interrupts after light sleep", "[sleep][hw]") {
    use_wake_pins();
    gpio pin = gpio_2;
    TEST_ASSERT_TRUE(pin.try_set_direction(gpio::mode::input).has_value());
    TEST_ASSERT_TRUE(pin.try_set_pull_mode(gpio::pull_mode::pullup).has_value());

    // The pin is pulled down while sleeping, so the timer wakes the chip
    auto cause = sleep::try_light_sleep(sleep::ext1_wake{{pin}, sleep::ext1_mode::any_high}, sleep::timer_wake{50ms});
    TEST_ASSERT_TRUE(cause.has_value());
    TEST_ASSERT_TRUE(*cause == sleep::wakeup_source::timer);
    esp_rom_delay_us(100);
    TEST_ASSERT_TRUE(pin.get_level() == gpio::level::high);

    static std::atomic<int> edges;
    edges = 0;
    const esp_err_t installed = gpio_install_isr_service(0);
    TEST_ASSERT_TRUE(installed == ESP_OK || installed == ESP_ERR_INVALID_STATE);
    pin.set_intr_type(gpio::intr_type::negedge);
    TEST_ASSERT_EQUAL(ESP_OK, gpio_isr_handler_add(GPIO_NUM_2, [](void*) { ++edges; }, nullptr));
    edges = 0;
    TEST_ASSERT_TRUE(pin.try_set_pull_mode(gpio::pull_mode::pulldown).has_value());
    esp_rom_delay_us(100);
    TEST_ASSERT_TRUE(edges.load() > 0);
    gpio_isr_handler_remove(GPIO_NUM_2);
    if (installed == ESP_OK) {
        gpio_uninstall_isr_service();
    }
}

TEST_CASE("the pin of a persistent ext1 wakeup is a digital GPIO after each light sleep", "[sleep][hw]") {
    use_wake_pins();
    gpio pin = gpio_2;
    TEST_ASSERT_TRUE(pin.try_set_direction(gpio::mode::input).has_value());
    TEST_ASSERT_TRUE(pin.try_set_pull_mode(gpio::pull_mode::pullup).has_value());
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext1_wake{{pin}, sleep::ext1_mode::any_high}).has_value());

    // The pin is pulled down while sleeping, so the timer wakes the chip each time
    for (int i = 0; i < 2; ++i) {
        auto cause = sleep::try_light_sleep(sleep::timer_wake{50ms});
        TEST_ASSERT_TRUE(cause.has_value());
        TEST_ASSERT_TRUE(*cause == sleep::wakeup_source::timer);
        esp_rom_delay_us(100);
        TEST_ASSERT_TRUE(pin.get_level() == gpio::level::high);
    }
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
}

#if CONFIG_IDF_TARGET_ESP32S3
namespace {

bool rtc_hold_enabled(gpio_num_t num) {
    return (REG_READ(RTC_CNTL_PAD_HOLD_REG) & rtc_io_desc[rtc_io_number_get(num)].hold_force) != 0;
}

} // namespace

TEST_CASE("ext1 wakeup releases the hold of its pins when armed", "[sleep][hw]") {
    use_wake_pins();
    TEST_ASSERT_EQUAL(ESP_OK, rtc_gpio_hold_en(GPIO_NUM_2));
    TEST_ASSERT_TRUE(rtc_hold_enabled(GPIO_NUM_2));

    auto enabled = sleep::try_enable_wakeup(sleep::ext1_wake{{gpio_2}, ext1_low});
    TEST_ASSERT_TRUE(enabled.has_value());
    TEST_ASSERT_FALSE(rtc_hold_enabled(GPIO_NUM_2));
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
}

TEST_CASE("light sleep releases the hold of ext1 pins on return", "[sleep][hw]") {
    use_wake_pins();

    // Sleep holds the pad while the RTC peripherals are powered down. GPIO2 is pulled up and does
    // not trigger the wake, so the timer wakes the chip. The first light sleep after boot rejects a
    // 10 ms timer as too short, so the timer is longer.
    auto cause = sleep::try_light_sleep(sleep::ext1_wake{{gpio_2}, ext1_low}, sleep::timer_wake{50ms});
    TEST_ASSERT_TRUE(cause.has_value());
    TEST_ASSERT_TRUE(*cause == sleep::wakeup_source::timer);
    TEST_ASSERT_FALSE(rtc_hold_enabled(GPIO_NUM_2));
}
#endif
#endif

#if SOC_RTCIO_INPUT_OUTPUT_SUPPORTED && SOC_PM_SUPPORT_EXT0_WAKEUP
TEST_CASE("ext0 wakeup sets the RTC pulls of its pin", "[sleep][hw]") {
    use_wake_pins();

    // A high level pulls the pin down by default
    const sleep::ext0_wake high{gpio_4, gpio::level::high};
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(high).has_value());
    sleep::detail::before_sleep();
    TEST_ASSERT_FALSE(rtc_pullup_enabled(GPIO_NUM_4));
    TEST_ASSERT_TRUE(rtc_pulldown_enabled(GPIO_NUM_4));
    sleep::detail::after_sleep();
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext0).has_value());

    // A low level pulls the pin up by default
    const sleep::ext0_wake low{gpio_4, gpio::level::low};
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(low).has_value());
    sleep::detail::before_sleep();
    TEST_ASSERT_TRUE(rtc_pullup_enabled(GPIO_NUM_4));
    TEST_ASSERT_FALSE(rtc_pulldown_enabled(GPIO_NUM_4));
    sleep::detail::after_sleep();
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext0).has_value());

    // An explicit floating pull disables both pulls
    const sleep::ext0_wake floating{gpio_4, gpio::level::low, gpio::pull_mode::floating};
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(floating).has_value());
    sleep::detail::before_sleep();
    TEST_ASSERT_FALSE(rtc_pullup_enabled(GPIO_NUM_4));
    TEST_ASSERT_FALSE(rtc_pulldown_enabled(GPIO_NUM_4));
    sleep::detail::after_sleep();
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext0).has_value());
}

#if CONFIG_IDF_TARGET_ESP32S3
TEST_CASE("ext0 wakeup releases the hold of its pin when armed", "[sleep][hw]") {
    use_wake_pins();
    TEST_ASSERT_EQUAL(ESP_OK, rtc_gpio_hold_en(GPIO_NUM_4));
    TEST_ASSERT_TRUE(rtc_hold_enabled(GPIO_NUM_4));

    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext0_wake{gpio_4, gpio::level::low}).has_value());
    TEST_ASSERT_FALSE(rtc_hold_enabled(GPIO_NUM_4));
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext0).has_value());
}
#endif
#endif

#if SOC_RTCIO_INPUT_OUTPUT_SUPPORTED && (SOC_PM_SUPPORT_EXT0_WAKEUP || SOC_PM_SUPPORT_EXT1_WAKEUP)
TEST_CASE("ext0 and ext1 wakeups arm with every pull", "[sleep]") {
    use_wake_pins();
    constexpr gpio::pull_mode pulls[] = {
        gpio::pull_mode::pullup, gpio::pull_mode::pulldown, gpio::pull_mode::pullup_pulldown,
        gpio::pull_mode::floating,
    };
#if SOC_PM_SUPPORT_EXT1_WAKEUP
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext1_wake{{gpio_2, gpio_4}, sleep::ext1_mode::any_high}).has_value());
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
    for (auto pull : pulls) {
        TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext1_wake{{gpio_2, gpio_4}, sleep::ext1_mode::any_high, pull}).has_value());
        TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
    }
#endif
#if SOC_PM_SUPPORT_EXT0_WAKEUP
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext0_wake{gpio_4, gpio::level::low}).has_value());
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext0).has_value());
    for (auto pull : pulls) {
        TEST_ASSERT_TRUE(sleep::try_enable_wakeup(sleep::ext0_wake{gpio_4, gpio::level::low, pull}).has_value());
        TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext0).has_value());
    }
#endif
}
#endif

#if CONFIG_IDF_TARGET_ESP32
// GPIO34 to GPIO39 are input-only on the original ESP32 and have no internal pulls
TEST_CASE("ext1 wakeup rejects a pull on a pin without internal pulls", "[sleep]") {
    auto enabled = sleep::try_enable_wakeup(
        sleep::ext1_wake{{gpio_34}, sleep::ext1_mode::any_high, gpio::pull_mode::pulldown}
    );
    TEST_ASSERT_FALSE(enabled.has_value());
    TEST_ASSERT_TRUE(enabled.error() == errc::invalid_arg);

    // Without an explicit pull, or with a floating pull, the pin is armed without a pull
    const sleep::ext1_wake by_default{{gpio_34}, sleep::ext1_mode::any_high};
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(by_default).has_value());
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
    const sleep::ext1_wake floating{{gpio_34}, sleep::ext1_mode::any_high, gpio::pull_mode::floating};
    TEST_ASSERT_TRUE(sleep::try_enable_wakeup(floating).has_value());
    TEST_ASSERT_TRUE(sleep::try_disable_wakeup_source(sleep::wakeup_source::ext1).has_value());
}

TEST_CASE("ext0 wakeup rejects a pull on a pin without internal pulls", "[sleep]") {
    auto enabled = sleep::try_enable_wakeup(sleep::ext0_wake{gpio_34, gpio::level::low, gpio::pull_mode::pullup});
    TEST_ASSERT_FALSE(enabled.has_value());
    TEST_ASSERT_TRUE(enabled.error() == errc::invalid_arg);
}
#endif

#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
TEST_CASE("deep-sleep GPIO wakeup rejects unconnected pins", "[sleep]") {
    auto enabled = sleep::try_enable_wakeup(
        sleep::deep_sleep_gpio_wake{{gpio::nc()}, sleep::deep_sleep_gpio_mode::wake_low}
    );
    TEST_ASSERT_FALSE(enabled.has_value());
    TEST_ASSERT_TRUE(enabled.error() == errc::invalid_arg);
}

TEST_CASE("first boot reports no deep-sleep GPIO wakeup pins", "[sleep]") {
    TEST_ASSERT_TRUE(sleep::deep_sleep_gpio_wakeup_status() == 0);
}
#endif

// Light sleep needs real power-management hardware. QEMU does not emulate it
// (esp_light_sleep_start never returns in QEMU).
TEST_CASE("light sleep wakes on timer", "[sleep][hw]") {
    auto cause = sleep::try_light_sleep(sleep::timer_wake{50ms});
    TEST_ASSERT_TRUE(cause.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(sleep::wakeup_source::timer), std::to_underlying(*cause));

    // The wake source was disarmed on return.
    auto disabled = sleep::try_disable_wakeup_source(sleep::wakeup_source::timer);
    TEST_ASSERT_FALSE(disabled.has_value());
}

TEST_CASE("light sleep for a duration wakes on timer", "[sleep][hw]") {
    auto cause = sleep::try_light_sleep_for(50ms);
    TEST_ASSERT_TRUE(cause.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(sleep::wakeup_source::timer), std::to_underlying(*cause));
}

// =============================================================================
// Formatter tests
// =============================================================================

TEST_CASE("to_string names known wakeup sources", "[sleep]") {
    TEST_ASSERT_EQUAL_STRING("timer", sleep::to_string(sleep::wakeup_source::timer).c_str());
    TEST_ASSERT_EQUAL_STRING("gpio", sleep::to_string(sleep::wakeup_source::gpio).c_str());
    TEST_ASSERT_EQUAL_STRING("ext1", sleep::to_string(sleep::wakeup_source::ext1).c_str());
    TEST_ASSERT_EQUAL_STRING("other", sleep::to_string(sleep::wakeup_source::other).c_str());
}

TEST_CASE("to_string reports unrecognized wakeup sources", "[sleep]") {
    TEST_ASSERT_EQUAL_STRING("unknown(99)", sleep::to_string(static_cast<sleep::wakeup_source>(99)).c_str());
}

#ifdef CONFIG_IDFXX_STD_FORMAT
static_assert(std::formattable<sleep::wakeup_source, char>);

TEST_CASE("wakeup_source formatter outputs the source name", "[sleep]") {
    auto s = std::format("{}", sleep::wakeup_source::timer);
    TEST_ASSERT_EQUAL_STRING("timer", s.c_str());
    s = std::format("woke on {}", sleep::wakeup_source::gpio);
    TEST_ASSERT_EQUAL_STRING("woke on gpio", s.c_str());
}
#endif // CONFIG_IDFXX_STD_FORMAT

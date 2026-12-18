// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx panel_io
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "idfxx/panel_io"
#include "test_cleanup.hpp"
#include "unity.h"

#include <esp_lcd_panel_io.h>
#include <optional>
#include <type_traits>
#include <utility>

using idfxx::panel_io;
using namespace quanta::frequency_literals;

// SDA/SCL pins used by the I2C bus-creation tests. Any two free pins work. The
// ESP32-C2 only has GPIO 0-20, so it uses a lower SDA pin than the default 21.
#ifdef CONFIG_IDF_TARGET_ESP32C2
inline constexpr auto TEST_SDA = idfxx::gpio_4;
#else
inline constexpr auto TEST_SDA = idfxx::gpio_21;
#endif
inline constexpr auto TEST_SCL = idfxx::gpio_9;

namespace {

// A failed assertion longjmps out of the test, and destructors do not run. The buses and the panel
// IO are held here instead, and release_held() runs after every test, so that a failed test does
// not leave SPI2 or i2c0 claimed for the tests after it.
std::optional<idfxx::result<idfxx::spi::master_bus>>& held_spi_bus() {
    static std::optional<idfxx::result<idfxx::spi::master_bus>> bus;
    return bus;
}

std::optional<idfxx::result<idfxx::i2c::master_bus>>& held_i2c_bus() {
    static std::optional<idfxx::result<idfxx::i2c::master_bus>> bus;
    return bus;
}

std::optional<idfxx::result<panel_io>>& held_io() {
    static std::optional<idfxx::result<panel_io>> io;
    return io;
}

void release_held() {
    held_io().reset();
    held_i2c_bus().reset();
    held_spi_bus().reset();
}

// Holds the result of creating an SPI bus until the test ends, and returns it.
idfxx::result<idfxx::spi::master_bus>& hold_spi_bus(idfxx::result<idfxx::spi::master_bus> bus) {
    idfxx::test::run_after_each_test(&release_held);
    return held_spi_bus().emplace(std::move(bus));
}

// Holds the result of creating an I2C bus until the test ends, and returns it.
idfxx::result<idfxx::i2c::master_bus>& hold_i2c_bus(idfxx::result<idfxx::i2c::master_bus> bus) {
    idfxx::test::run_after_each_test(&release_held);
    return held_i2c_bus().emplace(std::move(bus));
}

} // namespace

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// spi_config is not default-constructible (cs_gpio, pclk_freq and the bit widths must be set)
static_assert(!std::is_default_constructible_v<panel_io::spi_config>);

// i2c_config is not default-constructible (device_address, scl_speed and the bit widths must be set)
static_assert(!std::is_default_constructible_v<panel_io::i2c_config>);

// dc_bit_offset is a bit offset within the control phase, which fits in a uint8_t
static_assert(std::is_same_v<decltype(panel_io::i2c_config::dc_bit_offset), uint8_t>);

// panel_io is non-copyable
static_assert(!std::is_copy_constructible_v<panel_io>);
static_assert(!std::is_copy_assignable_v<panel_io>);

// panel_io is move-only
static_assert(std::is_move_constructible_v<panel_io>);
static_assert(std::is_move_assignable_v<panel_io>);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

TEST_CASE("spi_config struct initialization", "[idfxx][panel_io]") {
    using namespace idfxx;

    panel_io::spi_config config{
        .cs_gpio = gpio_5,
        .dc_gpio = gpio_2,
        .spi_mode = 0,
        .pclk_freq = quanta::frequency::megahertz(10),
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };

    TEST_ASSERT_EQUAL(5, config.cs_gpio->num());
    TEST_ASSERT_EQUAL(2, config.dc_gpio.num());
    TEST_ASSERT_EQUAL(0, config.spi_mode);
    TEST_ASSERT_EQUAL(10000000, config.pclk_freq->count());
    TEST_ASSERT_EQUAL(10, config.trans_queue_depth);
    TEST_ASSERT_EQUAL(8, *config.lcd_cmd_bits);
    TEST_ASSERT_EQUAL(8, *config.lcd_param_bits);
}

TEST_CASE("spi_config flags initialization", "[idfxx][panel_io]") {
    panel_io::spi_config config{
        .cs_gpio = idfxx::gpio_5,
        .dc_gpio = idfxx::gpio_2,
        .spi_mode = 0,
        .pclk_freq = quanta::frequency::megahertz(10),
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };

    // Verify default flags are zero
    TEST_ASSERT_EQUAL(0, config.flags.dc_high_on_cmd);
    TEST_ASSERT_EQUAL(0, config.flags.dc_low_on_data);
    TEST_ASSERT_EQUAL(0, config.flags.dc_low_on_param);
    TEST_ASSERT_EQUAL(0, config.flags.octal_mode);
    TEST_ASSERT_EQUAL(0, config.flags.quad_mode);
    TEST_ASSERT_EQUAL(0, config.flags.sio_mode);
    TEST_ASSERT_EQUAL(0, config.flags.lsb_first);
    TEST_ASSERT_EQUAL(0, config.flags.cs_high_active);
}

TEST_CASE("spi_config with custom flags", "[idfxx][panel_io]") {
    using namespace idfxx;

    panel_io::spi_config config{
        .cs_gpio = gpio_5,
        .dc_gpio = gpio_2,
        .spi_mode = 0,
        .pclk_freq = quanta::frequency::megahertz(40),
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };

    // Set some flags
    config.flags.dc_low_on_data = 1;
    config.flags.lsb_first = 1;

    TEST_ASSERT_EQUAL(1, config.flags.dc_low_on_data);
    TEST_ASSERT_EQUAL(1, config.flags.lsb_first);
    TEST_ASSERT_EQUAL(0, config.flags.dc_high_on_cmd);
}

TEST_CASE("spi_config with cs pretrans and posttrans", "[idfxx][panel_io]") {
    using namespace idfxx;

    panel_io::spi_config config{
        .cs_gpio = gpio_5,
        .dc_gpio = gpio_2,
        .spi_mode = 0,
        .pclk_freq = quanta::frequency::megahertz(10),
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .cs_enable_pretrans = 4,
        .cs_enable_posttrans = 8,
    };

    TEST_ASSERT_EQUAL(4, config.cs_enable_pretrans);
    TEST_ASSERT_EQUAL(8, config.cs_enable_posttrans);
}

TEST_CASE("spi_config default initialization", "[idfxx][panel_io]") {
    panel_io::spi_config config{
        .cs_gpio = idfxx::gpio_5,
        .pclk_freq = 10_MHz,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };

    TEST_ASSERT_FALSE(config.dc_gpio.is_connected());
    TEST_ASSERT_EQUAL(0, config.spi_mode);
    TEST_ASSERT_EQUAL(10, config.trans_queue_depth);
    TEST_ASSERT_FALSE(config.on_color_transfer_done);
    TEST_ASSERT_EQUAL(0, config.cs_enable_pretrans);
    TEST_ASSERT_EQUAL(0, config.cs_enable_posttrans);
}

TEST_CASE("spi panel_io make rejects zero trans_queue_depth", "[idfxx][panel_io]") {
    idfxx::spi::bus_config bus_cfg{};
    bus_cfg.mosi = idfxx::gpio_11;
    bus_cfg.miso = idfxx::gpio_13;
    bus_cfg.sclk = idfxx::gpio_12;
    auto& bus = hold_spi_bus(idfxx::spi::master_bus::make(
        idfxx::spi::host_device::spi2, idfxx::spi::dma_chan::ch_auto, bus_cfg
    ));
    TEST_ASSERT_TRUE(bus.has_value());

    auto& io = held_io().emplace(panel_io::make(*bus, panel_io::spi_config{
        .cs_gpio = idfxx::gpio_10,
        .pclk_freq = 10_MHz,
        .trans_queue_depth = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    }));
    TEST_ASSERT_FALSE(io.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), io.error().value());
}

TEST_CASE("spi panel_io make rejects invalid config", "[idfxx][panel_io]") {
    idfxx::spi::bus_config bus_cfg{};
    bus_cfg.mosi = idfxx::gpio_11;
    bus_cfg.miso = idfxx::gpio_13;
    bus_cfg.sclk = idfxx::gpio_12;
    auto& bus = hold_spi_bus(idfxx::spi::master_bus::make(
        idfxx::spi::host_device::spi2, idfxx::spi::dma_chan::ch_auto, bus_cfg
    ));
    TEST_ASSERT_TRUE(bus.has_value());

    // Unconnected cs_gpio.
    auto& io = held_io().emplace(panel_io::make(*bus, panel_io::spi_config{
        .cs_gpio = idfxx::gpio::nc(),
        .pclk_freq = 10_MHz,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    }));
    TEST_ASSERT_FALSE(io.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), io.error().value());

    // Zero pclk_freq.
    io = panel_io::make(*bus, panel_io::spi_config{
        .cs_gpio = idfxx::gpio_10,
        .pclk_freq = 0_Hz,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    });
    TEST_ASSERT_FALSE(io.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), io.error().value());

    // Zero lcd_cmd_bits / lcd_param_bits.
    io = panel_io::make(*bus, panel_io::spi_config{
        .cs_gpio = idfxx::gpio_10,
        .pclk_freq = 10_MHz,
        .lcd_cmd_bits = 0,
        .lcd_param_bits = 8,
    });
    TEST_ASSERT_FALSE(io.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), io.error().value());

    io = panel_io::make(*bus, panel_io::spi_config{
        .cs_gpio = idfxx::gpio_10,
        .pclk_freq = 10_MHz,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 0,
    });
    TEST_ASSERT_FALSE(io.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), io.error().value());
}

TEST_CASE("i2c_config default initialization", "[idfxx][panel_io]") {
    panel_io::i2c_config config{
        .device_address = 0x3C,
        .scl_speed = 400_kHz,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };

    TEST_ASSERT_FALSE(config.on_color_transfer_done);
    TEST_ASSERT_EQUAL(0, config.control_phase_bytes);
    TEST_ASSERT_EQUAL(0, config.dc_bit_offset);
    TEST_ASSERT_EQUAL(0, config.flags.dc_low_on_data);
    TEST_ASSERT_EQUAL(0, config.flags.disable_control_phase);
}

TEST_CASE("i2c_config struct initialization", "[idfxx][panel_io]") {
    panel_io::i2c_config config{
        .device_address = 0x3C,
        .scl_speed = 400_kHz,
        .control_phase_bytes = 1,
        .dc_bit_offset = 6,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };

    TEST_ASSERT_EQUAL(0x3C, *config.device_address);
    TEST_ASSERT_EQUAL(400000, config.scl_speed->count());
    TEST_ASSERT_EQUAL(1, config.control_phase_bytes);
    TEST_ASSERT_EQUAL(6, config.dc_bit_offset);
    TEST_ASSERT_EQUAL(8, *config.lcd_cmd_bits);
    TEST_ASSERT_EQUAL(8, *config.lcd_param_bits);
}

TEST_CASE("i2c panel_io make rejects invalid config", "[idfxx][panel_io]") {
    auto& bus = hold_i2c_bus(
        idfxx::i2c::master_bus::make(idfxx::i2c::port::i2c0, TEST_SDA, TEST_SCL, 400_kHz)
    );
    TEST_ASSERT_TRUE(bus.has_value());

    // Zero device_address.
    auto& io = held_io().emplace(panel_io::make(
        *bus, {.device_address = 0, .scl_speed = 400_kHz, .lcd_cmd_bits = 8, .lcd_param_bits = 8}
    ));
    TEST_ASSERT_FALSE(io.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), io.error().value());

    // Zero scl_speed.
    io = panel_io::make(*bus, {.device_address = 0x3C, .scl_speed = 0_Hz, .lcd_cmd_bits = 8, .lcd_param_bits = 8});
    TEST_ASSERT_FALSE(io.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), io.error().value());

    // Zero lcd_cmd_bits / lcd_param_bits.
    io = panel_io::make(*bus, {.device_address = 0x3C, .scl_speed = 400_kHz, .lcd_cmd_bits = 0, .lcd_param_bits = 8});
    TEST_ASSERT_FALSE(io.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), io.error().value());

    io = panel_io::make(*bus, {.device_address = 0x3C, .scl_speed = 400_kHz, .lcd_cmd_bits = 8, .lcd_param_bits = 0});
    TEST_ASSERT_FALSE(io.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), io.error().value());
}

TEST_CASE("spi panel_io queues color transfers", "[idfxx][panel_io]") {
    idfxx::spi::bus_config bus_cfg{};
    bus_cfg.mosi = idfxx::gpio_11;
    bus_cfg.miso = idfxx::gpio_13;
    bus_cfg.sclk = idfxx::gpio_12;
    auto& bus = hold_spi_bus(idfxx::spi::master_bus::make(
        idfxx::spi::host_device::spi2, idfxx::spi::dma_chan::ch_auto, bus_cfg
    ));
    TEST_ASSERT_TRUE(bus.has_value());

    auto& io = held_io().emplace(panel_io::make(*bus, panel_io::spi_config{
        .cs_gpio = idfxx::gpio_10,
        .pclk_freq = 10_MHz,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    }));
    TEST_ASSERT_TRUE(io.has_value());

    TEST_ASSERT_TRUE(io->queues_color_transfers());
}

TEST_CASE("i2c panel_io does not queue color transfers", "[idfxx][panel_io]") {
    auto& bus = hold_i2c_bus(
        idfxx::i2c::master_bus::make(idfxx::i2c::port::i2c0, TEST_SDA, TEST_SCL, 400_kHz)
    );
    TEST_ASSERT_TRUE(bus.has_value());

    auto& io = held_io().emplace(panel_io::make(*bus, panel_io::i2c_config{
        .device_address = 0x3C,
        .scl_speed = 400_kHz,
        .control_phase_bytes = 1,
        .dc_bit_offset = 6,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    }));
    TEST_ASSERT_TRUE(io.has_value());

    TEST_ASSERT_FALSE(io->queues_color_transfers());
}

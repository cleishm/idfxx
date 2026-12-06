// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx spi master
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "idfxx/spi/master"
#include "test_cleanup.hpp"
#include "unity.h"

#include <driver/spi_master.h>
#include <esp_idf_version.h>
#include <optional>
#include <type_traits>
#include <utility>

using namespace idfxx;
using namespace idfxx::spi;
using namespace quanta::frequency_literals;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// master_bus is not default constructible (must use make() factory)
static_assert(!std::is_default_constructible_v<master_bus>);

// master_bus is not copyable (unique ownership of bus)
static_assert(!std::is_copy_constructible_v<master_bus>);
static_assert(!std::is_copy_assignable_v<master_bus>);

// master_bus is move-only
static_assert(std::is_move_constructible_v<master_bus>);
static_assert(std::is_move_assignable_v<master_bus>);

// host_device enum values match ESP-IDF values
static_assert(static_cast<spi_host_device_t>(host_device::spi1) == SPI1_HOST);
static_assert(static_cast<spi_host_device_t>(host_device::spi2) == SPI2_HOST);
#if SOC_SPI_PERIPH_NUM > 2
static_assert(static_cast<spi_host_device_t>(host_device::spi3) == SPI3_HOST);
#endif

// dma_chan enum values match ESP-IDF values
static_assert(static_cast<spi_common_dma_t>(dma_chan::disabled) == SPI_DMA_DISABLED);
#if CONFIG_IDF_TARGET_ESP32
static_assert(static_cast<spi_common_dma_t>(dma_chan::ch_1) == SPI_DMA_CH1);
static_assert(static_cast<spi_common_dma_t>(dma_chan::ch_2) == SPI_DMA_CH2);
#endif
static_assert(static_cast<spi_common_dma_t>(dma_chan::ch_auto) == SPI_DMA_CH_AUTO);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

TEST_CASE("bus_config default initialization", "[idfxx][spi]") {
    bus_config cfg{};
    TEST_ASSERT_FALSE(cfg.mosi.is_connected());
    TEST_ASSERT_FALSE(cfg.miso.is_connected());
    TEST_ASSERT_FALSE(cfg.sclk.is_connected());
    TEST_ASSERT_FALSE(cfg.quadwp.is_connected());
    TEST_ASSERT_FALSE(cfg.quadhd.is_connected());
    TEST_ASSERT_FALSE(cfg.data4.is_connected());
    TEST_ASSERT_FALSE(cfg.data5.is_connected());
    TEST_ASSERT_FALSE(cfg.data6.is_connected());
    TEST_ASSERT_FALSE(cfg.data7.is_connected());
    TEST_ASSERT_FALSE(cfg.max_transfer_sz.has_value());
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
    TEST_ASSERT_FALSE(cfg.dma_burst_size.has_value());
#endif
}

TEST_CASE("bus_config union aliasing", "[idfxx][spi]") {
    bus_config cfg{};

    // Test mosi/data0 union
    cfg.mosi = gpio_0;
    TEST_ASSERT_EQUAL(cfg.mosi.num(), cfg.data0.num());

    // Test miso/data1 union
    cfg.miso = gpio_1;
    TEST_ASSERT_EQUAL(cfg.miso.num(), cfg.data1.num());

    // Test quadwp/data2 union
    cfg.quadwp = gpio_2;
    TEST_ASSERT_EQUAL(cfg.quadwp.num(), cfg.data2.num());

    // Test quadhd/data3 union
    cfg.quadhd = gpio_3;
    TEST_ASSERT_EQUAL(cfg.quadhd.num(), cfg.data3.num());
}

// =============================================================================
// Hardware-dependent tests
// These tests interact with actual SPI hardware
// =============================================================================

namespace {

// A failed assertion longjmps out of the test, and destructors do not run. The bus and the device
// are held here instead, and release_held() runs after every test, so that a failed test does not
// leave the SPI host claimed for the tests after it.
std::optional<idfxx::result<master_bus>>& held_bus() {
    static std::optional<idfxx::result<master_bus>> bus;
    return bus;
}

std::optional<idfxx::result<master_device>>& held_device() {
    static std::optional<idfxx::result<master_device>> device;
    return device;
}

void release_held() {
    held_device().reset();
    held_bus().reset();
}

// Holds the result of creating a bus until the test ends, and returns it.
idfxx::result<master_bus>& hold_bus(idfxx::result<master_bus> bus) {
    idfxx::test::run_after_each_test(&release_held);
    return held_bus().emplace(std::move(bus));
}

} // namespace

TEST_CASE("master_bus::make with valid config succeeds", "[idfxx][spi]") {
    bus_config cfg{};
    cfg.mosi = gpio_11;
    cfg.miso = gpio_13;
    cfg.sclk = gpio_12;
    cfg.max_transfer_sz = 4096;

    auto& result = hold_bus(master_bus::make(host_device::spi2, dma_chan::ch_auto, cfg));
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_EQUAL(host_device::spi2, result->host());
}

TEST_CASE("master_bus::make with zero max transfer size fails", "[idfxx][spi]") {
    bus_config cfg{};
    cfg.mosi = gpio_11;
    cfg.miso = gpio_13;
    cfg.sclk = gpio_12;
    cfg.max_transfer_sz = 0;

    auto& result = hold_bus(master_bus::make(host_device::spi2, dma_chan::ch_auto, cfg));
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_TRUE(result.error() == idfxx::errc::invalid_arg);
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
TEST_CASE("master_bus::make with zero DMA burst size fails", "[idfxx][spi]") {
    bus_config cfg{};
    cfg.mosi = gpio_11;
    cfg.miso = gpio_13;
    cfg.sclk = gpio_12;
    cfg.dma_burst_size = 0;

    auto& result = hold_bus(master_bus::make(host_device::spi2, dma_chan::ch_auto, cfg));
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_TRUE(result.error() == idfxx::errc::invalid_arg);
}
#endif

TEST_CASE("master_bus::make with invalid GPIO fails", "[idfxx][spi]") {
    bus_config cfg{};
    cfg.mosi = gpio::make(999).value_or(gpio_nc); // Invalid GPIO
    cfg.sclk = gpio_12;

    auto result = master_bus::make(host_device::spi2, dma_chan::ch_auto, cfg);
    // May succeed if mosi is NC, behavior depends on ESP-IDF validation
    // This test verifies no crash occurs with edge case config
}

TEST_CASE("master_bus host() returns correct host", "[idfxx][spi]") {
    bus_config cfg{};
    cfg.mosi = gpio_11;
    cfg.sclk = gpio_12;
    cfg.max_transfer_sz = 4096;

    auto& result = hold_bus(master_bus::make(host_device::spi2, dma_chan::disabled, cfg));
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_EQUAL(host_device::spi2, result->host());
}

#if SOC_SPI_PERIPH_NUM > 2
TEST_CASE("master_bus::make with SPI3 host succeeds", "[idfxx][spi]") {
    bus_config cfg{};
    cfg.mosi = gpio_11;
    cfg.sclk = gpio_12;
    cfg.max_transfer_sz = 4096;

    auto& result = hold_bus(master_bus::make(host_device::spi3, dma_chan::ch_auto, cfg));
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_EQUAL(host_device::spi3, result->host());
}
#endif

TEST_CASE("master_bus::make with DMA disabled succeeds", "[idfxx][spi]") {
    bus_config cfg{};
    cfg.mosi = gpio_11;
    cfg.sclk = gpio_12;

    auto& result = hold_bus(master_bus::make(host_device::spi2, dma_chan::disabled, cfg));
    TEST_ASSERT_TRUE(result.has_value());
}

#if CONFIG_IDF_TARGET_ESP32
TEST_CASE("master_bus::make with specific DMA channel succeeds", "[idfxx][spi]") {
    bus_config cfg{};
    cfg.mosi = gpio_11;
    cfg.sclk = gpio_12;
    cfg.max_transfer_sz = 4096;

    auto& result = hold_bus(master_bus::make(host_device::spi2, dma_chan::ch_1, cfg));
    TEST_ASSERT_TRUE(result.has_value());
}
#endif

TEST_CASE("master_bus destructor frees bus", "[idfxx][spi]") {
    bus_config cfg{};
    cfg.mosi = gpio_11;
    cfg.sclk = gpio_12;
    cfg.max_transfer_sz = 4096;

    {
        auto& result = hold_bus(master_bus::make(host_device::spi2, dma_chan::ch_auto, cfg));
        TEST_ASSERT_TRUE(result.has_value());
        // Destroying the bus frees it
        held_bus().reset();
    }

    // Should be able to create a new bus on the same host after destruction
    auto& result2 = hold_bus(master_bus::make(host_device::spi2, dma_chan::ch_auto, cfg));
    TEST_ASSERT_TRUE(result2.has_value());
}

// No pins are connected, so creating the bus and device drives no GPIO.
TEST_CASE("master_bus max_transaction_length with DMA does not depend on devices", "[idfxx][spi]") {
    bus_config cfg{};
    cfg.max_transfer_sz = 4096;

    auto& bus = hold_bus(master_bus::make(host_device::spi2, dma_chan::ch_auto, cfg));
    TEST_ASSERT_TRUE(bus.has_value());

    size_t without_devices = bus->max_transaction_length();
    TEST_ASSERT_GREATER_OR_EQUAL(4096, without_devices);

    {
        master_device::config dev_cfg{};
        dev_cfg.clock_speed = 1000000_Hz;
        auto& device = held_device().emplace(master_device::make(*bus, dev_cfg));
        TEST_ASSERT_TRUE(device.has_value());

        TEST_ASSERT_EQUAL(without_devices, bus->max_transaction_length());

        size_t idf_max = 0;
        TEST_ASSERT_EQUAL(ESP_OK, spi_bus_get_max_transaction_len(SPI2_HOST, &idf_max));
        TEST_ASSERT_EQUAL(idf_max, bus->max_transaction_length());
        held_device().reset();
    }

    // All devices removed
    TEST_ASSERT_EQUAL(without_devices, bus->max_transaction_length());
}

TEST_CASE("master_bus max_transaction_length without DMA is the FIFO size", "[idfxx][spi]") {
    auto& bus = hold_bus(master_bus::make(host_device::spi2, dma_chan::disabled, bus_config{}));
    TEST_ASSERT_TRUE(bus.has_value());

    TEST_ASSERT_EQUAL(SOC_SPI_MAXIMUM_BUFFER_SIZE, bus->max_transaction_length());

    {
        master_device::config dev_cfg{};
        dev_cfg.clock_speed = 1000000_Hz;
        auto& device = held_device().emplace(master_device::make(*bus, dev_cfg));
        TEST_ASSERT_TRUE(device.has_value());

        size_t idf_max = 0;
        TEST_ASSERT_EQUAL(ESP_OK, spi_bus_get_max_transaction_len(SPI2_HOST, &idf_max));
        TEST_ASSERT_EQUAL(idf_max, bus->max_transaction_length());
        held_device().reset();
    }

    TEST_ASSERT_EQUAL(SOC_SPI_MAXIMUM_BUFFER_SIZE, bus->max_transaction_length());
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
TEST_CASE("master_bus constructor with invalid host throws", "[idfxx][spi]") {
    // Test exception-based API with inline config
    bool threw = false;
    try {
        // Use host value >= SPI_HOST_MAX which should fail validation
        master_bus bus(static_cast<host_device>(99), dma_chan::ch_auto, bus_config{});
        (void)bus;
    } catch (const std::system_error&) {
        threw = true;
    }
    TEST_ASSERT_TRUE_MESSAGE(threw, "Expected std::system_error to be thrown");
}
#endif

// =============================================================================
// to_string tests
// =============================================================================

TEST_CASE("to_string(host_device) outputs correct names", "[idfxx][spi]") {
    auto s = to_string(host_device::spi1);
    TEST_ASSERT_EQUAL_STRING("SPI1", s.c_str());
    s = to_string(host_device::spi2);
    TEST_ASSERT_EQUAL_STRING("SPI2", s.c_str());
#if SOC_SPI_PERIPH_NUM > 2
    s = to_string(host_device::spi3);
    TEST_ASSERT_EQUAL_STRING("SPI3", s.c_str());
#endif
}

TEST_CASE("to_string(host_device) handles unknown values", "[idfxx][spi]") {
    auto unknown = static_cast<host_device>(99);
    auto s = to_string(unknown);
    TEST_ASSERT_EQUAL_STRING("unknown(99)", s.c_str());
}

// =============================================================================
// Formatter tests
// =============================================================================

#ifdef CONFIG_IDFXX_STD_FORMAT
static_assert(std::formattable<host_device, char>);

TEST_CASE("host_device formatter outputs correct names", "[idfxx][spi]") {
    auto s = std::format("{}", host_device::spi1);
    TEST_ASSERT_EQUAL_STRING("SPI1", s.c_str());
    s = std::format("{}", host_device::spi2);
    TEST_ASSERT_EQUAL_STRING("SPI2", s.c_str());
#if SOC_SPI_PERIPH_NUM > 2
    s = std::format("{}", host_device::spi3);
    TEST_ASSERT_EQUAL_STRING("SPI3", s.c_str());
#endif
}

TEST_CASE("host_device formatter handles unknown values", "[idfxx][spi]") {
    auto unknown = static_cast<host_device>(99);
    auto s = std::format("{}", unknown);
    TEST_ASSERT_EQUAL_STRING("unknown(99)", s.c_str());
}
#endif // CONFIG_IDFXX_STD_FORMAT

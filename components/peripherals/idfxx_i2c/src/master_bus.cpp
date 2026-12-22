// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "bus_mutex.hpp"

#include <idfxx/i2c/master>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <driver/i2c_master.h>
#include <esp_log.h>
#include <limits>
#include <optional>
#include <utility>

namespace {

const char* TAG = "idfxx::i2c::master_bus";

using namespace idfxx::i2c;

// The largest value that fits the filter's register field. The driver does not check the value, and
// the register drops the bits that do not fit.
#if CONFIG_IDF_TARGET_ESP32
constexpr uint8_t max_glitch_ignore_cnt = 7;
#else
constexpr uint8_t max_glitch_ignore_cnt = 15;
#endif

i2c_clock_source_t to_idf(clk_source src) {
    switch (src) {
#if SOC_I2C_SUPPORT_APB
    case clk_source::apb:
        return I2C_CLK_SRC_APB;
#endif
#if SOC_I2C_SUPPORT_REF_TICK
    case clk_source::ref_tick:
        return I2C_CLK_SRC_REF_TICK;
#endif
#if SOC_I2C_SUPPORT_XTAL
    case clk_source::xtal:
        return I2C_CLK_SRC_XTAL;
#endif
#if SOC_I2C_SUPPORT_RTC
    case clk_source::rc_fast:
        return I2C_CLK_SRC_RC_FAST;
#endif
    default:
        return I2C_CLK_SRC_DEFAULT;
    }
}

#if SOC_LP_I2C_SUPPORTED
lp_i2c_clock_source_t to_idf(lp_clk_source src) {
    switch (src) {
    case lp_clk_source::lp_fast:
        return LP_I2C_SCLK_LP_FAST;
    case lp_clk_source::xtal_d2:
        return LP_I2C_SCLK_XTAL_D2;
    default:
        return LP_I2C_SCLK_DEFAULT;
    }
}
#endif

} // namespace

namespace idfxx::i2c {

static result<i2c_master_bus_handle_t> make_bus(enum port port, const master_bus::config& cfg) {
    if (!cfg.sda->is_connected()) {
        ESP_LOGD(TAG, "Field 'sda' has an invalid value");
        return error(errc::invalid_arg);
    }
    if (!cfg.scl->is_connected()) {
        ESP_LOGD(TAG, "Field 'scl' has an invalid value");
        return error(errc::invalid_arg);
    }
    if (cfg.frequency->count() <= 0 ||
        cfg.frequency->count() > std::numeric_limits<uint32_t>::max()) {
        ESP_LOGD(TAG, "Field 'frequency' has an invalid value");
        return error(errc::invalid_arg);
    }
    if (cfg.glitch_ignore_cnt > max_glitch_ignore_cnt) {
        ESP_LOGD(TAG, "Field 'glitch_ignore_cnt' has an invalid value");
        return error(errc::invalid_arg);
    }
    // Check the level before the call to the driver. In ESP-IDF 6.0 and earlier, the driver does
    // not release the port when it rejects the priority.
    auto intr_priority = idfxx::detail::to_idf_intr_priority(cfg.intr_level);
    if (!intr_priority) {
        ESP_LOGD(TAG, "Field 'intr_level' has an invalid value");
        return error(intr_priority.error());
    }

    i2c_master_bus_config_t bus_config{
        .i2c_port = std::to_underlying(port),
        .sda_io_num = cfg.sda->idf_num(),
        .scl_io_num = cfg.scl->idf_num(),
        .clk_source = to_idf(cfg.clk_source),
        .glitch_ignore_cnt = cfg.glitch_ignore_cnt,
        .intr_priority = *intr_priority,
        .trans_queue_depth = 0, // Transfers finish before the driver call returns
        .flags = {
            .enable_internal_pullup = cfg.enable_internal_pullup ? 1u : 0u,
            .allow_pd = cfg.allow_pd ? 1u : 0u,
        },
    };
#if SOC_LP_I2C_SUPPORTED
    if (port == port::lp_i2c0) {
        bus_config.lp_source_clk = to_idf(cfg.lp_source_clk);
    }
#endif

    i2c_master_bus_handle_t handle;
    if (auto err = i2c_new_master_bus(&bus_config, &handle); err != ESP_OK) {
        ESP_LOGD(
            TAG,
            "Failed to create I2C master bus on port %d (SDA: GPIO%d, SCL: GPIO%d, Frequency: %d Hz): %s",
            std::to_underlying(port),
            cfg.sda->num(),
            cfg.scl->num(),
            static_cast<int>(cfg.frequency->count()),
            esp_err_to_name(err)
        );
        if (err == ESP_ERR_NO_MEM) {
            raise_no_mem();
        }
        return error(err);
    }

    ESP_LOGD(
        TAG,
        "I2C master bus created on port %d (SDA: GPIO%d, SCL: GPIO%d, Frequency: %d Hz)",
        std::to_underlying(port),
        cfg.sda->num(),
        cfg.scl->num(),
        static_cast<int>(cfg.frequency->count())
    );
    return handle;
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
master_bus::master_bus(enum port port, const config& cfg)
    : master_bus(unwrap(make_bus(port, cfg)), port, cfg.frequency) {}

master_bus::master_bus(enum port port, gpio sda, gpio scl, quanta::frequency::hertz frequency)
    : master_bus(port, config{.sda = sda, .scl = scl, .frequency = frequency}) {}
#endif

result<master_bus> master_bus::make(enum port port, const config& cfg) {
    return make_bus(port, cfg).transform([&](auto handle) {
        return master_bus{handle, port, cfg.frequency};
    });
}

result<master_bus>
master_bus::make(enum port port, gpio sda, gpio scl, quanta::frequency::hertz frequency) {
    return make(port, config{.sda = sda, .scl = scl, .frequency = frequency});
}

master_bus::master_bus(
    i2c_master_bus_handle_t handle,
    enum port port,
    quanta::frequency::hertz frequency
)
    : _mux(std::make_unique<bus_mutex>())
    , _handle(handle)
    , _port(port)
    , _frequency(frequency) {}

master_bus::master_bus(master_bus&& other) noexcept
    : _mux(std::move(other._mux))
    , _handle(std::exchange(other._handle, nullptr))
    , _port(other._port)
    , _frequency(other._frequency) {}

master_bus& master_bus::operator=(master_bus&& other) noexcept {
    if (this != &other) {
        _delete();
        _mux = std::move(other._mux);
        _handle = std::exchange(other._handle, nullptr);
        _port = other._port;
        _frequency = other._frequency;
    }
    return *this;
}

master_bus::~master_bus() {
    _delete();
}

void master_bus::_delete() noexcept {
    if (_handle != nullptr) {
        i2c_del_master_bus(_handle);
        _handle = nullptr;
    }
}

void master_bus::lock() const {
    if (!_mux) {
        return;
    }
    _mux->lock();
}

bool master_bus::try_lock() const noexcept {
    return _try_lock(0);
}

void master_bus::unlock() const {
    if (!_mux) {
        return;
    }
    _mux->unlock();
}

bool master_bus::_try_lock(TickType_t ticks) const {
    if (!_mux) {
        return false;
    }
    return _mux->try_lock(ticks);
}

std::unique_lock<master_bus::bus_mutex>
master_bus::_lock_until(std::chrono::steady_clock::time_point deadline) const {
    // A bus that is free is taken at once, without reading the clock.
    if (_mux->try_lock(0)) {
        return std::unique_lock(*_mux, std::adopt_lock);
    }
    if (deadline == std::chrono::steady_clock::time_point::max()) {
        return std::unique_lock(*_mux);
    }
    if (try_lock_until(deadline)) {
        return std::unique_lock(*_mux, std::adopt_lock);
    }
    return std::unique_lock(*_mux, std::defer_lock);
}

namespace {

// The driver converts a timeout in milliseconds to ticks with pdMS_TO_TICKS(). Without
// CONFIG_FREERTOS_SMP, the macro multiplies by configTICK_RATE_HZ in 32 bits. The limit keeps the
// product in 32 bits. The driver's parameter is an int, so the limit is also at most INT_MAX. A
// transfer with more time left than the limit gets the limit. A stuck transfer can then fail
// before the deadline.
constexpr int64_t max_xfer_timeout_ms = std::min<int64_t>(
    std::numeric_limits<int>::max(),
    std::numeric_limits<uint32_t>::max() / configTICK_RATE_HZ
);

// Returns the least number of milliseconds that pdMS_TO_TICKS() converts to at least the given
// number of ticks, or max_xfer_timeout_ms if that is less.
constexpr int xfer_timeout_ms_for(int64_t ticks) {
    const int64_t ms = (ticks * 1000 + configTICK_RATE_HZ - 1) / configTICK_RATE_HZ;
    return static_cast<int>(std::min(ms, max_xfer_timeout_ms));
}

// Returns true if the driver converts the timeout for the given number of ticks back to at least
// that many ticks.
constexpr bool xfer_timeout_keeps_ticks(int64_t ticks) {
    return static_cast<int64_t>(pdMS_TO_TICKS(xfer_timeout_ms_for(ticks))) >= ticks;
}

constexpr int64_t max_xfer_timeout_ticks = max_xfer_timeout_ms * configTICK_RATE_HZ / 1000;

static_assert(static_cast<int64_t>(pdMS_TO_TICKS(max_xfer_timeout_ms)) == max_xfer_timeout_ticks);
static_assert(xfer_timeout_keeps_ticks(1));
static_assert(xfer_timeout_keeps_ticks(2));
static_assert(xfer_timeout_keeps_ticks(7));
static_assert(xfer_timeout_keeps_ticks(configTICK_RATE_HZ + 1));
static_assert(xfer_timeout_keeps_ticks(max_xfer_timeout_ticks));

} // namespace

std::optional<int> master_bus::_xfer_timeout_ms(std::chrono::steady_clock::time_point deadline) {
    using clock = std::chrono::steady_clock;
    if (deadline == clock::time_point::max()) {
        return -1;
    }
    const auto now = clock::now();
    if (deadline <= now) {
        return std::nullopt;
    }
    // The driver waits for each step of the transfer with a timeout in ticks, and does not repeat
    // a wait.
    return xfer_timeout_ms_for(idfxx::detail::single_wait_ticks(deadline - now));
}

std::vector<uint16_t> master_bus::_scan_devices(std::chrono::microseconds timeout) const {
    if (_handle == nullptr) {
        return {};
    }
    std::vector<uint16_t> devices;

    ESP_LOGD(TAG, "Scanning I2C bus %d...", std::to_underlying(_port));

    // Scan addresses 0x08 to 0x77 (standard 7-bit address range, excluding reserved addresses)
    for (uint16_t addr = 0x08; addr <= 0x77; addr++) {
        _probe(addr, idfxx::detail::deadline_after(timeout))
            .transform([&] {
                devices.push_back(addr);
                ESP_LOGD(TAG, "  Found device at address 0x%02X", addr);
            })
            .transform_error([&](auto ec) {
                if (ec != errc::not_found) {
                    auto msg = ec.message();
                    ESP_LOGD(TAG, "  Error probing address 0x%02X: %s", addr, msg.c_str());
                }
                return ec;
            });
    }

    if (devices.empty()) {
        ESP_LOGD(TAG, "  No devices found on I2C bus %d", std::to_underlying(_port));
    } else {
        ESP_LOGD(
            TAG, "  Found %zu device(s) on I2C bus %d", devices.size(), std::to_underlying(_port)
        );
    }
    return devices;
}

// The driver reports ESP_ERR_NOT_FOUND for an absent device, and ESP_ERR_TIMEOUT both for a probe
// that times out on the bus and for failing to take its own bus lock in time.
result<void>
master_bus::_probe(uint16_t address, std::chrono::steady_clock::time_point deadline) const {
    if (_handle == nullptr) {
        return error(errc::invalid_state);
    }
    esp_err_t err;
    {
        auto lock = _lock_until(deadline);
        if (!lock.owns_lock()) {
            ESP_LOGD(
                TAG,
                "Timed out acquiring I2C bus %d to probe address 0x%02X",
                std::to_underlying(_port),
                address
            );
            return error(errc::timeout);
        }
        auto timeout_ms = _xfer_timeout_ms(deadline);
        if (!timeout_ms) {
            ESP_LOGD(
                TAG,
                "No time left to probe address 0x%02X on I2C bus %d",
                address,
                std::to_underlying(_port)
            );
            return error(errc::timeout);
        }
        err = i2c_master_probe(_handle, address, *timeout_ms);
    }
    // An absent device (ESP_ERR_NOT_FOUND) is the common case during a scan, so it isn't logged
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        ESP_LOGD(
            TAG,
            "Error probing address 0x%02X on I2C bus %d: %s",
            address,
            std::to_underlying(_port),
            esp_err_to_name(err)
        );
    }
    return wrap(err);
}

} // namespace idfxx::i2c

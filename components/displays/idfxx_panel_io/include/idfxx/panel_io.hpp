// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/panel_io>
 * @file panel_io.hpp
 * @brief Display panel I/O class.
 *
 * @defgroup idfxx_panel_io Panel I/O Component
 * @brief Panel I/O interface for SPI- and I2C-connected displays.
 *
 * Provides the communication layer for SPI- and I2C-connected display panels
 * (LCD, OLED, and ePaper) and touch controllers.
 *
 * Depends on @ref idfxx_core for error handling, @ref idfxx_gpio for pin
 * configuration, @ref idfxx_spi for SPI bus integration, and @ref idfxx_i2c
 * for I2C bus integration.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/i2c/master>
#include <idfxx/required>
#include <idfxx/spi/master>

#include <cstdint>
#include <esp_lcd_panel_io.h>
#include <functional>
#include <memory>
#include <quanta/frequency>

namespace idfxx {

/**
 * @headerfile <idfxx/panel_io>
 * @brief Panel I/O interface for SPI- and I2C-connected displays.
 *
 * Provides the communication layer for display panels (LCD, OLED, ePaper)
 * and touch controllers that use SPI or I2C. This type is non-copyable and
 * move-only. A moved-from object must not be used: any operation other than
 * destruction or assignment is undefined behavior.
 */
class panel_io {
public:
    /**
     * @brief Callback type invoked when color data transfer has finished.
     *
     * For SPI panel I/O the callback runs in ISR context. For I2C it runs in the
     * task that issued the transfer, before the transfer call returns. In either
     * case it must not throw: throwing is not permitted in ISR context, and an
     * exception cannot propagate out of the driver to the caller.
     *
     * @param edata Panel IO event data.
     * @return Whether a high priority task has been woken up by this function.
     */
    typedef std::move_only_function<bool(esp_lcd_panel_io_event_data_t* edata)>
        color_transfer_done_callback;

    /**
     * @headerfile <idfxx/panel_io>
     * @brief SPI-based panel I/O configuration.
     *
     * Every field other than cs_gpio, pclk_freq, lcd_cmd_bits, and lcd_param_bits has a
     * sensible default.
     */
    struct spi_config {
        /// GPIO used for CS line
        required<gpio> cs_gpio;
        /// GPIO used to select the D/C line. Set to gpio::nc() if not used.
        gpio dc_gpio = gpio::nc();
        /// Traditional SPI mode (0~3)
        int spi_mode = 0;
        /// Frequency of pixel clock
        required<quanta::frequency::hertz> pclk_freq;
        /// Size of the internal transaction queue. Must be at least 1. A value of 0 is rejected
        /// with `errc::invalid_arg`.
        size_t trans_queue_depth = 10;
        /// Callback invoked when color data transfer has finished
        color_transfer_done_callback on_color_transfer_done = nullptr;
        /// Bit-width of LCD command
        required<int> lcd_cmd_bits;
        /// Bit-width of LCD parameter
        required<int> lcd_param_bits;
        /// Number of SPI bit-cycles for which CS is active before the transmission (0-16)
        uint8_t cs_enable_pretrans = 0;
        /// Number of SPI bit-cycles for which CS stays active after the transmission (0-16)
        uint8_t cs_enable_posttrans = 0;
        struct {
            /// If enabled, DC level = 1 indicates command transfer
            unsigned int dc_high_on_cmd : 1 = 0;
            /// If enabled, DC level = 0 indicates color data transfer
            unsigned int dc_low_on_data : 1 = 0;
            /// If enabled, DC level = 0 indicates parameter transfer
            unsigned int dc_low_on_param : 1 = 0;
            /// Transmit in octal mode (8 data lines). This mode is used to simulate Intel 8080
            /// timing.
            unsigned int octal_mode : 1 = 0;
            /// Transmit in quad mode (4 data lines). This mode is useful when transmitting LCD
            /// parameters (commands use only one line).
            unsigned int quad_mode : 1 = 0;
            /// Read and write through a single data line (MOSI)
            unsigned int sio_mode : 1 = 0;
            /// transmit LSB bit first
            unsigned int lsb_first : 1 = 0;
            /// CS line is high active
            unsigned int cs_high_active : 1 = 0;
        } flags = {}; ///< Extra flags to fine-tune the SPI device
    };

    /**
     * @headerfile <idfxx/panel_io>
     * @brief I2C-based panel I/O configuration.
     *
     * Every field other than device_address, scl_speed, lcd_cmd_bits, and lcd_param_bits has
     * a sensible default. The control-phase framing is a property of the panel controller.
     * Panel driver components typically provide a pre-filled configuration (e.g.
     * `ssd1306::i2c_io_config()`) or document the values that they require.
     */
    struct i2c_config {
        /// 7-bit I2C device address (e.g. 0x3C for a typical SSD1306)
        required<uint16_t> device_address;
        /// I2C SCL frequency
        required<quanta::frequency::hertz> scl_speed;
        /// Callback invoked when color data transfer has finished
        color_transfer_done_callback on_color_transfer_done = nullptr;
        /// Number of bytes into which the panel encodes control information (e.g. D/C selection)
        /// during the control phase
        size_t control_phase_bytes = 0;
        /// Offset of the D/C selection bit in the control phase, in bits
        uint8_t dc_bit_offset = 0;
        /// Bit-width of LCD command
        required<int> lcd_cmd_bits;
        /// Bit-width of LCD parameter
        required<int> lcd_param_bits;
        struct {
            /// If enabled, DC bit = 0 indicates data transfer and DC bit = 1 indicates command
            /// transfer. If not enabled, the reverse applies.
            unsigned int dc_low_on_data : 1 = 0;
            /// If enabled, the control phase isn't used
            unsigned int disable_control_phase : 1 = 0;
        } flags = {}; ///< Extra flags to fine-tune the I2C device
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a new panel I/O interface.
     *
     * Does not take ownership of @p spi_bus. It is the caller's responsibility to ensure that
     * this panel_io does not outlive the bus.
     *
     * @param spi_bus The SPI bus.
     * @param cfg     Panel I/O configuration.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit panel_io(idfxx::spi::master_bus& spi_bus, spi_config cfg);
#endif

    /**
     * @brief Creates a new panel I/O interface.
     *
     * Does not take ownership of @p spi_bus. It is the caller's responsibility to ensure that
     * this panel_io does not outlive the bus.
     *
     * @param spi_bus The SPI bus.
     * @param cfg     Panel I/O configuration.
     *
     * @return The new panel_io, or an error.
     */
    [[nodiscard]] static result<panel_io> make(idfxx::spi::master_bus& spi_bus, spi_config cfg);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a new panel I/O interface.
     *
     * Does not take ownership of @p i2c_bus. It is the caller's responsibility to ensure that
     * this panel_io does not outlive the bus.
     *
     * @param i2c_bus The I2C bus.
     * @param cfg     Panel I/O configuration.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit panel_io(idfxx::i2c::master_bus& i2c_bus, i2c_config cfg);
#endif

    /**
     * @brief Creates a new panel I/O interface.
     *
     * Does not take ownership of @p i2c_bus. It is the caller's responsibility to ensure that
     * this panel_io does not outlive the bus.
     *
     * @param i2c_bus The I2C bus.
     * @param cfg     Panel I/O configuration.
     *
     * @return The new panel_io, or an error.
     */
    [[nodiscard]] static result<panel_io> make(idfxx::i2c::master_bus& i2c_bus, i2c_config cfg);

    ~panel_io();

    panel_io(const panel_io&) = delete;
    panel_io& operator=(const panel_io&) = delete;
    panel_io(panel_io&& other) noexcept;
    panel_io& operator=(panel_io&& other) noexcept;

    /** @brief Returns the underlying ESP-IDF handle. */
    [[nodiscard]] esp_lcd_panel_io_handle_t idf_handle() const { return _handle; }

    /**
     * @brief Reports whether color data transfers continue after a write returns.
     *
     * Over SPI, color data is transferred in the background: a write returns
     * once the transfer is queued, while its source buffer is still being
     * read. Over I2C, the transfer completes before the write returns.
     *
     * Panel drivers use this to decide whether a draw must wait for queued
     * transfers before the caller's buffer may be reused.
     *
     * @return true if color data transfers continue in the background after a
     *         write returns (SPI), false if they complete first (I2C).
     */
    [[nodiscard]] bool queues_color_transfers() const noexcept {
        return _transport == transport::spi;
    }

private:
    enum class transport : uint8_t { spi, i2c };

    panel_io() = default;

    struct callback_state {
        color_transfer_done_callback on_color_transfer_done;
    };

    panel_io(
        esp_lcd_panel_io_handle_t handle,
        transport kind,
        std::unique_ptr<callback_state> callbacks
    );

    static bool on_color_transfer_done(
        esp_lcd_panel_io_handle_t handle,
        esp_lcd_panel_io_event_data_t* edata,
        void* user_ctx
    );

    esp_lcd_panel_io_handle_t _handle = nullptr;
    transport _transport = transport::spi;
    std::unique_ptr<callback_state> _callbacks; // heap-stable state for ESP-IDF callbacks
};

} // namespace idfxx

/** @} */ // end of idfxx_panel_io

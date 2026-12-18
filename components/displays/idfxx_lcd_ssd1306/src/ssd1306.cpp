// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/lcd/detail/panel_factory.hpp>
#include <idfxx/lcd/ssd1306>

#include <esp_idf_version.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_ssd1306.h>
#include <esp_log.h>
#include <utility>

namespace {

const char* TAG = "idfxx::lcd::ssd1306";

idfxx::result<esp_lcd_panel_handle_t>
make_handle(esp_lcd_panel_io_handle_t io_handle, const idfxx::lcd::ssd1306::config& cfg) {
    if (cfg.height != 64 && cfg.height != 32) {
        ESP_LOGD(TAG, "Field 'height' has an invalid value");
        return idfxx::error(idfxx::errc::invalid_arg);
    }

    // The driver copies this during panel creation, so a stack instance is fine.
    esp_lcd_panel_ssd1306_config_t ssd1306_config{
        .height = static_cast<uint8_t>(cfg.height),
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
        .contrast = 0, // overwritten by send_contrast() in make()
#endif
    };

    return idfxx::lcd::detail::make_panel_handle(
        esp_lcd_new_panel_ssd1306,
        io_handle,
        {
            .reset_gpio = cfg.reset_gpio,
            .bits_per_pixel = 1,
            .reset_active_level = cfg.reset_active_level,
            .vendor_config = &ssd1306_config,
        }
    );
}

// Sends the SSD1306 "Set Contrast Control" command (0x81).
idfxx::result<void> send_contrast(esp_lcd_panel_io_handle_t io_handle, uint8_t level) {
    return idfxx::wrap(esp_lcd_panel_io_tx_param(io_handle, 0x81, &level, 1));
}

} // namespace

namespace idfxx::lcd {

result<ssd1306> ssd1306::make(idfxx::panel_io& panel_io, ssd1306::config cfg) {
    auto queued_io = panel_io.queues_color_transfers() ? panel_io.idf_handle() : nullptr;
    return make_handle(panel_io.idf_handle(), cfg)
        .transform([&](auto handle) {
            return ssd1306{panel_io.idf_handle(), handle, cfg.height, queued_io};
        })
        .and_then([&](ssd1306 panel) -> result<ssd1306> {
            // On failure, `panel` is destroyed here, which deletes the panel handle.
            return send_contrast(panel._io_handle, cfg.contrast).transform([&] {
                return std::move(panel);
            });
        });
}

result<void> ssd1306::try_set_contrast(uint8_t level) {
    if (_io_handle == nullptr) {
        return error(errc::invalid_state);
    }
    return send_contrast(_io_handle, level);
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
ssd1306::ssd1306(idfxx::panel_io& panel_io, ssd1306::config cfg)
    : ssd1306(unwrap(make(panel_io, std::move(cfg)))) {}
#endif

ssd1306::ssd1306(ssd1306&& other) noexcept
    : panel(std::move(other))
    , _io_handle(std::exchange(other._io_handle, nullptr))
    , _handle(std::exchange(other._handle, nullptr)) {}

ssd1306& ssd1306::operator=(ssd1306&& other) noexcept {
    if (this != &other) {
        if (_handle != nullptr) {
            esp_lcd_panel_del(_handle);
        }

        panel::operator=(std::move(other));
        _io_handle = std::exchange(other._io_handle, nullptr);
        _handle = std::exchange(other._handle, nullptr);
    }
    return *this;
}

ssd1306::~ssd1306() {
    if (_handle != nullptr) {
        esp_lcd_panel_del(_handle);
    }
}

esp_lcd_panel_handle_t ssd1306::do_idf_handle() const {
    return _handle;
}

result<void> ssd1306::do_draw_bitmap(
    size_t x_start,
    size_t y_start,
    size_t x_end,
    size_t y_end,
    byte_view color_data
) {
    // The controller addresses whole 8-pixel pages along y. Swapping the axes
    // moves the pages to x. A region that splits a page would be addressed
    // incorrectly.
    const bool swapped = axes_swapped();
    const size_t page_start = swapped ? x_start : y_start;
    const size_t page_end = swapped ? x_end : y_end;
    if (page_start % 8 != 0 || page_end % 8 != 0) {
        return error(errc::invalid_arg);
    }
    return panel::do_draw_bitmap(x_start, y_start, x_end, y_end, color_data);
}

panel_io::i2c_config
ssd1306::i2c_io_config(uint16_t device_address, quanta::frequency::hertz scl_speed) noexcept {
    return {
        .device_address = device_address,
        .scl_speed = scl_speed,
        .control_phase_bytes = 1,
        .dc_bit_offset = 6,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
}

} // namespace idfxx::lcd

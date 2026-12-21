// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/epaper/gray4_framebuffer>
#include <idfxx/epaper/mono_framebuffer>
#include <idfxx/epaper/ssd1680>
#include <idfxx/sched>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <esp_lcd_panel_io.h>
#include <tuple>
#include <utility>

using namespace std::chrono_literals;

namespace idfxx::epaper {

namespace {

// The initialization and fast-refresh sequences follow the SSD1680 driver in
// Seeed Studio's Seeed_GFX2, used under the MIT License:
//
// Copyright (c) 2026 Seeed Studio
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

// SSD1680 command set (Solomon Systech SSD1680 datasheet).
constexpr uint8_t cmd_driver_output = 0x01;   // Driver output control (MUX, gate scan)
constexpr uint8_t cmd_gate_voltage = 0x03;    // Gate driving voltage (VGH)
constexpr uint8_t cmd_source_voltage = 0x04;  // Source driving voltage (VSH1/VSH2/VSL)
constexpr uint8_t cmd_deep_sleep = 0x10;      // Deep sleep mode
constexpr uint8_t cmd_data_entry = 0x11;      // Data entry mode (address increment direction)
constexpr uint8_t cmd_sw_reset = 0x12;        // Software reset
constexpr uint8_t cmd_temp_sensor = 0x18;     // Temperature sensor selection
constexpr uint8_t cmd_write_temp = 0x1A;      // Write temperature register
constexpr uint8_t cmd_master_activate = 0x20; // Execute the staged update sequence
constexpr uint8_t cmd_update_ctrl1 = 0x21;    // Display update control (RAM content options)
constexpr uint8_t cmd_update_ctrl2 = 0x22;    // Display update sequence selection
constexpr uint8_t cmd_write_ram = 0x24;       // Write RAM (new-image plane)
constexpr uint8_t cmd_write_ram_old = 0x26;   // Write RAM (old-image plane)
constexpr uint8_t cmd_write_vcom = 0x2C;      // VCOM voltage
constexpr uint8_t cmd_write_lut = 0x32;       // Write LUT register (waveform)
constexpr uint8_t cmd_border = 0x3C;          // Border waveform control
constexpr uint8_t cmd_end_option = 0x3F;      // LUT end option (EOPQ)
constexpr uint8_t cmd_analog_ctrl = 0x74;     // Set analog block control
constexpr uint8_t cmd_digital_ctrl = 0x7E;    // Set digital block control
constexpr uint8_t cmd_ram_x_range = 0x44;     // RAM x address start/end (bytes)
constexpr uint8_t cmd_ram_y_range = 0x45;     // RAM y address start/end (rows)
constexpr uint8_t cmd_ram_x_counter = 0x4E;   // RAM x address counter
constexpr uint8_t cmd_ram_y_counter = 0x4F;   // RAM y address counter
constexpr uint8_t cmd_nop = 0x7F;             // No operation

// Display update sequences (cmd_update_ctrl2 parameter).
constexpr uint8_t seq_full = 0xF7;     // load temp + LUT, display (mode 1)
constexpr uint8_t seq_partial = 0xFF;  // load temp + LUT, display (mode 2, differential)
constexpr uint8_t seq_load_lut = 0x91; // load LUT for the written temperature, no display
constexpr uint8_t seq_display = 0xC7;  // display with the currently loaded LUT

// Border waveform values. Normal refreshes use follow-LUT. During partial
// refreshes, the border is tied to VCOM (0x3C bits 7:6 = 10; HiZ would be
// 0xC0). No field then crosses the border, and the panel edge does not
// flicker.
constexpr uint8_t border_normal = 0x05;
constexpr uint8_t border_vcom = 0x80;

// Temperature-register value that selects an alternate OTP waveform bank,
// which holds a shortened "fast" full waveform. The value follows Seeed's
// recipe and can be tuned for each panel batch.
constexpr uint8_t temp_fast = 0x64;

// 4-level grayscale waveform for GDEY0213B74-class SSD1680 panels: the
// Good Display reference recipe. Each pixel's LUT row is selected by its
// two RAM bits as (0x26-plane << 1) | 0x24-plane: L0 white, L1 light gray,
// L2 dark gray, L3 black. Loaded with cmd_write_lut. The voltage registers below
// (_init_gray) belong to the same recipe. The table and the registers are
// from Adafruit_EPD, used under the MIT License:
//
// Copyright (c) 2025 limor fried
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
// clang-format off
constexpr std::array<uint8_t, 153> lut_gray4 = {
    // VS: voltage sequence per level (L0-L3), then VCOM (L4)
    0x40, 0x48, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // L0 white
    0x08, 0x48, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // L1 light gray
    0x02, 0x48, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // L2 dark gray
    0x20, 0x48, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // L3 black
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // L4 VCOM
    // TP/RP: phase timings per group
    0x0A, 0x19, 0x00, 0x03, 0x08, 0x00, 0x00,
    0x14, 0x01, 0x00, 0x14, 0x01, 0x00, 0x03,
    0x0A, 0x03, 0x00, 0x08, 0x19, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    // FR: frame rates per group
    0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x00, 0x00, 0x00,
};
// clang-format on

// Controller RAM limits (176 sources x 296 gates).
constexpr size_t max_width = 176;
constexpr size_t max_height = 296;

} // namespace

panel_io::spi_config
ssd1680::spi_io_config(gpio cs, gpio dc, quanta::frequency::hertz pclk) noexcept {
    return {
        .cs_gpio = cs,
        .dc_gpio = dc,
        .spi_mode = 0,
        .pclk_freq = pclk,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
}

result<ssd1680> ssd1680::make(idfxx::panel_io& panel_io, ssd1680::config cfg) {
    if (cfg.width == 0 || cfg.width > max_width || cfg.height == 0 || cfg.height > max_height) {
        return error(errc::invalid_arg);
    }
    if (auto r = configure_control_lines(cfg.busy_gpio, cfg.reset_gpio); !r) {
        return error(r.error());
    }

    const size_t stride = (cfg.width + 7) / 8;
    std::vector<uint8_t, dram_allocator<uint8_t>> shadow(stride * cfg.height, 0xFF);

    ssd1680 display(panel_io, cfg, std::move(shadow));
    // An update that started before an ESP32 reboot can still be running. End
    // it before any other step that can fail, because a failure puts the
    // controller to sleep.
    if (cfg.reset_gpio.is_connected()) {
        if (auto r = display.hardware_reset(); !r) {
            return error(r.error());
        }
    } else if (auto r = display.wait_busy(); !r) {
        return error(r.error());
    }
#ifdef CONFIG_ESP_EVENT_POST_FROM_ISR
    if (cfg.loop != nullptr) {
        if (auto r = display.enable_refresh_events(*cfg.loop); !r) {
            return error(r.error());
        }
    }
#endif
    if (auto r = display._init(); !r) {
        return error(r.error());
    }
    return display;
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
ssd1680::ssd1680(idfxx::panel_io& panel_io, ssd1680::config cfg)
    : ssd1680(unwrap(make(panel_io, cfg))) {}
#endif

ssd1680::ssd1680(ssd1680&& other) noexcept
    : panel(std::move(other))
    , _io_handle(std::exchange(other._io_handle, nullptr))
    , _mirror_x(other._mirror_x)
    , _mirror_y(other._mirror_y)
    , _pending(std::exchange(other._pending, pending::none))
    , _shadow(std::move(other._shadow)) {}

ssd1680& ssd1680::operator=(ssd1680&& other) noexcept {
    if (this != &other) {
        if (_io_handle != nullptr && !asleep()) {
            std::ignore = _settle();
            std::ignore = _cmd(cmd_deep_sleep, {0x01});
        }
        panel::operator=(std::move(other));
        _io_handle = std::exchange(other._io_handle, nullptr);
        _mirror_x = other._mirror_x;
        _mirror_y = other._mirror_y;
        _pending = std::exchange(other._pending, pending::none);
        _shadow = std::move(other._shadow);
    }
    return *this;
}

ssd1680::~ssd1680() {
    // Leaving the controller active degrades the glass. Put it into deep
    // sleep unless the caller already did. A refresh that is still running
    // finishes first, because deep sleep during a waveform also stresses the
    // glass.
    if (_io_handle != nullptr && !asleep()) {
        std::ignore = _settle();
        std::ignore = _cmd(cmd_deep_sleep, {0x01});
    }
}

// =============================================================================
// epaper::panel hooks
// =============================================================================

result<void> ssd1680::do_write(
    const mono_framebuffer& fb,
    size_t row_start,
    size_t row_end,
    size_t x,
    size_t y
) {
    if (_io_handle == nullptr) {
        return error(errc::invalid_state);
    }
    const size_t stride = fb.stride_bytes();
    const size_t rows = row_end - row_start;
    if (auto r = _set_ram_window({x, y + row_start, fb.width(), rows}); !r) {
        return r;
    }
    // The RAM window auto-wraps the x address at its end, so the whole band
    // is sent in one transfer (esp_lcd splits it at the SPI transfer limit).
    if (auto r = _stream(cmd_write_ram, fb.data().subspan(row_start * stride, rows * stride)); !r) {
        return r;
    }
    // Copy the bytes into the shadow frame, so that the old-image plane can
    // be updated after the next refresh.
    for (size_t row = row_start; row < row_end; ++row) {
        std::memcpy(_shadow.data() + (y + row) * _stride() + x / 8, fb.row(row).data(), stride);
    }
    return _drain();
}

result<void> ssd1680::do_write(
    const gray4_framebuffer& fb,
    size_t row_start,
    size_t row_end,
    size_t x,
    size_t y
) {
    if (_io_handle == nullptr) {
        return error(errc::invalid_state);
    }
    const size_t stride = fb.stride_bytes();
    const size_t rows = row_end - row_start;
    // The two gray planes are sent to the controller's two RAM planes. Bit 0
    // of each pixel's level goes to the new-image plane (0x24). Bit 1 goes to
    // the old-image plane (0x26). lut_gray4 selects each pixel's row as
    // (0x26 << 1) | 0x24, which then equals the gray level.
    return _write_planes(
        {x, y + row_start, fb.width(), rows},
        fb.plane(0).subspan(row_start * stride, rows * stride),
        fb.plane(1).subspan(row_start * stride, rows * stride)
    );
}

result<void> ssd1680::do_clear() {
    if (_io_handle == nullptr) {
        return error(errc::invalid_state);
    }
    if (color_mode() == color_mode::gray4) {
        // Gray level 0 (white) has both plane bits clear. Use the shadow
        // frame as an all-zero source, because it is unused in gray4 mode.
        // Then restore it to all white, which mono mode requires.
        std::ranges::fill(_shadow, 0x00);
        auto r = _write_planes({0, 0, width(), height()}, _shadow, _shadow);
        std::ranges::fill(_shadow, 0xFF);
        return r;
    }
    // Write white into both planes and into the shadow frame, so that later
    // non-partial refreshes re-send the blank image.
    std::ranges::fill(_shadow, 0xFF);
    return _write_planes({0, 0, width(), height()}, _shadow, _shadow);
}

result<void> ssd1680::do_restore_baseline(const mono_framebuffer& fb) {
    if (_io_handle == nullptr) {
        return error(errc::invalid_state);
    }
    // The frame on the glass becomes the shadow frame. It is then written to
    // both RAM planes. A partial refresh diffs the new-image plane against
    // the old-image plane. Identical planes also avoid the plane swap
    // described in do_refresh. Afterward, _settle keeps the old-image plane
    // current from the shadow frame. The shadow frame is updated first and
    // is also the (DRAM) transfer source. A later full refresh therefore
    // re-sends the intended frame even if this upload fails. The framebuffer
    // is panel-sized, so its stride matches _stride().
    std::ranges::copy(fb.data(), _shadow.begin());
    return _write_planes({0, 0, width(), height()}, _shadow, _shadow);
}

result<void> ssd1680::do_refresh(refresh_mode mode) {
    if (_io_handle == nullptr) {
        return error(errc::invalid_state);
    }
    if (color_mode() == color_mode::gray4) {
        // The grayscale LUT was loaded by _init_gray. Display without
        // reloading it.
        if (auto r = _cmd(cmd_update_ctrl2, {seq_display}); !r) {
            return r;
        }
        if (auto r = _cmd(cmd_master_activate); !r) {
            return r;
        }
        _pending = pending::wait;
        // Give the controller time to assert BUSY before anything reads it.
        idfxx::delay(10ms);
        return {};
    }

    // Each differential (mode-2) update swaps the controller's two RAM
    // planes. It swaps which physical plane the write commands address and
    // which plane a mode-1 update displays. A full or fast refresh issued
    // after partial refreshes would then display a stale frame. Re-send the
    // shadow frame to both planes first, so that the update sequence
    // displays the current image regardless of which plane it reads.
    if (mode != refresh_mode::partial) {
        if (auto r = _write_planes({0, 0, width(), height()}, _shadow, _shadow); !r) {
            return r;
        }
    }

    switch (mode) {
    case refresh_mode::full:
        if (auto r = _cmd(cmd_border, {border_normal}); !r) {
            return r;
        }
        if (auto r = _cmd(cmd_update_ctrl2, {seq_full}); !r) {
            return r;
        }
        break;
    case refresh_mode::fast:
        // Load the LUT for a forced high temperature, which is a shortened
        // waveform, then display with it. The forced value can be tuned.
        // Validate it on hardware. The next full refresh reloads the sensor
        // temperature, which undoes the override.
        if (auto r = _cmd(cmd_border, {border_normal}); !r) {
            return r;
        }
        if (auto r = _cmd(cmd_write_temp, {temp_fast, 0x00}); !r) {
            return r;
        }
        if (auto r = _cmd(cmd_update_ctrl2, {seq_load_lut}); !r) {
            return r;
        }
        if (auto r = _cmd(cmd_master_activate); !r) {
            return r;
        }
        if (auto r = wait_busy(); !r) {
            return r;
        }
        if (auto r = _cmd(cmd_update_ctrl2, {seq_display}); !r) {
            return r;
        }
        break;
    case refresh_mode::partial:
        // A VCOM-tied border keeps the panel edge from flickering on
        // differential updates.
        if (auto r = _cmd(cmd_border, {border_vcom}); !r) {
            return r;
        }
        if (auto r = _cmd(cmd_update_ctrl2, {seq_partial}); !r) {
            return r;
        }
        break;
    }
    if (auto r = _cmd(cmd_master_activate); !r) {
        return r;
    }
    // Give the controller time to assert BUSY before anything reads it.
    // Then return while the glass is still updating. _settle (called through
    // do_wait) waits for BUSY and re-arms the old-image plane before the next
    // controller command.
    _pending = pending::wait_sync;
    idfxx::delay(10ms);
    return {};
}

bool ssd1680::do_supports(enum color_mode mode) const noexcept {
    return mode == color_mode::gray4;
}

bool ssd1680::do_supports(refresh_mode mode) const noexcept {
    // The grayscale LUT has no fast or differential variant.
    return color_mode() != color_mode::gray4 || mode == refresh_mode::full;
}

result<void> ssd1680::do_set_color_mode(enum color_mode mode) {
    if (_io_handle == nullptr) {
        return error(errc::invalid_state);
    }
    if (mode == color_mode::gray4) {
        // Hardware-reset first (when possible), so that the grayscale init
        // starts from a clean controller state. Earlier refreshes can leave a
        // forced temperature or partial-mode settings in the controller.
        if (reset_gpio().is_connected()) {
            if (auto r = hardware_reset(); !r) {
                return r;
            }
        }
        return _init_gray();
    }
    // Back to monochrome. Re-run the full initialization, so that the next
    // full refresh reloads the normal waveform. Reset the shadow frame to
    // the all-white state that a new frame is composed against.
    if (auto r = _init(); !r) {
        return r;
    }
    std::ranges::fill(_shadow, 0xFF);
    return {};
}

result<void> ssd1680::do_sleep() {
    if (_io_handle == nullptr) {
        return error(errc::invalid_state);
    }
    if (auto r = _cmd(cmd_deep_sleep, {0x01}); !r) {
        return r;
    }
    // BUSY is not meaningful while entering deep sleep. Give the controller
    // time to power down.
    idfxx::delay(100ms);
    return {};
}

result<void> ssd1680::do_wake() {
    if (_io_handle == nullptr) {
        return error(errc::invalid_state);
    }
    if (auto r = hardware_reset(); !r) {
        // A failed reset leaves the controller as it was, so any pending
        // work still applies.
        return r;
    }
    // The reset discarded any update that do_refresh left running.
    _pending = pending::none;
    if (color_mode() == color_mode::gray4) {
        return _init_gray();
    }
    return _init();
}

result<void> ssd1680::do_wait(std::optional<std::chrono::milliseconds> timeout) {
    if (_io_handle == nullptr) {
        return error(errc::invalid_state);
    }
    if (_pending == pending::none) {
        return wait_busy(timeout);
    }
    return _settle(timeout);
}

// =============================================================================
// Command sequencing
// =============================================================================

result<void> ssd1680::_cmd(uint8_t cmd) {
    return wrap(esp_lcd_panel_io_tx_param(_io_handle, cmd, nullptr, 0));
}

result<void> ssd1680::_cmd(uint8_t cmd, std::initializer_list<uint8_t> params) {
    return wrap(esp_lcd_panel_io_tx_param(_io_handle, cmd, params.begin(), params.size()));
}

result<void> ssd1680::_cmd(uint8_t cmd, std::span<const uint8_t> params) {
    return wrap(esp_lcd_panel_io_tx_param(_io_handle, cmd, params.data(), params.size()));
}

result<void> ssd1680::_stream(uint8_t cmd, std::span<const uint8_t> data) {
    auto r = wrap(esp_lcd_panel_io_tx_color(_io_handle, cmd, data.data(), data.size()));
    if (!r) {
        // A failed call can leave earlier transfers queued and still reading
        // their data. Wait for them, so the caller may return and release
        // the data.
        std::ignore = _drain();
    }
    return r;
}

result<void> ssd1680::_drain() {
    // tx_param waits for all queued color transfers to finish, so a NOP
    // guarantees the caller's buffer is no longer referenced by DMA.
    return _cmd(cmd_nop);
}

result<void> ssd1680::_init_scan() {
    // Scan configuration shared by both init paths: software reset, gate
    // MUX for the panel height, and the address increment direction.
    // Mirroring an axis changes its direction to decrement. _set_ram_window
    // programs a reflected window to match.
    if (auto r = _cmd(cmd_sw_reset); !r) {
        return r;
    }
    if (auto r = wait_busy(); !r) {
        return r;
    }
    const auto mux = static_cast<uint16_t>(height() - 1);
    if (auto r = _cmd(
            cmd_driver_output,
            {static_cast<uint8_t>(mux & 0xFF), static_cast<uint8_t>(mux >> 8), 0x00}
        );
        !r) {
        return r;
    }
    uint8_t entry = 0x03;
    if (_mirror_x) {
        entry &= static_cast<uint8_t>(~0x01);
    }
    if (_mirror_y) {
        entry &= static_cast<uint8_t>(~0x02);
    }
    return _cmd(cmd_data_entry, {entry});
}

result<void> ssd1680::_init() {
    if (auto r = _init_scan(); !r) {
        return r;
    }
    if (auto r = _cmd(cmd_border, {border_normal}); !r) {
        return r;
    }
    if (auto r = _cmd(cmd_temp_sensor, {0x80}); !r) { // internal sensor
        return r;
    }
    if (auto r = _set_ram_window({0, 0, width(), height()}); !r) {
        return r;
    }
    return wait_busy();
}

result<void> ssd1680::_init_gray() {
    // Grayscale needs an explicitly written waveform, because the OTP banks
    // only hold black/white waveforms. Run a full re-init with the reference
    // analog settings, then load lut_gray4. The next refresh displays with
    // the loaded LUT (seq_display) instead of reloading from OTP.
    if (auto r = _init_scan(); !r) {
        return r;
    }
    if (auto r = _cmd(cmd_analog_ctrl, {0x54}); !r) {
        return r;
    }
    if (auto r = _cmd(cmd_digital_ctrl, {0x3B}); !r) {
        return r;
    }
    if (auto r = _cmd(cmd_border, {0x00}); !r) { // border follows LUT VS L0 (white)
        return r;
    }
    if (auto r = _cmd(cmd_write_vcom, {0x1C}); !r) {
        return r;
    }
    if (auto r = _cmd(cmd_end_option, {0x22}); !r) {
        return r;
    }
    if (auto r = _cmd(cmd_gate_voltage, {0x17}); !r) {
        return r;
    }
    if (auto r = _cmd(cmd_source_voltage, {0x41, 0x00, 0x32}); !r) {
        return r;
    }
    if (auto r = _cmd(cmd_update_ctrl1, {0x00, 0x80}); !r) {
        return r;
    }
    if (auto r = _cmd(cmd_write_lut, lut_gray4); !r) {
        return r;
    }
    // Set both RAM planes to a known all-white state, so that pixels outside
    // any later written region refresh cleanly. The shadow frame is unused
    // in gray mode and is refilled on the switch back to mono. It is used as
    // the blank buffer, so no new allocation is needed.
    std::ranges::fill(_shadow, 0x00);
    return _write_planes({0, 0, width(), height()}, _shadow, _shadow);
}

result<void> ssd1680::_set_ram_window(region r) {
    size_t x_start = r.x / 8;
    size_t x_end = x_start + (r.width + 7) / 8 - 1;
    size_t y_start = r.y;
    size_t y_end = r.y + r.height - 1;
    // Mirroring pairs address decrement with a reflected window, so the
    // start address is the mirrored position of the region's first byte.
    if (_mirror_x) {
        x_start = _stride() - 1 - x_start;
        x_end = _stride() - 1 - x_end;
    }
    if (_mirror_y) {
        y_start = height() - 1 - y_start;
        y_end = height() - 1 - y_end;
    }
    if (auto e =
            _cmd(cmd_ram_x_range, {static_cast<uint8_t>(x_start), static_cast<uint8_t>(x_end)});
        !e) {
        return e;
    }
    if (auto e = _cmd(
            cmd_ram_y_range,
            {static_cast<uint8_t>(y_start & 0xFF),
             static_cast<uint8_t>(y_start >> 8),
             static_cast<uint8_t>(y_end & 0xFF),
             static_cast<uint8_t>(y_end >> 8)}
        );
        !e) {
        return e;
    }
    if (auto e = _cmd(cmd_ram_x_counter, {static_cast<uint8_t>(x_start)}); !e) {
        return e;
    }
    return _cmd(
        cmd_ram_y_counter,
        {static_cast<uint8_t>(y_start & 0xFF), static_cast<uint8_t>(y_start >> 8)}
    );
}

result<void> ssd1680::_write_planes(
    region window,
    std::span<const uint8_t> new_plane,
    std::span<const uint8_t> old_plane
) {
    if (auto r = _set_ram_window(window); !r) {
        return r;
    }
    if (auto r = _stream(cmd_write_ram, new_plane); !r) {
        return r;
    }
    if (auto r = _set_ram_window(window); !r) { // rewind the address counters
        return r;
    }
    if (auto r = _stream(cmd_write_ram_old, old_plane); !r) {
        return r;
    }
    return _drain();
}

result<void> ssd1680::_sync_old_plane() {
    // Re-send the frame just displayed to the old-image plane, so that the
    // next partial refresh diffs against what is actually on the glass.
    if (auto r = _set_ram_window({0, 0, width(), height()}); !r) {
        return r;
    }
    if (auto r = _stream(cmd_write_ram_old, _shadow); !r) {
        return r;
    }
    return _drain();
}

result<void> ssd1680::_settle(std::optional<std::chrono::milliseconds> timeout) {
    // Completes the update that do_refresh left running. It waits for BUSY to
    // release. After a monochrome refresh (any mode, not gray4), it then
    // re-arms the old-image plane.
    // The base class calls this (through do_wait) before every controller
    // hook. A running refresh therefore delays the *next* operation instead
    // of blocking the caller of refresh. The destructor and move-assignment
    // call it directly. On failure, the work stays pending for the next
    // attempt. After a timeout, the wait repeats. After a failed re-arm, the
    // controller is idle, so only the re-arm does any work on the next attempt.
    if (_pending == pending::none) {
        return {};
    }
    if (auto r = wait_busy(timeout); !r) {
        return r;
    }
    if (_pending == pending::wait_sync) {
        if (auto r = _sync_old_plane(); !r) {
            return r;
        }
    }
    _pending = pending::none;
    return {};
}

} // namespace idfxx::epaper

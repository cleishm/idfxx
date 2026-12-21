// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/epaper/color6_framebuffer>
#include <idfxx/epaper/color>
#include <idfxx/epaper/el133uf1>
#include <idfxx/epaper/mono_framebuffer>
#include <idfxx/sched>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <esp_log.h>
#include <mutex>
#include <tuple>
#include <utility>

using namespace std::chrono_literals;

namespace idfxx::epaper {

namespace {

// EL133UF1 command set. The controller IC is unpublished. The commands
// follow UltraChip's command family (cf. UC8179).
//
// The initialization sequence and register values (_init) are from the
// T133A01 driver in Seeed Studio's Seeed_GFX2 (the T133A01 module is built on
// this glass), used under the MIT License:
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
constexpr uint8_t cmd_panel_setting = 0x00; // Panel setting
constexpr uint8_t cmd_power_setting = 0x01; // Power setting (gate/source voltages)
constexpr uint8_t cmd_power_off = 0x02;     // Power off the drive rails
constexpr uint8_t cmd_power_on = 0x04;      // Power on the drive rails
constexpr uint8_t cmd_booster_neg = 0x05;   // Booster soft start (negative rail)
constexpr uint8_t cmd_booster_pos = 0x06;   // Booster soft start (positive rail)
constexpr uint8_t cmd_deep_sleep = 0x07;    // Deep sleep (parameter 0xA5)
constexpr uint8_t cmd_data_start = 0x10;    // Write image data (4 bpp)
constexpr uint8_t cmd_refresh = 0x12;       // Display refresh
constexpr uint8_t cmd_pll = 0x30;           // PLL control (frame rate)
constexpr uint8_t pll_full = 0x08;          // cmd_pll: the reference frame clock
constexpr uint8_t cmd_vcom_interval = 0x50; // VCOM and data interval (border)
constexpr uint8_t cmd_tcon = 0x60;          // TCON (gate/source non-overlap)
constexpr uint8_t cmd_resolution = 0x61;    // Resolution setting
constexpr uint8_t cmd_reg_0x74 = 0x74;      // Vendor: analog block trims
constexpr uint8_t cmd_reg_0x86 = 0x86;      // Vendor: unknown
constexpr uint8_t cmd_reg_0xa5 = 0xA5;      // Vendor: DC/DC settings
constexpr uint8_t cmd_reg_0xb0 = 0xB0;      // Vendor: unknown
constexpr uint8_t cmd_reg_0xb1 = 0xB1;      // Vendor: unknown
constexpr uint8_t cmd_reg_0xb6 = 0xB6;      // Vendor: unknown
constexpr uint8_t cmd_reg_0xb7 = 0xB7;      // Vendor: unknown
constexpr uint8_t cmd_cascade = 0xE0;       // Cascade setting
constexpr uint8_t cmd_power_saving = 0xE3;  // Power saving
constexpr uint8_t cmd_reg_0xf0 = 0xF0;      // Vendor: unknown
constexpr uint8_t cmd_read_id = 0xF2;       // Vendor: read controller ID (3 bytes)

// cmd_pll parameter (frame clock) for a fast refresh at the given quality.
constexpr uint8_t pll_value(el133uf1::fast_quality quality) noexcept {
    switch (quality) {
    case el133uf1::fast_quality::high:
        return 0x04;
    case el133uf1::fast_quality::medium:
        return 0x05;
    case el133uf1::fast_quality::low:
        return 0x06;
    case el133uf1::fast_quality::draft:
        return 0x07;
    }
    return 0x04;
}

// Holds a variable at a value for the guard's lifetime. Restores the previous
// value on scope exit, including an exit by exception.
template<typename T>
class scoped_value {
public:
    scoped_value(T& var, T value)
        : _var(var)
        , _saved(std::exchange(var, value)) {}
    ~scoped_value() { _var = _saved; }

    scoped_value(const scoped_value&) = delete;
    scoped_value& operator=(const scoped_value&) = delete;

private:
    T& _var;
    T _saved;
};

// First ID byte that an answering controller returns. An unselected or
// unresponsive controller leaves MISO idle, which never reads as this value.
constexpr uint8_t id_present = 0x01;

// Six-color codes for the two pixels of a byte.
constexpr uint8_t pair_white = 0x11;
constexpr uint8_t code_black = std::to_underlying(color6::black);
constexpr uint8_t code_white = std::to_underlying(color6::white);

// Shadow-frame geometry: each controller drives half of every row.
constexpr size_t chip_width = el133uf1::native_width / 2; // 600 pixels
constexpr size_t plane_stride = chip_width / 2;           // 300 bytes
constexpr size_t plane_bytes = plane_stride * el133uf1::native_height;
constexpr size_t shadow_bytes = 2 * plane_bytes; // 960,000

// Expansion of a 1-bpp source byte (MSB = leftmost pixel; set = paper) into
// the 4 shadow bytes of its 8 pixels, two per byte with the left pixel in
// the high nibble.
constexpr auto mono_expansion = [] {
    std::array<std::array<uint8_t, 4>, 256> table{};
    for (size_t b = 0; b < table.size(); ++b) {
        for (size_t pair = 0; pair < 4; ++pair) {
            const auto code = [&](size_t bit) {
                return (b & (0x80u >> bit)) ? code_white : code_black;
            };
            table[b][pair] = static_cast<uint8_t>((code(2 * pair) << 4) | code(2 * pair + 1));
        }
    }
    return table;
}();

// Vendor timing: the controllers need a short pause after every register
// write during initialization.
constexpr auto init_settle = 10ms;

// Largest transmit staged through the driver's DMA buffer.
constexpr size_t max_chunk_bytes = 4096;

// Register reads need a slower clock than writes (a read cycle of at least
// 150 ns, i.e. at most 6.67 MHz).
constexpr quanta::frequency::hertz read_clock{4'000'000};

constexpr const char* TAG = "idfxx::el133uf1";

// Holds the chip-select line(s) of a transfer low (selected) for its
// lifetime. Releases them high on every exit path. Declared after the
// device lock, so that chip select is released before the bus is.
class chip_select {
public:
    explicit chip_select(gpio first, gpio second) noexcept
        : _first(first)
        , _second(second) {
        _first.set_level(gpio::level::low);
        if (_second.is_connected()) {
            _second.set_level(gpio::level::low);
        }
    }

    ~chip_select() {
        _first.set_level(gpio::level::high);
        if (_second.is_connected()) {
            _second.set_level(gpio::level::high);
        }
    }

    chip_select(const chip_select&) = delete;
    chip_select& operator=(const chip_select&) = delete;

private:
    gpio _first;
    gpio _second;
};

// Configures a chip-select line as an output, idling high (deselected).
// The level is latched before the output is enabled, so the line never
// glitches low.
result<void> configure_cs(gpio cs) {
    cs.set_level(gpio::level::high);
    return cs.try_set_direction(gpio::mode::output);
}

} // namespace

result<el133uf1> el133uf1::make(spi::master_bus& bus, el133uf1::config cfg) {
    if (!cfg.master_cs_gpio->is_connected() || !cfg.slave_cs_gpio->is_connected() ||
        !cfg.dc_gpio->is_connected()) {
        return error(errc::invalid_arg);
    }
    if (cfg.master_cs_gpio == cfg.slave_cs_gpio) {
        return error(errc::invalid_arg);
    }
    if (auto r = configure_control_lines(cfg.busy_gpio, cfg.reset_gpio); !r) {
        return error(r.error());
    }
    if (auto r = configure_cs(cfg.master_cs_gpio); !r) {
        return error(r.error());
    }
    if (auto r = configure_cs(cfg.slave_cs_gpio); !r) {
        return error(r.error());
    }
    gpio dc = cfg.dc_gpio;
    dc.set_level(gpio::level::low);
    if (auto r = dc.try_set_direction(gpio::mode::output); !r) {
        return error(r.error());
    }

    // The driver drives both chip selects itself, so the device has none.
    // Half-duplex: a register read's reply follows its command byte.
    auto device = spi::master_device::make(
        bus,
        {
            .mode = 0,
            .clock_speed = cfg.pclk,
            .cs = gpio::nc(),
            .flags = spi::device_flags::halfduplex,
            .queue_size = 1,
        }
    );
    if (!device) {
        return error(device.error());
    }

    el133uf1 display(std::move(*device), cfg);
    // MALLOC_CAP_DMA memory is always internal RAM. Allocation failure
    // follows the project's OOM policy (bad_alloc / abort).
    display._chunk.resize(std::min(max_chunk_bytes, bus.max_transaction_length()));
    // The shadow starts as blank paper, matching what a fresh
    // color6_framebuffer holds. PSRAM is a hard requirement.
    display._shadow.assign(shadow_bytes, pair_white);
    // From here on, a failure destroys the display, and its destructor sends
    // commands through _chunk. No step that can fail may come before the
    // allocations. An update that started before an ESP32 reboot can still be
    // running, so end it first: the destructor puts the controllers to sleep.
    if (cfg.reset_gpio.is_connected()) {
        // The vendor reset timing is longer than the base's default pulse.
        if (auto r = display.hardware_reset(20ms); !r) {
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
    if (auto r = display._confirm_presence(); !r) {
        return error(r.error());
    }
    if (auto r = display._init(); !r) {
        return error(r.error());
    }
    // The panel's native format is six-color. The base starts in mono.
    if (auto r = display.try_set_color_mode(color_mode::color6); !r) {
        return error(r.error());
    }
    return display;
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
el133uf1::el133uf1(spi::master_bus& bus, el133uf1::config cfg)
    : el133uf1(unwrap(make(bus, cfg))) {}
#endif

el133uf1::el133uf1(el133uf1&& other) noexcept
    : panel(std::move(other))
    , _device(std::move(other._device))
    , _master_cs(other._master_cs)
    , _slave_cs(other._slave_cs)
    , _dc(other._dc)
    , _check_presence(other._check_presence)
    , _fast_quality(other._fast_quality)
    , _chunk(std::move(other._chunk))
    , _pending(std::exchange(other._pending, pending::none))
    , _shadow(std::move(other._shadow)) {}

el133uf1& el133uf1::operator=(el133uf1&& other) noexcept {
    if (this != &other) {
        if (!_moved_from() && !asleep()) {
            std::ignore = _settle();
            std::ignore = _enter_deep_sleep();
        }
        panel::operator=(std::move(other));
        _device = std::move(other._device);
        _master_cs = other._master_cs;
        _slave_cs = other._slave_cs;
        _dc = other._dc;
        _check_presence = other._check_presence;
        _fast_quality = other._fast_quality;
        _chunk = std::move(other._chunk);
        _pending = std::exchange(other._pending, pending::none);
        _shadow = std::move(other._shadow);
    }
    return *this;
}

el133uf1::~el133uf1() {
    // Leaving the controllers powered degrades the glass, so power them off
    // and put them in deep sleep, unless the caller already did. A refresh
    // that is still running finishes first, because powering off during a
    // waveform also stresses the glass.
    if (!_moved_from() && !asleep()) {
        std::ignore = _settle();
        std::ignore = _enter_deep_sleep();
    }
}

// =============================================================================
// epaper::panel hooks
// =============================================================================

result<void> el133uf1::do_write(
    const mono_framebuffer& fb,
    size_t row_start,
    size_t row_end,
    size_t x,
    size_t y
) {
    if (_moved_from()) {
        return error(errc::invalid_state);
    }
    if (auto r = _settle_if_finished(); !r) {
        return r;
    }
    // Expand 1-bpp ink/paper into the shadow's six-color nibbles: ink is
    // black, paper is white. The destination column is a multiple of 8, so
    // each source byte expands to 4 consecutive shadow bytes. The plane
    // split (byte 300) is a multiple of 4, so those bytes never straddle it.
    // An odd-width framebuffer's last pixel shares its byte with a
    // neighbor outside the band. That neighbor is preserved.
    const size_t width = fb.width();
    const size_t whole = width / 8; // full source bytes per row
    const size_t rem = width % 8;   // pixels in a trailing partial byte
    const size_t x0 = x / 2;        // first panel byte
    // Source bytes before this index go to plane 0, and the rest to plane 1.
    const size_t split = x0 < plane_stride ? (plane_stride - x0) / 4 : 0;
    for (size_t r = row_start; r < row_end; ++r) {
        const auto src = fb.row(r);
        const size_t dst_y = y + r;
        // Destination of source byte i: dst0 + 4 * i below split, else
        // dst1 + 4 * (i - split).
        uint8_t* const dst0 = _shadow_byte(x, dst_y);
        uint8_t* const dst1 = _shadow_byte(std::max(x0, plane_stride) * 2, dst_y);
        const auto dst_at = [&](size_t i) {
            return i < split ? dst0 + 4 * i : dst1 + 4 * (i - split);
        };
        for (size_t i = 0; i < whole; ++i) {
            std::ranges::copy(mono_expansion[src[i]], dst_at(i));
        }
        if (rem != 0) {
            const auto& codes = mono_expansion[src[whole]];
            uint8_t* const dst = dst_at(whole);
            std::copy_n(codes.begin(), rem / 2, dst);
            if (rem % 2 != 0) {
                dst[rem / 2] =
                    static_cast<uint8_t>((codes[rem / 2] & 0xF0) | (dst[rem / 2] & 0x0F));
            }
        }
    }
    return {};
}

result<void> el133uf1::do_write(
    const color6_framebuffer& fb,
    size_t row_start,
    size_t row_end,
    size_t x,
    size_t y
) {
    if (_moved_from()) {
        return error(errc::invalid_state);
    }
    if (auto r = _settle_if_finished(); !r) {
        return r;
    }
    // The framebuffer's nibble packing matches the shadow's, and x is even,
    // so each row is a byte copy, split at the master/slave boundary (byte
    // 300 of the panel row). An odd-width framebuffer's last byte holds a
    // padding nibble that must not overwrite the neighboring pixel.
    const size_t width = fb.width();
    const size_t whole = width / 2;   // full bytes per row
    const bool tail = width % 2 != 0; // trailing single pixel
    const size_t x0 = x / 2;          // first panel byte
    for (size_t r = row_start; r < row_end; ++r) {
        const auto src = fb.row(r);
        const size_t dst_y = y + r;
        // Bytes [x0, x0 + whole) split between plane 0 (< plane_stride) and
        // plane 1 (>= plane_stride).
        const size_t first_end = std::min(x0 + whole, plane_stride);
        if (x0 < first_end) {
            std::memcpy(_shadow_byte(x, dst_y), src.data(), first_end - x0);
        }
        if (x0 + whole > plane_stride) {
            const size_t start = std::max(x0, plane_stride);
            std::memcpy(
                _shadow_byte(start * 2, dst_y), src.data() + (start - x0), x0 + whole - start
            );
        }
        if (tail) {
            uint8_t& dst = *_shadow_byte(x + width - 1, dst_y);
            dst = static_cast<uint8_t>((src[whole] & 0xF0) | (dst & 0x0F));
        }
    }
    return {};
}

result<void> el133uf1::do_clear() {
    if (_moved_from()) {
        return error(errc::invalid_state);
    }
    if (auto r = _settle_if_finished(); !r) {
        return r;
    }
    // White in both supported color modes is the same nibble code.
    std::ranges::fill(_shadow, pair_white);
    return {};
}

result<void> el133uf1::try_refresh(fast_quality quality) {
    // do_refresh reads _fast_quality while the refresh starts.
    const scoped_value guard(_fast_quality, quality);
    return panel::try_refresh(refresh_mode::fast);
}

result<idfxx::future<void>> el133uf1::try_start_refresh(fast_quality quality) {
    const scoped_value guard(_fast_quality, quality);
    return panel::try_start_refresh(refresh_mode::fast);
}

result<void> el133uf1::do_refresh(refresh_mode mode) {
    if (_moved_from()) {
        return error(errc::invalid_state);
    }
    if (auto r = _upload(); !r) {
        return r;
    }
    // A fast refresh runs the same waveform on a faster frame clock. Set on
    // every refresh, since the controllers keep it until the next init.
    const uint8_t clock = mode == refresh_mode::fast ? pll_value(_fast_quality) : pll_full;
    if (auto r = _cmd(target::both, cmd_pll, {clock}); !r) {
        return r;
    }
    if (auto r = _cmd(target::both, cmd_power_on); !r) {
        return r;
    }
    // The rails are up. From here on, _settle must power them off even if a
    // later step fails.
    _pending = pending::power_off;
    if (auto r = wait_busy(); !r) {
        return r;
    }
    idfxx::delay(30ms);
    // The refresh parameter is undocumented. 0x00 follows E Ink's reference
    // sequence (Good Display's demo sends 0x01).
    if (auto r = _cmd(target::both, cmd_refresh, {0x00}); !r) {
        return r;
    }
    // Give the controllers time to assert BUSY before anything polls it.
    // Then return while the glass is still updating. The base class calls
    // do_wait before the next controller command, and _settle (through
    // do_wait) powers the rails off when the update finishes. A write or
    // clear in the meantime does not wait (see do_has_shadow_frame), but powers
    // the rails off if the update has finished.
    idfxx::delay(10ms);
    return {};
}

bool el133uf1::do_supports(enum color_mode mode) const noexcept {
    return mode == color_mode::color6;
}

bool el133uf1::do_supports(refresh_mode mode) const noexcept {
    // The glass has a single waveform, which runs at the full or the fast
    // frame clock. It has no differential (partial) mode.
    return mode == refresh_mode::full || mode == refresh_mode::fast;
}

result<void> el133uf1::do_set_color_mode(enum color_mode mode) {
    (void)mode;
    if (_moved_from()) {
        return error(errc::invalid_state);
    }
    // Both supported modes share the six-color upload format. The mode only
    // selects how framebuffers are expanded into the shadow, so nothing
    // changes on the controllers.
    return {};
}

result<void> el133uf1::do_sleep() {
    if (_moved_from()) {
        return error(errc::invalid_state);
    }
    return _enter_deep_sleep();
}

result<void> el133uf1::do_wake() {
    if (_moved_from()) {
        return error(errc::invalid_state);
    }
    // The vendor reset timing is longer than the base's default pulse.
    if (auto r = hardware_reset(20ms); !r) {
        // A failed reset leaves the controllers as they were, so any
        // pending power-off still applies.
        return r;
    }
    // The reset discarded any update that do_refresh left running. The
    // shadow frame is kept, and the next refresh uploads it again.
    _pending = pending::none;
    if (auto r = _confirm_presence(); !r) {
        return r;
    }
    return _init();
}

result<void> el133uf1::do_wait(std::optional<std::chrono::milliseconds> timeout) {
    if (_moved_from()) {
        return error(errc::invalid_state);
    }
    if (_pending == pending::none) {
        return wait_busy(timeout);
    }
    return _settle(timeout);
}

bool el133uf1::do_has_shadow_frame() const noexcept {
    // Writes and clears change only the PSRAM shadow. do_refresh uploads it
    // before the update starts, and nothing reads it during the update.
    return true;
}

// =============================================================================
// Command sequencing
// =============================================================================

result<void> el133uf1::_cmd(target to, uint8_t cmd) {
    return _cmd(to, cmd, {});
}

result<void> el133uf1::_cmd(target to, uint8_t cmd, std::initializer_list<uint8_t> params) {
    // Every addressed controller stays selected for the whole sequence, as
    // the vendor drivers send commands addressed to both.
    const gpio first = to == target::slave ? _slave_cs : _master_cs;
    const gpio second = to == target::both ? _slave_cs : gpio::nc();
    std::lock_guard lock(_device);
    const chip_select selected(first, second);
    _dc.set_level(gpio::level::low);
    if (auto r = _send({&cmd, 1}); !r) {
        return r;
    }
    if (params.size() != 0) {
        _dc.set_level(gpio::level::high);
        if (auto r = _send({params.begin(), params.size()}); !r) {
            return r;
        }
    }
    return {};
}

result<void> el133uf1::_stream(target to, uint8_t cmd, std::span<const uint8_t> plane) {
    // The controller counts image bytes from the data-start command, so
    // chip select stays asserted, and the bus held, across every chunk.
    const gpio first = to == target::slave ? _slave_cs : _master_cs;
    const gpio second = to == target::both ? _slave_cs : gpio::nc();
    std::lock_guard lock(_device);
    const chip_select selected(first, second);
    _dc.set_level(gpio::level::low);
    if (auto r = _send({&cmd, 1}); !r) {
        return r;
    }
    _dc.set_level(gpio::level::high);
    for (size_t offset = 0; offset < plane.size(); offset += _chunk.size()) {
        if (auto r = _send(plane.subspan(offset, std::min(_chunk.size(), plane.size() - offset)));
            !r) {
            return r;
        }
    }
    return {};
}

result<void> el133uf1::_send(std::span<const uint8_t> bytes) {
    // Stage through the internal DMA buffer. The shadow is in PSRAM, and
    // command parameters may be in flash (constant parameter lists can be
    // placed there). The SPI DMA cannot read either of these, so without
    // staging the bus driver would allocate a bounce buffer per transfer.
    // An interrupt-driven transfer lets other tasks run while DMA sends
    // each chunk. The device lock already keeps the sequence exclusive.
    std::ranges::copy(bytes, _chunk.begin());
    return _device.try_transmit(std::span<const uint8_t>(_chunk).first(bytes.size()));
}

result<void> el133uf1::_confirm_presence() {
    if (!_check_presence) {
        return {};
    }
    // Never faster than the configured clock, which may be lowered for the
    // wiring.
    const quanta::frequency::hertz clock = std::min(_device.frequency(), read_clock);
    // One controller at a time: both drive MISO while selected.
    const struct {
        gpio cs;
        const char* name;
    } controllers[]{{_master_cs, "master"}, {_slave_cs, "slave"}};
    for (const auto& controller : controllers) {
        // The command is sent in the command phase, so the transaction has
        // no MOSI data phase (half-duplex DMA can't combine both on every
        // target). The reply is read into the DMA buffer, in the same way
        // that _send stages writes.
        const std::span<uint8_t> reply = std::span(_chunk).first(3);
        {
            std::lock_guard lock(_device);
            const chip_select selected(controller.cs, gpio::nc());
            _dc.set_level(gpio::level::low);
            if (auto r = _device.try_transmit({
                    .flags = spi::trans_flags::variable_cmd,
                    .cmd = cmd_read_id,
                    .rx_buffer = reply,
                    .rx_length = reply.size() * 8,
                    .override_freq = clock,
                    .command_bits = 8,
                });
                !r) {
                return r;
            }
        }
        if (reply[0] != id_present) {
            ESP_LOGE(
                TAG,
                "%s controller did not answer (ID %02X %02X %02X)",
                controller.name,
                reply[0],
                reply[1],
                reply[2]
            );
            return error(errc::not_found);
        }
        ESP_LOGD(
            TAG, "%s controller ID %02X %02X %02X", controller.name, reply[0], reply[1], reply[2]
        );
    }
    return {};
}

result<void> el133uf1::_init() {
    // Register sequence from the vendor drivers. Several registers are
    // undocumented, and their values are carried over verbatim. Each write
    // is followed by the vendor's settle delay.
    const struct {
        target to;
        uint8_t cmd;
        std::initializer_list<uint8_t> params;
    } sequence[]{
        {target::master, cmd_reg_0x74, {0x00, 0x0C, 0x0C, 0xD9, 0xDD, 0xDD, 0x15, 0x15, 0x55}},
        {target::both, cmd_reg_0xf0, {0x49, 0x55, 0x13, 0x5D, 0x05, 0x10}},
        {target::both, cmd_panel_setting, {0xDF, 0x69}},
        {target::both, cmd_pll, {pll_full}},
        {target::master, cmd_reg_0xa5, {0x44, 0x54, 0x00}},
        {target::both, cmd_vcom_interval, {0x37}},
        {target::both, cmd_tcon, {0x03, 0x03}},
        {target::both, cmd_reg_0x86, {0x10}},
        {target::both, cmd_power_saving, {0x22}},
        // Resolution bytes carried over verbatim from the vendor sequence.
        {target::both, cmd_resolution, {0x04, 0xB0, 0x03, 0x20}},
        {target::master, cmd_power_setting, {0x0F, 0x00, 0x28, 0x2C, 0x28, 0x38}},
        {target::master, cmd_reg_0xb6, {0x07}},
        {target::master, cmd_booster_pos, {0xE0, 0x20}},
        {target::master, cmd_reg_0xb7, {0x01}},
        {target::master, cmd_booster_neg, {0xE0, 0x20}},
        {target::master, cmd_reg_0xb0, {0x01}},
        {target::master, cmd_reg_0xb1, {0x02}},
    };
    for (const auto& step : sequence) {
        if (auto r = _cmd(step.to, step.cmd, step.params); !r) {
            return r;
        }
        idfxx::delay(init_settle);
    }
    return {};
}

result<void> el133uf1::_upload() {
    // Stream the shadow frame, one plane per controller. The cascade
    // command first re-arms both controllers' data pointers.
    if (auto r = _cmd(target::both, cmd_cascade, {0x01}); !r) {
        return r;
    }
    if (auto r = wait_busy(); !r) {
        return r;
    }
    idfxx::delay(init_settle);
    if (auto r = _stream(target::master, cmd_data_start, _plane(0)); !r) {
        return r;
    }
    idfxx::delay(init_settle);
    return _stream(target::slave, cmd_data_start, _plane(1));
}

result<void> el133uf1::_settle(std::optional<std::chrono::milliseconds> timeout) {
    // Completes the work that do_refresh left pending after the rails came
    // up. It waits for BUSY to release (the update, if one started), then
    // powers the rails off. The base class calls this (through do_wait)
    // before every controller hook except writes and clears, so a running
    // refresh delays the next such operation instead of blocking the caller
    // of refresh. Writes and clears call _settle_if_finished. The destructor
    // and move-assignment call it directly. On failure, the work stays
    // pending for the next attempt.
    if (_pending == pending::none) {
        return {};
    }
    if (auto r = wait_busy(timeout); !r) {
        return r;
    }
    if (auto r = _cmd(target::both, cmd_power_off, {0x00}); !r) {
        return r;
    }
    if (auto r = wait_busy(); !r) {
        return r;
    }
    idfxx::delay(30ms);
    _pending = pending::none;
    return {};
}

result<void> el133uf1::_settle_if_finished() {
    // Writes and clears do not wait for a running update, so they cannot
    // rely on do_wait to power the rails off. When the update has finished,
    // this powers them off now, instead of leaving them up until the next
    // refresh or sleep. It never waits for a running update.
    if (_pending == pending::none || is_busy()) {
        return {};
    }
    return _settle();
}

result<void> el133uf1::_enter_deep_sleep() {
    if (auto r = _cmd(target::both, cmd_deep_sleep, {0xA5}); !r) {
        return r;
    }
    // BUSY is not meaningful while entering deep sleep. Give the
    // controllers time to power down.
    idfxx::delay(100ms);
    return {};
}

// =============================================================================
// Shadow-frame addressing
// =============================================================================

std::span<const uint8_t> el133uf1::_plane(size_t index) const noexcept {
    return std::span(_shadow).subspan(index * plane_bytes, plane_bytes);
}

uint8_t* el133uf1::_shadow_byte(size_t x, size_t y) noexcept {
    // Panel byte x / 2 is in plane 0 for the left half of the row and in
    // plane 1 for the right half.
    const size_t byte_x = x / 2;
    const size_t plane = byte_x / plane_stride;
    return _shadow.data() + plane * plane_bytes + y * plane_stride + (byte_x % plane_stride);
}

} // namespace idfxx::epaper

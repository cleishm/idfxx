// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx_epaper
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "idfxx/epaper/color"
#include "idfxx/epaper/color6_framebuffer"
#include "idfxx/epaper/events"
#include "idfxx/epaper/gray4_framebuffer"
#include "idfxx/epaper/mono_framebuffer"
#include "idfxx/epaper/panel"
#include "idfxx/gfx"
#include "recording_epaper_panel.hpp"
#include "test_cleanup.hpp"
#include "unity.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/timers.h>
#include <hal/gpio_ll.h>
#include <idfxx/event>
#include <idfxx/gpio>
#include <idfxx/intr_alloc>
#include <idfxx/sched>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

using namespace idfxx::epaper;
using idfxx_epaper_test::recording_epaper_panel;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// The panel base is abstract: it has no concrete controller details.
static_assert(std::is_abstract_v<panel>);

// The base is non-copyable so concrete drivers inherit that property.
static_assert(!std::is_copy_constructible_v<panel>);
static_assert(!std::is_copy_assignable_v<panel>);

// The framebuffers are regular value types: copyable and movable.
static_assert(std::is_copy_constructible_v<mono_framebuffer>);
static_assert(std::is_move_constructible_v<mono_framebuffer>);
static_assert(std::is_copy_constructible_v<gray4_framebuffer>);
static_assert(std::is_move_constructible_v<gray4_framebuffer>);
static_assert(std::is_copy_constructible_v<color6_framebuffer>);
static_assert(std::is_move_constructible_v<color6_framebuffer>);

// All framebuffers are drawable surfaces for the idfxx_gfx primitives.
static_assert(idfxx::gfx::pixel_surface<mono_framebuffer>);
static_assert(idfxx::gfx::pixel_surface<gray4_framebuffer>);
static_assert(idfxx::gfx::pixel_surface<color6_framebuffer>);

// A value-initialized pixel is blank paper, so gfx::canvas::clear() blanks
// ePaper surfaces to white.
static_assert(gray4{} == gray4::white);
static_assert(bool{} == false); // mono: false = white paper
// ...except six-color, whose panel-native code 0 is black: the framebuffer's
// own clear() blanks to white, but a windowed canvas clear makes its region
// black.
static_assert(color6{} == color6::black);

// Gray levels are the canonical 2-bit values sent to controller planes.
static_assert(std::to_underlying(gray4::white) == 0);
static_assert(std::to_underlying(gray4::light) == 1);
static_assert(std::to_underlying(gray4::dark) == 2);
static_assert(std::to_underlying(gray4::black) == 3);

// Six-color values are the panel-native 4-bit Spectra 6 pixel codes.
static_assert(std::to_underlying(color6::black) == 0x0);
static_assert(std::to_underlying(color6::white) == 0x1);
static_assert(std::to_underlying(color6::yellow) == 0x2);
static_assert(std::to_underlying(color6::red) == 0x3);
static_assert(std::to_underlying(color6::blue) == 0x5);
static_assert(std::to_underlying(color6::green) == 0x6);

// Destination-column alignment follows each format's pixel packing.
static_assert(mono_framebuffer::x_alignment == 8);
static_assert(gray4_framebuffer::x_alignment == 8);
static_assert(color6_framebuffer::x_alignment == 2);

// =============================================================================
// Runtime tests: mono_framebuffer
// =============================================================================

TEST_CASE("epaper mono_framebuffer::make rejects invalid dimensions", "[idfxx][epaper]") {
    auto zero_width = mono_framebuffer::make(0, 250);
    TEST_ASSERT_FALSE(zero_width.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), zero_width.error().value());

    auto zero_height = mono_framebuffer::make(122, 0);
    TEST_ASSERT_FALSE(zero_height.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), zero_height.error().value());
}

TEST_CASE("epaper mono_framebuffer starts all-white with byte-padded rows", "[idfxx][epaper]") {
    auto fb = mono_framebuffer::make(122, 250);
    TEST_ASSERT_TRUE(fb.has_value());

    TEST_ASSERT_EQUAL(122, fb->width());
    TEST_ASSERT_EQUAL(250, fb->height());
    TEST_ASSERT_EQUAL(16, fb->stride_bytes()); // (122 + 7) / 8
    TEST_ASSERT_EQUAL(16 * 250, fb->data().size());

    // White paper is all bits set in controller RAM convention.
    for (uint8_t byte : fb->data()) {
        TEST_ASSERT_EQUAL_HEX8(0xFF, byte);
    }
    TEST_ASSERT_FALSE(fb->get_pixel(0, 0));
}

TEST_CASE("epaper mono_framebuffer set_pixel uses row-major MSB-first layout", "[idfxx][epaper]") {
    auto fb = mono_framebuffer::make(16, 4).value();

    // (0, 0) is bit 7 of byte 0. Ink clears the bit.
    fb.set_pixel(0, 0, true);
    TEST_ASSERT_EQUAL_HEX8(0x7F, fb.data()[0]);
    TEST_ASSERT_TRUE(fb.get_pixel(0, 0));

    // (10, 2) is bit 5 of byte (2 * 2) + 1.
    fb.set_pixel(10, 2, true);
    TEST_ASSERT_EQUAL_HEX8(0xDF, fb.data()[2 * 2 + 1]);
    TEST_ASSERT_TRUE(fb.get_pixel(10, 2));

    // Blanking restores the white bit.
    fb.set_pixel(0, 0, false);
    TEST_ASSERT_EQUAL_HEX8(0xFF, fb.data()[0]);
    TEST_ASSERT_FALSE(fb.get_pixel(0, 0));

    // Out-of-range writes are ignored.
    fb.set_pixel(16, 0, true);
    fb.set_pixel(0, 4, true);
    TEST_ASSERT_EQUAL_HEX8(0xFF, fb.data()[0]);
}

TEST_CASE("epaper mono_framebuffer row spans and fill", "[idfxx][epaper]") {
    auto fb = mono_framebuffer::make(12, 3).value(); // stride 2

    // fill inks every pixel. The 4 padding bits past the right edge stay white.
    fb.fill(true);
    for (size_t y = 0; y < 3; ++y) {
        TEST_ASSERT_EQUAL_HEX8(0x00, fb.row(y)[0]);
        TEST_ASSERT_EQUAL_HEX8(0x0F, fb.row(y)[1]);
    }
    TEST_ASSERT_TRUE(fb.get_pixel(11, 2));

    // A byte-aligned width has no padding: every byte is inked.
    auto aligned = mono_framebuffer::make(16, 2).value();
    aligned.fill(true);
    for (uint8_t byte : aligned.data()) {
        TEST_ASSERT_EQUAL_HEX8(0x00, byte);
    }

    fb.clear();
    for (uint8_t byte : fb.data()) {
        TEST_ASSERT_EQUAL_HEX8(0xFF, byte);
    }

    fb.set_pixel(0, 1, true);
    auto row = fb.row(1);
    TEST_ASSERT_EQUAL(2, row.size());
    TEST_ASSERT_EQUAL_HEX8(0x7F, row[0]);
    TEST_ASSERT_EQUAL_HEX8(0xFF, fb.row(0)[0]);
    TEST_ASSERT_EQUAL_HEX8(0xFF, fb.row(2)[0]);
}

TEST_CASE("epaper mono_framebuffer mutable data loads raw bytes", "[idfxx][epaper]") {
    auto fb = mono_framebuffer::make(12, 2).value(); // stride 2

    // Load a saved frame in one copy: (0, 0) and (9, 1) inked.
    const std::array<uint8_t, 4> saved{0x7F, 0xFF, 0xFF, 0xBF};
    std::span<uint8_t> raw = fb.data();
    TEST_ASSERT_EQUAL(saved.size(), raw.size());
    std::ranges::copy(saved, raw.begin());

    TEST_ASSERT_TRUE(fb.get_pixel(0, 0));
    TEST_ASSERT_FALSE(fb.get_pixel(1, 0));
    TEST_ASSERT_TRUE(fb.get_pixel(9, 1));
    TEST_ASSERT_FALSE(fb.get_pixel(8, 1));
    const auto& cfb = fb;
    TEST_ASSERT_TRUE(std::ranges::equal(saved, cfb.data()));
    TEST_ASSERT_EQUAL_HEX8(0xBF, fb.row(1)[1]);
}

// =============================================================================
// Runtime tests: gray4_framebuffer
// =============================================================================

TEST_CASE("epaper gray4_framebuffer starts all-white with two planes", "[idfxx][epaper]") {
    auto fb = gray4_framebuffer::make(12, 3).value(); // stride 2

    TEST_ASSERT_EQUAL(2, fb.stride_bytes());
    TEST_ASSERT_EQUAL(2 * 3, fb.plane(0).size());
    TEST_ASSERT_EQUAL(2 * 3, fb.plane(1).size());

    // White is level 0: both planes all-zero.
    for (size_t p = 0; p < 2; ++p) {
        for (uint8_t byte : fb.plane(p)) {
            TEST_ASSERT_EQUAL_HEX8(0x00, byte);
        }
    }
    TEST_ASSERT_EQUAL(std::to_underlying(gray4::white), std::to_underlying(fb.get_pixel(0, 0)));
}

TEST_CASE("epaper gray4_framebuffer encodes levels across planes", "[idfxx][epaper]") {
    auto fb = gray4_framebuffer::make(12, 3).value();

    // dark = 0b10: bit 0 clear (plane 0), bit 1 set (plane 1).
    fb.set_pixel(1, 0, gray4::dark);
    TEST_ASSERT_EQUAL_HEX8(0x00, fb.plane(0)[0]);
    TEST_ASSERT_EQUAL_HEX8(0x40, fb.plane(1)[0]);
    TEST_ASSERT_EQUAL(std::to_underlying(gray4::dark), std::to_underlying(fb.get_pixel(1, 0)));

    // light = 0b01: bit 0 set (plane 0), bit 1 clear (plane 1).
    fb.set_pixel(9, 2, gray4::light);
    TEST_ASSERT_EQUAL_HEX8(0x40, fb.plane_row(0, 2)[1]);
    TEST_ASSERT_EQUAL_HEX8(0x00, fb.plane_row(1, 2)[1]);
    TEST_ASSERT_EQUAL(std::to_underlying(gray4::light), std::to_underlying(fb.get_pixel(9, 2)));

    // black = 0b11: both planes set.
    fb.set_pixel(1, 0, gray4::black);
    TEST_ASSERT_EQUAL_HEX8(0x40, fb.plane(0)[0]);
    TEST_ASSERT_EQUAL_HEX8(0x40, fb.plane(1)[0]);

    // Back to white clears both planes.
    fb.set_pixel(1, 0, gray4::white);
    TEST_ASSERT_EQUAL_HEX8(0x00, fb.plane(0)[0]);
    TEST_ASSERT_EQUAL_HEX8(0x00, fb.plane(1)[0]);

    // fill sets every pixel. The 4 padding bits past the right edge stay
    // white (clear) in both planes.
    fb.fill(gray4::black);
    for (size_t p = 0; p < 2; ++p) {
        for (size_t y = 0; y < 3; ++y) {
            TEST_ASSERT_EQUAL_HEX8(0xFF, fb.plane_row(p, y)[0]);
            TEST_ASSERT_EQUAL_HEX8(0xF0, fb.plane_row(p, y)[1]);
        }
    }
    TEST_ASSERT_EQUAL(std::to_underlying(gray4::black), std::to_underlying(fb.get_pixel(11, 2)));

    // light sets plane 0 only. Its padding stays clear too.
    fb.fill(gray4::light);
    for (size_t y = 0; y < 3; ++y) {
        TEST_ASSERT_EQUAL_HEX8(0xFF, fb.plane_row(0, y)[0]);
        TEST_ASSERT_EQUAL_HEX8(0xF0, fb.plane_row(0, y)[1]);
        TEST_ASSERT_EQUAL_HEX8(0x00, fb.plane_row(1, y)[0]);
        TEST_ASSERT_EQUAL_HEX8(0x00, fb.plane_row(1, y)[1]);
    }

    // A byte-aligned width has no padding: every byte is set.
    auto aligned = gray4_framebuffer::make(16, 2).value();
    aligned.fill(gray4::black);
    for (size_t p = 0; p < 2; ++p) {
        for (uint8_t byte : aligned.plane(p)) {
            TEST_ASSERT_EQUAL_HEX8(0xFF, byte);
        }
    }
}

TEST_CASE("epaper gray4_framebuffer mutable planes load raw bytes", "[idfxx][epaper]") {
    auto fb = gray4_framebuffer::make(12, 2).value(); // stride 2

    // (0, 0) black (both planes), (1, 0) light (plane 0), (9, 1) dark
    // (plane 1).
    const std::array<uint8_t, 4> plane0{0xC0, 0x00, 0x00, 0x00};
    const std::array<uint8_t, 4> plane1{0x80, 0x00, 0x00, 0x40};
    TEST_ASSERT_EQUAL(plane0.size(), fb.plane(0).size());
    std::ranges::copy(plane0, fb.plane(0).begin());
    std::ranges::copy(plane1, fb.plane(1).begin());

    TEST_ASSERT_EQUAL(std::to_underlying(gray4::black), std::to_underlying(fb.get_pixel(0, 0)));
    TEST_ASSERT_EQUAL(std::to_underlying(gray4::light), std::to_underlying(fb.get_pixel(1, 0)));
    TEST_ASSERT_EQUAL(std::to_underlying(gray4::dark), std::to_underlying(fb.get_pixel(9, 1)));
    TEST_ASSERT_EQUAL(std::to_underlying(gray4::white), std::to_underlying(fb.get_pixel(8, 1)));
    const auto& cfb = fb;
    TEST_ASSERT_TRUE(std::ranges::equal(plane0, cfb.plane(0)));
    TEST_ASSERT_TRUE(std::ranges::equal(plane1, cfb.plane(1)));
}

// =============================================================================
// Runtime tests: color6_framebuffer
// =============================================================================

TEST_CASE("epaper color6_framebuffer::make rejects invalid dimensions", "[idfxx][epaper]") {
    auto zero_width = color6_framebuffer::make(0, 3);
    TEST_ASSERT_FALSE(zero_width.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), zero_width.error().value());

    auto zero_height = color6_framebuffer::make(5, 0);
    TEST_ASSERT_FALSE(zero_height.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), zero_height.error().value());
}

TEST_CASE("epaper color6_framebuffer starts all-white with nibble-padded rows", "[idfxx][epaper]") {
    auto fb = color6_framebuffer::make(5, 3);
    TEST_ASSERT_TRUE(fb.has_value());

    TEST_ASSERT_EQUAL(5, fb->width());
    TEST_ASSERT_EQUAL(3, fb->height());
    TEST_ASSERT_EQUAL(3, fb->stride_bytes()); // (5 + 1) / 2
    TEST_ASSERT_EQUAL(9, fb->data().size());

    // White is code 1 in both nibbles.
    for (uint8_t byte : fb->data()) {
        TEST_ASSERT_EQUAL_HEX8(0x11, byte);
    }
    TEST_ASSERT_EQUAL(std::to_underlying(color6::white), std::to_underlying(fb->get_pixel(0, 0)));
    // Out-of-range reads are white too.
    TEST_ASSERT_EQUAL(std::to_underlying(color6::white), std::to_underlying(fb->get_pixel(5, 0)));
}

TEST_CASE("epaper color6_framebuffer packs the even pixel in the high nibble", "[idfxx][epaper]") {
    auto fb = color6_framebuffer::make(5, 3).value(); // stride 3

    // (0, 0) is the high nibble of byte 0.
    fb.set_pixel(0, 0, color6::red);
    TEST_ASSERT_EQUAL_HEX8(0x31, fb.data()[0]);
    TEST_ASSERT_EQUAL(std::to_underlying(color6::red), std::to_underlying(fb.get_pixel(0, 0)));

    // (1, 0) is the low nibble of the same byte. The high nibble is kept.
    fb.set_pixel(1, 0, color6::blue);
    TEST_ASSERT_EQUAL_HEX8(0x35, fb.data()[0]);
    TEST_ASSERT_EQUAL(std::to_underlying(color6::blue), std::to_underlying(fb.get_pixel(1, 0)));

    // (4, 1) is the high nibble of the last byte of row 1. The padding
    // nibble past the right edge stays white.
    fb.set_pixel(4, 1, color6::green);
    TEST_ASSERT_EQUAL_HEX8(0x61, fb.row(1)[2]);
    TEST_ASSERT_EQUAL(std::to_underlying(color6::green), std::to_underlying(fb.get_pixel(4, 1)));
    TEST_ASSERT_EQUAL_HEX8(0x11, fb.row(0)[2]);
    TEST_ASSERT_EQUAL_HEX8(0x11, fb.row(2)[2]);

    // Out-of-range writes are ignored (including the padding nibble's x).
    fb.set_pixel(5, 1, color6::black);
    fb.set_pixel(0, 3, color6::black);
    TEST_ASSERT_EQUAL_HEX8(0x61, fb.row(1)[2]);
    TEST_ASSERT_EQUAL_HEX8(0x35, fb.data()[0]);
}

TEST_CASE("epaper color6_framebuffer fill and clear", "[idfxx][epaper]") {
    auto fb = color6_framebuffer::make(5, 3).value();

    // fill colors every pixel. The padding nibble past the right edge stays
    // white.
    fb.fill(color6::yellow);
    for (size_t y = 0; y < 3; ++y) {
        TEST_ASSERT_EQUAL_HEX8(0x22, fb.row(y)[0]);
        TEST_ASSERT_EQUAL_HEX8(0x22, fb.row(y)[1]);
        TEST_ASSERT_EQUAL_HEX8(0x21, fb.row(y)[2]);
    }

    // An even width has no padding nibble: every byte is colored.
    auto even = color6_framebuffer::make(4, 2).value();
    even.fill(color6::yellow);
    for (uint8_t byte : even.data()) {
        TEST_ASSERT_EQUAL_HEX8(0x22, byte);
    }
    TEST_ASSERT_EQUAL(std::to_underlying(color6::yellow), std::to_underlying(fb.get_pixel(3, 2)));

    fb.clear();
    for (uint8_t byte : fb.data()) {
        TEST_ASSERT_EQUAL_HEX8(0x11, byte);
    }

    // A whole-surface canvas clear goes through the framebuffer's clear()
    // and so blanks to white rather than the value-initialized black.
    fb.fill(color6::black);
    idfxx::gfx::canvas canvas(fb);
    canvas.clear();
    TEST_ASSERT_EQUAL_HEX8(0x11, fb.data()[0]);
}

TEST_CASE("epaper color6_framebuffer mutable data loads raw bytes", "[idfxx][epaper]") {
    auto fb = color6_framebuffer::make(5, 3).value(); // stride 3

    // (0, 0) red, (1, 0) blue, (3, 1) green. The rest are white.
    const std::array<uint8_t, 9> saved{0x35, 0x11, 0x11, 0x11, 0x16, 0x11, 0x11, 0x11, 0x11};
    std::span<uint8_t> raw = fb.data();
    TEST_ASSERT_EQUAL(saved.size(), raw.size());
    std::ranges::copy(saved, raw.begin());

    TEST_ASSERT_EQUAL(std::to_underlying(color6::red), std::to_underlying(fb.get_pixel(0, 0)));
    TEST_ASSERT_EQUAL(std::to_underlying(color6::blue), std::to_underlying(fb.get_pixel(1, 0)));
    TEST_ASSERT_EQUAL(std::to_underlying(color6::white), std::to_underlying(fb.get_pixel(2, 1)));
    TEST_ASSERT_EQUAL(std::to_underlying(color6::green), std::to_underlying(fb.get_pixel(3, 1)));
    const auto& cfb = fb;
    TEST_ASSERT_TRUE(std::ranges::equal(saved, cfb.data()));
}

// =============================================================================
// Runtime tests: panel state machine (via recording stub)
// =============================================================================

TEST_CASE("epaper panel write validates placement and mode", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);
    auto fb = mono_framebuffer::make(122, 250).value();

    // Unaligned destination column.
    auto unaligned = display.try_write(fb, 4, 0);
    TEST_ASSERT_FALSE(unaligned.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), unaligned.error().value());

    // Out-of-bounds placement.
    auto oob = display.try_write(fb, 8, 0);
    TEST_ASSERT_FALSE(oob.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), oob.error().value());

    // Positions at which the right or the bottom edge overflows a size_t.
    auto x_overflow = display.try_write(fb, SIZE_MAX - 7, 0);
    TEST_ASSERT_FALSE(x_overflow.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), x_overflow.error().value());
    auto y_overflow = display.try_write(fb, 0, SIZE_MAX);
    TEST_ASSERT_FALSE(y_overflow.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), y_overflow.error().value());

    // The last position that fits.
    auto small = mono_framebuffer::make(2, 10).value();
    TEST_ASSERT_TRUE(display.try_write(small, 120, 240).has_value());
    TEST_ASSERT_FALSE(display.try_write(small, 120, 241).has_value());
    TEST_ASSERT_FALSE(display.try_write(small, 128, 240).has_value());
    TEST_ASSERT_EQUAL(1, display.mono_writes.size());
    display.mono_writes.clear();

    // Invalid row band.
    auto bad_rows = display.try_write_rows(fb, 10, 10);
    TEST_ASSERT_FALSE(bad_rows.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), bad_rows.error().value());

    // Grayscale framebuffer while in mono mode.
    auto gfb = gray4_framebuffer::make(122, 250).value();
    auto wrong_mode = display.try_write(gfb);
    TEST_ASSERT_FALSE(wrong_mode.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), wrong_mode.error().value());

    TEST_ASSERT_EQUAL(0, display.mono_writes.size());
    TEST_ASSERT_EQUAL(0, display.gray_writes.size());

    // A valid full write calls the driver hook with the full row range.
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());
    TEST_ASSERT_EQUAL(1, display.mono_writes.size());
    TEST_ASSERT_EQUAL(0, display.mono_writes[0].x);
    TEST_ASSERT_EQUAL(0, display.mono_writes[0].y);
    TEST_ASSERT_EQUAL(0, display.mono_writes[0].row_start);
    TEST_ASSERT_EQUAL(250, display.mono_writes[0].row_end);
}

TEST_CASE("epaper panel write places the origin and write_rows forwards the band", "[idfxx][epaper]") {
    recording_epaper_panel display(128, 64);

    auto fb = mono_framebuffer::make(128, 16).value();
    TEST_ASSERT_TRUE(display.try_write(fb, 0, 32).has_value());
    TEST_ASSERT_EQUAL(1, display.mono_writes.size());
    TEST_ASSERT_EQUAL(0, display.mono_writes[0].x);
    TEST_ASSERT_EQUAL(32, display.mono_writes[0].y);
    TEST_ASSERT_EQUAL(0, display.mono_writes[0].row_start);
    TEST_ASSERT_EQUAL(16, display.mono_writes[0].row_end);

    auto full = mono_framebuffer::make(128, 64).value();
    TEST_ASSERT_TRUE(display.try_write_rows(full, 8, 24).has_value());
    TEST_ASSERT_EQUAL(2, display.mono_writes.size());
    TEST_ASSERT_EQUAL(0, display.mono_writes[1].x);
    TEST_ASSERT_EQUAL(0, display.mono_writes[1].y);
    TEST_ASSERT_EQUAL(8, display.mono_writes[1].row_start);
    TEST_ASSERT_EQUAL(24, display.mono_writes[1].row_end);
}

TEST_CASE("epaper panel promotes partial refresh without a baseline", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);

    // No baseline yet: partial promotes to full.
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(1, display.refreshes.size());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes[0]));

    // With a baseline, partial stays partial.
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::partial), std::to_underlying(display.refreshes[1]));

    // A color-mode change invalidates the baseline.
    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::gray4).has_value());
    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::mono).has_value());
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes[2]));
}

TEST_CASE("epaper panel rejects unsupported color modes before the driver", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);
    display.supports_gray4 = false;
    display.supports_color6 = false;

    // Monochrome is always supported, whatever the driver reports.
    TEST_ASSERT_TRUE(display.supports(color_mode::mono));
    TEST_ASSERT_FALSE(display.supports(color_mode::gray4));
    TEST_ASSERT_FALSE(display.supports(color_mode::color6));

    // Unsupported modes fail without calling the driver or changing state.
    auto gray = display.try_set_color_mode(color_mode::gray4);
    TEST_ASSERT_FALSE(gray.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::not_supported), gray.error().value());
    auto color = display.try_set_color_mode(color_mode::color6);
    TEST_ASSERT_FALSE(color.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::not_supported), color.error().value());
    TEST_ASSERT_EQUAL(0, display.color_mode_changes);
    TEST_ASSERT_EQUAL(std::to_underlying(color_mode::mono), std::to_underlying(display.color_mode()));

    // A supported mode is passed to the driver.
    display.supports_color6 = true;
    TEST_ASSERT_TRUE(display.supports(color_mode::color6));
    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::color6).has_value());
    TEST_ASSERT_EQUAL(1, display.color_mode_changes);
    TEST_ASSERT_EQUAL(std::to_underlying(color_mode::color6), std::to_underlying(display.color_mode()));
}

TEST_CASE("epaper panel rejects unsupported refresh modes before promotion", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);
    display.supports_fast = false;
    display.supports_partial = false;

    // No baseline yet: an unsupported partial is rejected, not promoted.
    auto first = display.try_refresh(refresh_mode::partial);
    TEST_ASSERT_FALSE(first.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::not_supported), first.error().value());
    auto started = display.try_start_refresh(refresh_mode::partial);
    TEST_ASSERT_FALSE(started.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::not_supported), started.error().value());
    TEST_ASSERT_EQUAL(0, display.refreshes.size());
    TEST_ASSERT_EQUAL(0, display.waits);

    // With a baseline, the result is the same.
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::full).has_value());
    TEST_ASSERT_EQUAL(1, display.refreshes.size());
    auto again = display.try_refresh(refresh_mode::partial);
    TEST_ASSERT_FALSE(again.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::not_supported), again.error().value());
    auto fast = display.try_refresh(refresh_mode::fast);
    TEST_ASSERT_FALSE(fast.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::not_supported), fast.error().value());
    TEST_ASSERT_EQUAL(1, display.refreshes.size());
}

TEST_CASE("epaper panel rejects borders the driver does not support", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);

    // A driver whose border is not selectable supports no value.
    TEST_ASSERT_FALSE(display.supports(border::white));
    TEST_ASSERT_FALSE(display.supports(border::black));
    TEST_ASSERT_FALSE(display.supports(border::hold));
    TEST_ASSERT_EQUAL(std::to_underlying(border::white), std::to_underlying(display.border()));

    auto hold = display.try_set_border(border::hold);
    TEST_ASSERT_FALSE(hold.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::not_supported), hold.error().value());
    TEST_ASSERT_EQUAL(std::to_underlying(border::white), std::to_underlying(display.border()));
}

TEST_CASE("epaper panel stores a supported border without the controller", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);
    display.supported_borders = {border::white, border::hold};
    TEST_ASSERT_TRUE(display.supports(border::hold));
    TEST_ASSERT_FALSE(display.supports(border::black));

    // Establish a baseline so partial refreshes stay partial.
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::full).has_value());
    const size_t waits = display.waits;
    const size_t hooks = display.hooks();

    // Setting the border calls no hook, does not settle, and keeps the
    // baseline: the next partial refresh stays partial.
    TEST_ASSERT_TRUE(display.try_set_border(border::hold).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(border::hold), std::to_underlying(display.border()));
    TEST_ASSERT_EQUAL(waits, display.waits);
    TEST_ASSERT_EQUAL(hooks, display.hooks());
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::partial), std::to_underlying(display.refreshes.back()));

    // An unsupported value leaves the setting unchanged.
    auto black = display.try_set_border(border::black);
    TEST_ASSERT_FALSE(black.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::not_supported), black.error().value());
    TEST_ASSERT_EQUAL(std::to_underlying(border::hold), std::to_underlying(display.border()));

    // The border can be selected while the panel is asleep.
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    TEST_ASSERT_TRUE(display.try_set_border(border::white).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(border::white), std::to_underlying(display.border()));
    TEST_ASSERT_TRUE(display.asleep());
}

TEST_CASE("epaper panel clear invalidates the partial baseline", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);

    // Establish a baseline so partial refreshes stay partial.
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::full).has_value());
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::partial), std::to_underlying(display.refreshes.back()));

    // Clearing calls the driver and invalidates the baseline: the next
    // partial refresh is promoted to full.
    TEST_ASSERT_TRUE(display.try_clear().has_value());
    TEST_ASSERT_EQUAL(1, display.clears);
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes.back()));

    // A sleeping panel rejects clears.
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    auto asleep = display.try_clear();
    TEST_ASSERT_FALSE(asleep.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), asleep.error().value());
    TEST_ASSERT_EQUAL(1, display.clears);
}

TEST_CASE("epaper panel forwards gray4 refresh modes to the driver", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);
    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::gray4).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(color_mode::gray4), std::to_underlying(display.color_mode()));

    // Refresh-mode capability (e.g. gray4 being full-only on current
    // drivers) is driver policy: a mode that the driver accepts is forwarded
    // unchanged.
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::full).has_value());
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::fast).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::fast), std::to_underlying(display.refreshes.back()));
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::partial), std::to_underlying(display.refreshes.back()));

    // Gray4 writes are accepted in gray4 mode. Mono writes are not.
    auto gfb = gray4_framebuffer::make(122, 250).value();
    TEST_ASSERT_TRUE(display.try_write(gfb).has_value());
    TEST_ASSERT_EQUAL(1, display.gray_writes.size());

    auto fb = mono_framebuffer::make(122, 250).value();
    auto wrong_mode = display.try_write(fb);
    TEST_ASSERT_FALSE(wrong_mode.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), wrong_mode.error().value());
}

TEST_CASE("epaper panel color6 writes use even-column alignment", "[idfxx][epaper]") {
    recording_epaper_panel display(16, 4);
    auto cfb = color6_framebuffer::make(8, 4).value();

    // Six-color framebuffer while in mono mode.
    auto wrong_mode = display.try_write(cfb);
    TEST_ASSERT_FALSE(wrong_mode.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), wrong_mode.error().value());

    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::color6).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(color_mode::color6), std::to_underlying(display.color_mode()));

    // An odd column is unaligned for the nibble-packed format...
    auto unaligned = display.try_write(cfb, 1, 0);
    TEST_ASSERT_FALSE(unaligned.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), unaligned.error().value());
    TEST_ASSERT_EQUAL(0, display.color6_writes.size());

    // ...but an even one that is not a multiple of 8 is fine.
    TEST_ASSERT_TRUE(display.try_write(cfb, 2, 0).has_value());
    TEST_ASSERT_EQUAL(1, display.color6_writes.size());
    TEST_ASSERT_EQUAL(2, display.color6_writes[0].x);
    TEST_ASSERT_EQUAL(0, display.color6_writes[0].y);
    TEST_ASSERT_EQUAL(0, display.color6_writes[0].row_start);
    TEST_ASSERT_EQUAL(4, display.color6_writes[0].row_end);

    // Band writes map through the same overload.
    TEST_ASSERT_TRUE(display.try_write_rows(cfb, 1, 3).has_value());
    TEST_ASSERT_EQUAL(2, display.color6_writes.size());
    TEST_ASSERT_EQUAL(0, display.color6_writes[1].x);
    TEST_ASSERT_EQUAL(1, display.color6_writes[1].row_start);
    TEST_ASSERT_EQUAL(3, display.color6_writes[1].row_end);

    // Mono framebuffers are rejected in color6 mode.
    auto fb = mono_framebuffer::make(8, 4).value();
    auto mono_in_color6 = display.try_write(fb);
    TEST_ASSERT_FALSE(mono_in_color6.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), mono_in_color6.error().value());

    // The 1-bpp formats keep their byte alignment: x = 2 is still rejected
    // for a mono framebuffer back in mono mode.
    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::mono).has_value());
    auto mono_unaligned = display.try_write(fb, 2, 0);
    TEST_ASSERT_FALSE(mono_unaligned.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), mono_unaligned.error().value());
    TEST_ASSERT_EQUAL(0, display.mono_writes.size());
}

TEST_CASE("epaper panel sleep blocks writes and refreshes until wake", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);
    auto fb = mono_framebuffer::make(122, 250).value();

    TEST_ASSERT_TRUE(display.try_refresh().has_value());
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    TEST_ASSERT_TRUE(display.asleep());
    TEST_ASSERT_EQUAL(1, display.sleeps);

    // Sleeping again is a no-op.
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    TEST_ASSERT_EQUAL(1, display.sleeps);

    auto write = display.try_write(fb);
    TEST_ASSERT_FALSE(write.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), write.error().value());

    auto refresh = display.try_refresh();
    TEST_ASSERT_FALSE(refresh.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), refresh.error().value());

    TEST_ASSERT_TRUE(display.try_wake().has_value());
    TEST_ASSERT_FALSE(display.asleep());
    TEST_ASSERT_EQUAL(1, display.wakes);
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());

    // Wake invalidated the baseline: the next partial promotes to full.
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes.back()));
}

TEST_CASE("epaper panel start_refresh returns a completion future", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);

    // Starts the refresh and returns a future. With no BUSY line, the future
    // is already complete.
    auto started = display.try_start_refresh();
    TEST_ASSERT_TRUE(started.has_value());
    TEST_ASSERT_TRUE(started->valid());
    TEST_ASSERT_TRUE(started->done());
    TEST_ASSERT_TRUE(started->try_wait().has_value());
    TEST_ASSERT_EQUAL(1, display.refreshes.size());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes[0]));

    // Baseline handling matches refresh: a partial now stays partial, and
    // the first one after a clear is promoted.
    TEST_ASSERT_TRUE(display.try_start_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::partial), std::to_underlying(display.refreshes.back()));
    TEST_ASSERT_TRUE(display.try_clear().has_value());
    TEST_ASSERT_TRUE(display.try_start_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes.back()));

    // A sleeping panel cannot start a refresh.
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    auto asleep = display.try_start_refresh();
    TEST_ASSERT_FALSE(asleep.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), asleep.error().value());
    TEST_ASSERT_EQUAL(3, display.refreshes.size());
}

TEST_CASE("epaper panel refresh blocks and start_refresh does not", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);

    // A blocking refresh settles before the driver hook and waits after it.
    TEST_ASSERT_TRUE(display.try_refresh().has_value());
    TEST_ASSERT_EQUAL(2, display.waits);
    TEST_ASSERT_EQUAL(1, display.hooks_before_last_wait);

    // start_refresh only settles beforehand: the future handles completion.
    TEST_ASSERT_TRUE(display.try_start_refresh().has_value());
    TEST_ASSERT_EQUAL(3, display.waits);
    TEST_ASSERT_EQUAL(1, display.hooks_before_last_wait);
    TEST_ASSERT_EQUAL(2, display.refreshes.size());
}

TEST_CASE("epaper panel settles an outstanding refresh before every controller hook", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);
    auto fb = mono_framebuffer::make(122, 250).value();

    // Each operation that issues a command waits first, before the hook
    // runs.
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());
    TEST_ASSERT_EQUAL(1, display.waits);
    TEST_ASSERT_EQUAL(0, display.hooks_before_last_wait);

    TEST_ASSERT_TRUE(display.try_write_rows(fb, 0, 8).has_value());
    TEST_ASSERT_EQUAL(2, display.waits);
    TEST_ASSERT_EQUAL(1, display.hooks_before_last_wait);

    TEST_ASSERT_TRUE(display.try_clear().has_value());
    TEST_ASSERT_EQUAL(3, display.waits);
    TEST_ASSERT_EQUAL(2, display.hooks_before_last_wait);

    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::gray4).has_value());
    TEST_ASSERT_EQUAL(4, display.waits);
    // Setting the same mode again is a no-op and does not wait.
    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::gray4).has_value());
    TEST_ASSERT_EQUAL(4, display.waits);

    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    TEST_ASSERT_EQUAL(5, display.waits);
    TEST_ASSERT_EQUAL(3, display.hooks_before_last_wait);

    // Validation failures and waking from sleep do not wait.
    auto asleep = display.try_clear();
    TEST_ASSERT_FALSE(asleep.has_value());
    TEST_ASSERT_TRUE(display.try_wake().has_value());
    TEST_ASSERT_EQUAL(5, display.waits);

    // Waking an awake panel settles first, so the reset cannot interrupt an
    // outstanding update.
    const size_t hooks = display.hooks();
    TEST_ASSERT_TRUE(display.try_wake().has_value());
    TEST_ASSERT_EQUAL(6, display.waits);
    TEST_ASSERT_EQUAL(hooks, display.hooks_before_last_wait);
    TEST_ASSERT_EQUAL(2, display.wakes);
}

TEST_CASE("epaper panel with a shadow frame writes and clears without waiting", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);
    display.has_shadow_frame = true;
    auto fb = mono_framebuffer::make(122, 250).value();

    // Writes and clears reach the driver without a wait.
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());
    TEST_ASSERT_TRUE(display.try_write_rows(fb, 0, 8).has_value());
    TEST_ASSERT_TRUE(display.try_clear().has_value());
    TEST_ASSERT_EQUAL(0, display.waits);
    TEST_ASSERT_EQUAL(2, display.mono_writes.size());
    TEST_ASSERT_EQUAL(1, display.clears);

    // A clear still invalidates the baseline, so the next partial refresh
    // is promoted to full.
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(1, display.refreshes.size());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes[0]));
    // The refresh waits before the driver hook and again for completion.
    TEST_ASSERT_EQUAL(2, display.waits);

    // Every other operation still waits before its hook.
    TEST_ASSERT_TRUE(display.try_restore_baseline(fb).has_value());
    TEST_ASSERT_EQUAL(3, display.waits);
    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::gray4).has_value());
    TEST_ASSERT_EQUAL(4, display.waits);
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    TEST_ASSERT_EQUAL(5, display.waits);
    TEST_ASSERT_EQUAL(display.hooks() - 1, display.hooks_before_last_wait);
}

TEST_CASE("epaper panel without a BUSY line is never busy", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);
    TEST_ASSERT_FALSE(display.busy());
}

#ifdef CONFIG_ESP_EVENT_POST_FROM_ISR
namespace {

using namespace std::chrono_literals;

// The pin that the [hw] tests drive as the BUSY line. It needs no wiring: the
// pin is an input and an output at once.
constexpr int busy_test_pin = 4;
// The pin that the [hw] tests drive as the reset line. It needs no wiring.
constexpr int reset_test_pin = 5;

// A failed assertion longjmps out of the test, and the test's own uninstall does not run.
// release_isr_service() runs after every test, so that a failed test does not leave the GPIO ISR
// service installed for the tests after it.
bool& isr_service_installed() {
    static bool installed = false;
    return installed;
}

void release_isr_service() {
    if (isr_service_installed()) {
        isr_service_installed() = false;
        idfxx::gpio::uninstall_isr_service();
    }
}

void install_isr_service(idfxx::flags<idfxx::intr_flag> flags = {}) {
    idfxx::test::run_after_each_test(&release_isr_service);
    TEST_ASSERT_TRUE(idfxx::gpio::try_install_isr_service(flags).has_value());
    isr_service_installed() = true;
}

// Returns the BUSY test pin, set up as an input and an output at the idle (low) level.
idfxx::gpio busy_test_gpio() {
    auto pin = idfxx::gpio::make(busy_test_pin).value();
    TEST_ASSERT_TRUE(pin.try_set_direction(idfxx::gpio::mode::input_output).has_value());
    pin.set_level(idfxx::gpio::level::low);
    return pin;
}

// Returns the reset test pin, set up as an output.
idfxx::gpio reset_test_gpio() {
    auto pin = idfxx::gpio::make(reset_test_pin).value();
    TEST_ASSERT_TRUE(pin.try_set_direction(idfxx::gpio::mode::output).has_value());
    return pin;
}

// An event loop, with counts of the refresh events that arrive on it.
struct event_counts {
    std::atomic<int> done{0};
    std::atomic<int> timeout{0};
    idfxx::event_loop loop = idfxx::event_loop::make({.name = "epaper_events"}).value();

    event_counts() {
        TEST_ASSERT_TRUE(loop.try_listener_add(refresh_done, [this]() { done++; }).has_value());
        TEST_ASSERT_TRUE(loop.try_listener_add(refresh_timeout, [this]() { timeout++; }).has_value());
    }
};

} // namespace

TEST_CASE("epaper panel without a BUSY line posts refresh_done when each refresh starts", "[idfxx][epaper]") {
    event_counts counts;
    recording_epaper_panel display(122, 250);
    TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());

    // Both the blocking and the background refresh post the event.
    TEST_ASSERT_TRUE(display.try_refresh().has_value());
    auto started = display.try_start_refresh();
    TEST_ASSERT_TRUE(started.has_value());
    TEST_ASSERT_TRUE(started->done());

    // A refresh that does not start posts nothing.
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    TEST_ASSERT_FALSE(display.try_start_refresh().has_value());

    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(2, counts.done.load());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());
}

TEST_CASE("epaper panel posts refresh_done while a listener runs on a user event loop", "[idfxx][epaper]") {
    // The loop holds its mutex while a listener runs. The post must not need that mutex.
    struct context {
        idfxx::user_event_loop loop = idfxx::user_event_loop::make().value();
        std::atomic<int> count{0};
        std::atomic<bool> listening{false};
        std::atomic<bool> release{false};
        std::atomic<bool> stopped{false};
    } ctx;
    auto handle = ctx.loop.try_listener_add(refresh_done, [&ctx]() {
        ctx.count++;
        ctx.listening = true;
        while (!ctx.release) {
            idfxx::delay(10ms);
        }
    });
    TEST_ASSERT_TRUE(handle.has_value());
    recording_epaper_panel display(122, 250);
    TEST_ASSERT_TRUE(display.enable_refresh_events(ctx.loop).has_value());
    TEST_ASSERT_TRUE(display.try_refresh().has_value());

    const auto run = [](void* arg) {
        auto& c = *static_cast<context*>(arg);
        std::ignore = c.loop.try_run(300ms);
        c.stopped = true;
        vTaskDelete(nullptr);
    };
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(run, "epaper_loop", 4096, &ctx, 5, nullptr));
    for (int i = 0; i < 100 && !ctx.listening; ++i) {
        idfxx::delay(10ms);
    }
    const bool listening = ctx.listening;
    const bool refreshed = display.try_refresh().has_value();
    ctx.release = true;
    while (!ctx.stopped) {
        idfxx::delay(10ms);
    }
    // Dispatches the second event if the task stopped before it did.
    std::ignore = ctx.loop.try_run(50ms);

    TEST_ASSERT_TRUE(listening);
    TEST_ASSERT_TRUE(refreshed);
    TEST_ASSERT_EQUAL(2, ctx.count.load());
}

TEST_CASE("epaper panel refresh events need the GPIO ISR service", "[idfxx][epaper]") {
    auto loop = idfxx::event_loop::make({.name = "epaper_events"}).value();
    recording_epaper_panel display(122, 250, busy_test_gpio(), 1s);
    auto r = display.enable_refresh_events(loop);
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), r.error().value());
}

TEST_CASE("epaper panel refresh events are not supported under an IRAM ISR service", "[idfxx][epaper]") {
    install_isr_service(idfxx::intr_flag::iram);
    auto loop = idfxx::event_loop::make({.name = "epaper_events"}).value();
    recording_epaper_panel display(122, 250, busy_test_gpio(), 1s);
    auto r = display.enable_refresh_events(loop);
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::not_supported), r.error().value());
}

TEST_CASE("epaper panel posts refresh_done once for a BUSY line that released before it was armed", "[idfxx][epaper]") {
    install_isr_service();
    event_counts counts;
    // Nothing drives the line, so it reads idle when the refresh starts.
    recording_epaper_panel display(122, 250, busy_test_gpio(), 1s);
    TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());

    TEST_ASSERT_TRUE(display.try_refresh().has_value());
    auto started = display.try_start_refresh();
    TEST_ASSERT_TRUE(started.has_value());
    TEST_ASSERT_TRUE(started->try_wait().has_value());
    TEST_ASSERT_TRUE(display.try_write(mono_framebuffer::make(122, 250).value()).has_value());

    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(2, counts.done.load());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());
}

TEST_CASE("epaper panel wait for a BUSY line that never releases times out", "[idfxx][epaper]") {
    install_isr_service();
    event_counts counts;
    // The line reads low, the busy level of this panel.
    std::optional<idfxx::future<void>> started;
    {
        recording_epaper_panel display(122, 250, busy_test_gpio(), 1s, idfxx::gpio::level::low);
        display.skip_busy_wait = true;
        TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());
        auto r = display.try_start_refresh();
        TEST_ASSERT_TRUE(r.has_value());
        started = *r;

        const auto start = std::chrono::steady_clock::now();
        auto waited = started->try_wait_for(200ms);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        TEST_ASSERT_FALSE(waited.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::timeout), waited.error().value());
        TEST_ASSERT_GREATER_OR_EQUAL_INT32(200, static_cast<int32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()));
    }

    // The future outlives the panel and still reads the line.
    auto waited = started->try_wait_for(100ms);
    TEST_ASSERT_FALSE(waited.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::timeout), waited.error().value());
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(0, counts.done.load());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());
}

TEST_CASE("epaper panel wait with a zero timeout does not block", "[idfxx][epaper]") {
    // The line reads low, the busy level of this panel.
    recording_epaper_panel display(122, 250, busy_test_gpio(), 1s, idfxx::gpio::level::low);
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) {
        auto waited = display.wait_busy(0ms);
        TEST_ASSERT_FALSE(waited.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::timeout), waited.error().value());
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    // One tick for each wait would take 100 ticks.
    TEST_ASSERT_LESS_THAN_INT32(50 * portTICK_PERIOD_MS, static_cast<int32_t>(elapsed.count()));
}

TEST_CASE("epaper panel posts refresh_timeout when nothing waits for a stuck BUSY line", "[idfxx][epaper]") {
    install_isr_service();
    event_counts counts;
    // The line reads low, the busy level of this panel.
    recording_epaper_panel display(122, 250, busy_test_gpio(), 200ms, idfxx::gpio::level::low);
    display.skip_busy_wait = true;
    TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());

    // Each refresh posts the event once, after the panel's busy timeout.
    for (int i = 0; i < 2; ++i) {
        TEST_ASSERT_TRUE(display.try_start_refresh().has_value());
        idfxx::delay(100ms);
        TEST_ASSERT_EQUAL(i, counts.timeout.load());
        idfxx::delay(400ms);
        TEST_ASSERT_EQUAL(i + 1, counts.timeout.load());
    }
    TEST_ASSERT_EQUAL(0, counts.done.load());
}

TEST_CASE("epaper panel wait that times out does not end the refresh", "[idfxx][epaper]") {
    install_isr_service();
    event_counts counts;
    recording_epaper_panel display(122, 250, busy_test_gpio(), 300ms, idfxx::gpio::level::low);
    display.skip_busy_wait = true;
    TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());

    auto started = display.try_start_refresh();
    TEST_ASSERT_TRUE(started.has_value());
    TEST_ASSERT_FALSE(started->try_wait_for(50ms).has_value());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());
    idfxx::delay(500ms);
    TEST_ASSERT_EQUAL(1, counts.timeout.load());
    TEST_ASSERT_EQUAL(0, counts.done.load());
}

TEST_CASE("epaper panel posts no refresh_timeout after a refresh finishes", "[idfxx][epaper]") {
    install_isr_service();
    event_counts counts;
    // Nothing drives the line, so it reads idle when the refresh starts.
    recording_epaper_panel display(122, 250, busy_test_gpio(), 100ms);
    TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());

    TEST_ASSERT_TRUE(display.try_refresh().has_value());
    idfxx::delay(300ms);
    TEST_ASSERT_EQUAL(1, counts.done.load());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());
}

TEST_CASE("epaper panel hardware reset ends the refresh without refresh_timeout", "[idfxx][epaper]") {
    install_isr_service();
    event_counts counts;
    recording_epaper_panel display(122, 250, busy_test_gpio(), 100ms, idfxx::gpio::level::low, reset_test_gpio());
    display.skip_busy_wait = true;
    TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());

    TEST_ASSERT_TRUE(display.try_start_refresh().has_value());
    TEST_ASSERT_FALSE(display.hardware_reset(1ms).has_value());
    idfxx::delay(300ms);
    TEST_ASSERT_EQUAL(0, counts.done.load());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());
}

TEST_CASE("epaper panel posts no refresh_timeout after it is destroyed", "[idfxx][epaper]") {
    install_isr_service();
    event_counts counts;
    {
        recording_epaper_panel display(122, 250, busy_test_gpio(), 100ms, idfxx::gpio::level::low);
        display.skip_busy_wait = true;
        TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());
        TEST_ASSERT_TRUE(display.try_start_refresh().has_value());
    }
    idfxx::delay(300ms);
    TEST_ASSERT_EQUAL(0, counts.done.load());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());
}

TEST_CASE("epaper panel accepts a busy timeout of any length", "[idfxx][epaper]") {
    install_isr_service();
    event_counts counts;
    recording_epaper_panel display(
        122, 250, busy_test_gpio(), std::chrono::milliseconds::max(), idfxx::gpio::level::low
    );
    display.skip_busy_wait = true;
    TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());

    TEST_ASSERT_TRUE(display.try_start_refresh().has_value());
    idfxx::delay(100ms);
    TEST_ASSERT_EQUAL(0, counts.done.load());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());
}

TEST_CASE("epaper panel move assignment keeps the source's refresh events", "[idfxx][epaper]") {
    event_counts source_counts;
    event_counts target_counts;

    recording_epaper_panel source(122, 250);
    recording_epaper_panel target(122, 250);
    TEST_ASSERT_TRUE(source.enable_refresh_events(source_counts.loop).has_value());
    TEST_ASSERT_TRUE(target.enable_refresh_events(target_counts.loop).has_value());

    target = std::move(source);
    TEST_ASSERT_TRUE(target.try_refresh().has_value());

    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(1, source_counts.done.load());
    TEST_ASSERT_EQUAL(0, target_counts.done.load());
}

TEST_CASE("epaper panel refresh events can be enabled only once", "[idfxx][epaper]") {
    auto loop = idfxx::event_loop::make({.name = "epaper_events"}).value();
    recording_epaper_panel display(122, 250);
    TEST_ASSERT_TRUE(display.enable_refresh_events(loop).has_value());
    auto again = display.enable_refresh_events(loop);
    TEST_ASSERT_FALSE(again.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), again.error().value());
}

TEST_CASE("epaper panel posts refresh_done when BUSY releases", "[idfxx][epaper][hw]") {
    install_isr_service();
    auto pin = busy_test_gpio();
    event_counts counts;
    recording_epaper_panel display(122, 250, pin, 1s);
    display.busy_driver = pin;
    TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());

    // The refresh asserts BUSY, so nothing is posted until the line releases.
    auto started = display.try_start_refresh();
    TEST_ASSERT_TRUE(started.has_value());
    idfxx::delay(20ms);
    TEST_ASSERT_FALSE(started->done());
    TEST_ASSERT_EQUAL(0, counts.done.load());

    pin.set_level(idfxx::gpio::level::low);
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(started->done());
    TEST_ASSERT_EQUAL(1, counts.done.load());

    // A later edge on the line does not post again.
    pin.set_level(idfxx::gpio::level::high);
    pin.set_level(idfxx::gpio::level::low);
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(1, counts.done.load());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());
}

TEST_CASE("epaper panel posts refresh_done if the interrupt missed the release of BUSY", "[idfxx][epaper][hw]") {
    install_isr_service();
    auto pin = busy_test_gpio();
    event_counts counts;
    recording_epaper_panel display(122, 250, pin, 1s);
    display.busy_driver = pin;
    TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());
    TEST_ASSERT_TRUE(display.try_start_refresh().has_value());

    // Nothing waits for the refresh. Clear the interrupt status that the release sets, before the
    // interrupt runs. A light sleep in which the line releases can leave this state. This task
    // installed the ISR service, so the critical section holds off the interrupt.
    portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    portENTER_CRITICAL(&mux);
    pin.set_level(idfxx::gpio::level::low);
    esp_rom_delay_us(5);
    gpio_ll_clear_intr_status(&GPIO, 1u << busy_test_pin);
    portEXIT_CRITICAL(&mux);

    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(1, counts.done.load());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());
}

TEST_CASE("epaper panel posts refresh_done with another handler on the BUSY pin", "[idfxx][epaper][hw]") {
    install_isr_service();
    auto pin = busy_test_gpio();
    // The interrupt of the pin is already enabled. If the panel changed the trigger to the idle
    // level first, the interrupt would run without end.
    pin.set_intr_type(idfxx::gpio::intr_type::anyedge);
    auto other = pin.try_isr_handler_add([]() {});
    TEST_ASSERT_TRUE(other.has_value());
    idfxx::gpio::unique_isr_handle other_handle{*other};
    event_counts counts;
    recording_epaper_panel display(122, 250, pin, 1s);
    display.busy_driver = pin;
    TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());

    TEST_ASSERT_TRUE(display.try_start_refresh().has_value());
    idfxx::delay(20ms);
    TEST_ASSERT_EQUAL(0, counts.done.load());
    pin.set_level(idfxx::gpio::level::low);
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(1, counts.done.load());
}

TEST_CASE("epaper panel future waits until BUSY releases", "[idfxx][epaper][hw]") {
    install_isr_service();
    auto pin = busy_test_gpio();
    auto loop = idfxx::event_loop::make({.name = "epaper_events"}).value();
    recording_epaper_panel display(122, 250, pin, 1s);
    display.busy_driver = pin;
    TEST_ASSERT_TRUE(display.enable_refresh_events(loop).has_value());

    // A timer releases the line while the future waits.
    TimerHandle_t timer = xTimerCreate("epaper_release", pdMS_TO_TICKS(50), pdFALSE, &pin, [](TimerHandle_t t) {
        static_cast<idfxx::gpio*>(pvTimerGetTimerID(t))->set_level(idfxx::gpio::level::low);
    });
    TEST_ASSERT_NOT_NULL(timer);

    auto started = display.try_start_refresh();
    TEST_ASSERT_TRUE(started.has_value());
    const auto start = std::chrono::steady_clock::now();
    TEST_ASSERT_EQUAL(pdPASS, xTimerStart(timer, 0));
    TEST_ASSERT_TRUE(started->try_wait().has_value());
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    xTimerDelete(timer, portMAX_DELAY);

    TEST_ASSERT_GREATER_OR_EQUAL_INT32(40, static_cast<int32_t>(elapsed.count()));
    TEST_ASSERT_LESS_THAN_INT32(500, static_cast<int32_t>(elapsed.count()));
}

TEST_CASE("epaper panel hardware reset ends the refresh without refresh_done", "[idfxx][epaper][hw]") {
    install_isr_service();
    auto pin = busy_test_gpio();
    event_counts counts;
    recording_epaper_panel display(122, 250, pin, 100ms, idfxx::gpio::level::high, reset_test_gpio());
    display.busy_driver = pin;
    TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());

    auto started = display.try_start_refresh();
    TEST_ASSERT_TRUE(started.has_value());
    // BUSY stays asserted, so the wait at the end of the reset times out.
    auto reset_result = display.hardware_reset(1ms);
    TEST_ASSERT_FALSE(reset_result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::timeout), reset_result.error().value());

    // The release after the reset does not end a refresh.
    pin.set_level(idfxx::gpio::level::low);
    idfxx::delay(50ms);
    TEST_ASSERT_TRUE(display.wait_busy().has_value());
    TEST_ASSERT_EQUAL(0, counts.done.load());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());
}

TEST_CASE("epaper panel posts no refresh_done after refresh_timeout", "[idfxx][epaper][hw]") {
    install_isr_service();
    auto pin = busy_test_gpio();
    event_counts counts;
    recording_epaper_panel display(122, 250, pin, 200ms);
    display.busy_driver = pin;
    TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());

    // A wait that is shorter than the panel's busy timeout does not end the refresh.
    auto started = display.try_start_refresh();
    TEST_ASSERT_TRUE(started.has_value());
    TEST_ASSERT_FALSE(started->try_wait_for(20ms).has_value());
    pin.set_level(idfxx::gpio::level::low);
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(1, counts.done.load());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());

    // The line releases after the refresh has timed out.
    TEST_ASSERT_TRUE(display.try_start_refresh().has_value());
    idfxx::delay(300ms);
    TEST_ASSERT_EQUAL(1, counts.timeout.load());
    pin.set_level(idfxx::gpio::level::low);
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(1, counts.done.load());
    TEST_ASSERT_EQUAL(1, counts.timeout.load());
}

TEST_CASE("epaper panel future completes after the panel is destroyed", "[idfxx][epaper][hw]") {
    install_isr_service();
    auto pin = busy_test_gpio();
    event_counts counts;

    std::optional<idfxx::future<void>> started;
    {
        recording_epaper_panel display(122, 250, pin, 1s);
        display.busy_driver = pin;
        TEST_ASSERT_TRUE(display.enable_refresh_events(counts.loop).has_value());
        auto r = display.try_start_refresh();
        TEST_ASSERT_TRUE(r.has_value());
        started = *r;
    }

    // The destroyed panel removed its interrupt. The future still reads the
    // line, and no event is posted.
    TEST_ASSERT_FALSE(started->done());
    pin.set_level(idfxx::gpio::level::low);
    TEST_ASSERT_TRUE(started->try_wait_for(500ms).has_value());
    idfxx::delay(50ms);
    TEST_ASSERT_EQUAL(0, counts.done.load());
    TEST_ASSERT_EQUAL(0, counts.timeout.load());
}
#endif

TEST_CASE("epaper panel restore_baseline keeps the next partial refresh partial", "[idfxx][epaper]") {
    recording_epaper_panel display(128, 64);
    auto fb = mono_framebuffer::make(128, 64).value();

    // A fresh panel has no baseline. Restoring one calls the driver (after
    // settling) and keeps the next partial refresh partial.
    TEST_ASSERT_TRUE(display.try_restore_baseline(fb).has_value());
    TEST_ASSERT_EQUAL(1, display.restores);
    TEST_ASSERT_EQUAL(1, display.waits);
    TEST_ASSERT_EQUAL(0, display.hooks_before_last_wait);
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(1, display.refreshes.size());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::partial), std::to_underlying(display.refreshes[0]));

    // Wake loses the baseline; restoring re-establishes it.
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    TEST_ASSERT_TRUE(display.try_wake().has_value());
    TEST_ASSERT_TRUE(display.try_restore_baseline(fb).has_value());
    TEST_ASSERT_EQUAL(2, display.restores);
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(2, display.refreshes.size());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::partial), std::to_underlying(display.refreshes[1]));
}

TEST_CASE("epaper panel restore_baseline validates state and dimensions", "[idfxx][epaper]") {
    recording_epaper_panel display(128, 64);
    auto fb = mono_framebuffer::make(128, 64).value();

    // Asleep.
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    auto asleep = display.try_restore_baseline(fb);
    TEST_ASSERT_FALSE(asleep.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), asleep.error().value());
    TEST_ASSERT_TRUE(display.try_wake().has_value());

    // Not in mono mode.
    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::gray4).has_value());
    auto gray = display.try_restore_baseline(fb);
    TEST_ASSERT_FALSE(gray.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_state), gray.error().value());
    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::mono).has_value());

    // The framebuffer must be exactly panel-sized.
    auto narrow = mono_framebuffer::make(120, 64).value();
    auto bad_width = display.try_restore_baseline(narrow);
    TEST_ASSERT_FALSE(bad_width.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), bad_width.error().value());
    auto short_fb = mono_framebuffer::make(128, 32).value();
    auto bad_height = display.try_restore_baseline(short_fb);
    TEST_ASSERT_FALSE(bad_height.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), bad_height.error().value());

    // The driver was not called for any of the rejected calls, and no
    // baseline was recorded.
    TEST_ASSERT_EQUAL(0, display.restores);
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes.back()));

    // A rejected call leaves an existing baseline in place.
    TEST_ASSERT_FALSE(display.try_restore_baseline(narrow).has_value());
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::partial), std::to_underlying(display.refreshes.back()));
}

TEST_CASE("epaper panel restore_baseline reports drivers without support", "[idfxx][epaper]") {
    recording_epaper_panel display(128, 64);
    display.restore_unsupported = true;
    auto fb = mono_framebuffer::make(128, 64).value();

    auto unsupported = display.try_restore_baseline(fb);
    TEST_ASSERT_FALSE(unsupported.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::not_supported), unsupported.error().value());
    TEST_ASSERT_EQUAL(1, display.restores);

    // No baseline: the next partial refresh is still promoted to full.
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes.back()));
}

TEST_CASE("epaper panel restore_baseline failure invalidates the baseline", "[idfxx][epaper]") {
    recording_epaper_panel display(128, 64);
    auto fb = mono_framebuffer::make(128, 64).value();

    // Establish a baseline first.
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::full).has_value());
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::partial), std::to_underlying(display.refreshes.back()));

    // A failed restore may leave the controller RAM half-written, so the
    // existing baseline is dropped too.
    display.restore_error = idfxx::errc::timeout;
    auto failed = display.try_restore_baseline(fb);
    TEST_ASSERT_FALSE(failed.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::timeout), failed.error().value());
    TEST_ASSERT_EQUAL(1, display.restores);
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes.back()));

    // A successful retry restores it.
    display.restore_error.reset();
    TEST_ASSERT_TRUE(display.try_restore_baseline(fb).has_value());
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::partial), std::to_underlying(display.refreshes.back()));
}

TEST_CASE("epaper panel partial refresh is promoted to full after a failed refresh or clear", "[idfxx][epaper]") {
    recording_epaper_panel display(128, 64);
    TEST_ASSERT_TRUE(display.try_refresh().has_value());

    display.refresh_error = idfxx::errc::timeout;
    TEST_ASSERT_FALSE(display.try_refresh().has_value());
    display.refresh_error.reset();
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes.back()));

    display.clear_error = idfxx::errc::timeout;
    TEST_ASSERT_FALSE(display.try_clear().has_value());
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes.back()));
}

TEST_CASE("epaper panel is unusable after a failed color-mode change", "[idfxx][epaper]") {
    recording_epaper_panel display(128, 64);
    auto fb = mono_framebuffer::make(128, 64).value();
    const auto fail_change = [&] {
        display.color_mode_error = idfxx::errc::timeout;
        TEST_ASSERT_FALSE(display.try_set_color_mode(color_mode::gray4).has_value());
        display.color_mode_error.reset();
        TEST_ASSERT_EQUAL(std::to_underlying(color_mode::mono), std::to_underlying(display.color_mode()));
    };
    const auto check_unusable = [&] {
        const auto hooks = display.hooks();
        const auto invalid_state = std::to_underlying(idfxx::errc::invalid_state);
        auto write = display.try_write(fb);
        auto clear = display.try_clear();
        auto restore = display.try_restore_baseline(fb);
        auto refresh = display.try_refresh();
        TEST_ASSERT_FALSE(write.has_value() || clear.has_value() || restore.has_value() || refresh.has_value());
        TEST_ASSERT_EQUAL(invalid_state, write.error().value());
        TEST_ASSERT_EQUAL(invalid_state, clear.error().value());
        TEST_ASSERT_EQUAL(invalid_state, restore.error().value());
        TEST_ASSERT_EQUAL(invalid_state, refresh.error().value());
        TEST_ASSERT_EQUAL(hooks, display.hooks());
        TEST_ASSERT_FALSE(display.usable());
    };
    TEST_ASSERT_TRUE(display.usable());
    TEST_ASSERT_TRUE(display.try_refresh().has_value());

    // A change to the mode that the panel still reports configures the controller again.
    fail_change();
    check_unusable();
    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::mono).has_value());
    TEST_ASSERT_EQUAL(2, display.color_mode_changes);
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes.back()));

    // A wake does too, also after a sleep.
    fail_change();
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    TEST_ASSERT_TRUE(display.try_wake().has_value());
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());
    TEST_ASSERT_TRUE(display.try_set_color_mode(color_mode::mono).has_value());
    TEST_ASSERT_EQUAL(3, display.color_mode_changes);
}

TEST_CASE("epaper panel counts as asleep after a wake that failed after the reset", "[idfxx][epaper]") {
    // Without a reset line, the wake changes nothing.
    recording_epaper_panel no_reset(128, 64);
    no_reset.wake_error = idfxx::errc::invalid_state;
    TEST_ASSERT_TRUE(no_reset.try_refresh().has_value());
    TEST_ASSERT_FALSE(no_reset.try_wake().has_value());
    TEST_ASSERT_FALSE(no_reset.asleep());
    TEST_ASSERT_TRUE(no_reset.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::partial), std::to_underlying(no_reset.refreshes.back()));

    // The stub does not drive the reset line.
    auto reset = idfxx::gpio::make(5).value();
    recording_epaper_panel display(128, 64, idfxx::gpio::nc(), 1s, idfxx::gpio::level::high, reset);
    display.wake_error = idfxx::errc::timeout;
    TEST_ASSERT_TRUE(display.try_refresh().has_value());
    TEST_ASSERT_FALSE(display.try_wake().has_value());
    TEST_ASSERT_TRUE(display.asleep());
    TEST_ASSERT_FALSE(display.usable());
    TEST_ASSERT_FALSE(display.try_refresh().has_value());

    // The controller can still be active, so a sleep reaches the driver, once.
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    TEST_ASSERT_EQUAL(1, display.sleeps);
    TEST_ASSERT_FALSE(display.try_wake().has_value());
    display.shut_down();
    display.shut_down();
    TEST_ASSERT_EQUAL(2, display.sleeps);

    display.wake_error.reset();
    TEST_ASSERT_TRUE(display.try_wake().has_value());
    TEST_ASSERT_FALSE(display.asleep());
    TEST_ASSERT_TRUE(display.try_refresh(refresh_mode::partial).has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(refresh_mode::full), std::to_underlying(display.refreshes.back()));
}

TEST_CASE("epaper panel wake resets a controller that never releases BUSY", "[idfxx][epaper]") {
    using namespace std::chrono_literals;
    auto pin = idfxx::gpio::make(4).value();
    TEST_ASSERT_TRUE(pin.try_set_direction(idfxx::gpio::mode::input_output).has_value());
    pin.set_level(idfxx::gpio::level::low);
    // The line reads low, the busy level of this panel.
    recording_epaper_panel display(128, 64, pin, 100ms, idfxx::gpio::level::low, idfxx::gpio::make(5).value());

    const auto start = std::chrono::steady_clock::now();
    TEST_ASSERT_TRUE(display.try_wake().has_value());
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(100, static_cast<int32_t>(waited.count()));
    TEST_ASSERT_EQUAL(1, display.wakes);
    TEST_ASSERT_TRUE(display.usable());

    // After a wake that failed, a sleep reaches the driver without a wait for the line.
    display.wake_error = idfxx::errc::timeout;
    TEST_ASSERT_FALSE(display.try_wake().has_value());
    const size_t waits = display.waits;
    TEST_ASSERT_TRUE(display.try_sleep().has_value());
    TEST_ASSERT_EQUAL(1, display.sleeps);
    TEST_ASSERT_EQUAL(waits, display.waits);
}

TEST_CASE("epaper panel finishes each update once, before the next operation", "[idfxx][epaper]") {
    recording_epaper_panel display(128, 64);
    auto fb = mono_framebuffer::make(128, 64).value();
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());
    TEST_ASSERT_EQUAL(0, display.finishes);

    TEST_ASSERT_TRUE(display.try_refresh().has_value());
    TEST_ASSERT_EQUAL(1, display.finishes);
    TEST_ASSERT_TRUE(display.try_start_refresh().has_value());
    TEST_ASSERT_EQUAL(1, display.finishes);
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());
    TEST_ASSERT_EQUAL(2, display.finishes);

    // Work that fails stays outstanding. The operation does not reach the driver.
    TEST_ASSERT_TRUE(display.try_start_refresh().has_value());
    display.finish_error = idfxx::errc::timeout;
    auto write = display.try_write(fb);
    TEST_ASSERT_FALSE(write.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::timeout), write.error().value());
    TEST_ASSERT_EQUAL(3, display.mono_writes.size());
    display.finish_error.reset();
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());
    TEST_ASSERT_EQUAL(4, display.finishes);
    TEST_ASSERT_EQUAL(4, display.mono_writes.size());

    // A wake discards an update that is still outstanding after the wait.
    TEST_ASSERT_TRUE(display.try_start_refresh().has_value());
    display.skip_busy_wait = true;
    TEST_ASSERT_TRUE(display.try_wake().has_value());
    display.skip_busy_wait = false;
    TEST_ASSERT_TRUE(display.try_write(fb).has_value());
    TEST_ASSERT_EQUAL(4, display.finishes);
}

TEST_CASE("epaper panel finishes a failed refresh only if its update had started", "[idfxx][epaper]") {
    recording_epaper_panel display(128, 64);
    display.refresh_error = idfxx::errc::timeout;
    TEST_ASSERT_FALSE(display.try_refresh().has_value());
    TEST_ASSERT_TRUE(display.try_clear().has_value());
    TEST_ASSERT_EQUAL(0, display.finishes);

    display.update_starts_early = true;
    TEST_ASSERT_FALSE(display.try_refresh().has_value());
    TEST_ASSERT_EQUAL(0, display.finishes);
    TEST_ASSERT_TRUE(display.try_clear().has_value());
    TEST_ASSERT_EQUAL(1, display.finishes);
}

TEST_CASE("epaper panel with a shadow frame finishes only an update that is done", "[idfxx][epaper]") {
    using namespace std::chrono_literals;
    auto pin = idfxx::gpio::make(4).value();
    TEST_ASSERT_TRUE(pin.try_set_direction(idfxx::gpio::mode::input_output).has_value());
    pin.set_level(idfxx::gpio::level::low);
    auto fb = mono_framebuffer::make(128, 64).value();

    // The line reads low, the busy level of this panel. The update is still running.
    recording_epaper_panel running(128, 64, pin, 100ms, idfxx::gpio::level::low);
    running.has_shadow_frame = true;
    running.skip_busy_wait = true;
    TEST_ASSERT_TRUE(running.try_start_refresh().has_value());
    running.skip_busy_wait = false;
    TEST_ASSERT_EQUAL(1, running.waits);
    TEST_ASSERT_TRUE(running.try_write(fb).has_value());
    TEST_ASSERT_TRUE(running.try_clear().has_value());
    TEST_ASSERT_EQUAL(1, running.waits);
    TEST_ASSERT_EQUAL(0, running.finishes);

    // The line reads idle. The update is done.
    recording_epaper_panel done(128, 64, pin, 100ms, idfxx::gpio::level::high);
    done.has_shadow_frame = true;
    TEST_ASSERT_TRUE(done.try_start_refresh().has_value());
    TEST_ASSERT_TRUE(done.try_write(fb).has_value());
    TEST_ASSERT_TRUE(done.try_clear().has_value());
    TEST_ASSERT_EQUAL(1, done.finishes);
}

TEST_CASE("epaper panel shut_down finishes the update and puts the panel to sleep once", "[idfxx][epaper]") {
    recording_epaper_panel display(128, 64);
    TEST_ASSERT_TRUE(display.try_start_refresh().has_value());
    display.shut_down();
    display.shut_down();
    TEST_ASSERT_EQUAL(1, display.finishes);
    TEST_ASSERT_EQUAL(1, display.sleeps);
    TEST_ASSERT_TRUE(display.asleep());

    // Without an update, it does not wait. A controller that never answered can hold BUSY.
    recording_epaper_panel idle(128, 64);
    idle.shut_down();
    TEST_ASSERT_EQUAL(0, idle.waits);
    TEST_ASSERT_EQUAL(1, idle.sleeps);

    // An error does not keep the panel awake.
    recording_epaper_panel failing(128, 64);
    TEST_ASSERT_TRUE(failing.try_start_refresh().has_value());
    failing.finish_error = idfxx::errc::timeout;
    failing.shut_down();
    TEST_ASSERT_EQUAL(1, failing.sleeps);
    TEST_ASSERT_TRUE(failing.asleep());
}

TEST_CASE("epaper framebuffers reject a size that overflows", "[idfxx][epaper]") {
    const auto invalid_arg = std::to_underlying(idfxx::errc::invalid_arg);
    // The number of bytes wraps to zero, or to a small value.
    for (auto [width, height] :
         {std::pair<size_t, size_t>{524288, 65536}, {SIZE_MAX, SIZE_MAX}, {SIZE_MAX - 6, 16}, {8, SIZE_MAX}}) {
        if (width != 8) {
            auto mono = mono_framebuffer::make(width, height);
            TEST_ASSERT_FALSE(mono.has_value());
            TEST_ASSERT_EQUAL(invalid_arg, mono.error().value());
        }
        auto gray = gray4_framebuffer::make(width, height);
        TEST_ASSERT_FALSE(gray.has_value());
        TEST_ASSERT_EQUAL(invalid_arg, gray.error().value());
        auto color = color6_framebuffer::make(width, height);
        TEST_ASSERT_FALSE(color.has_value());
        TEST_ASSERT_EQUAL(invalid_arg, color.error().value());
    }
}

TEST_CASE("epaper panel display dimensions equal the panel dimensions", "[idfxx][epaper]") {
    recording_epaper_panel display(122, 250);
    TEST_ASSERT_EQUAL(122, display.display_width());
    TEST_ASSERT_EQUAL(250, display.display_height());
    TEST_ASSERT_EQUAL(display.width(), display.display_width());
    TEST_ASSERT_EQUAL(display.height(), display.display_height());
}

// =============================================================================
// to_string / formatter tests
// =============================================================================

TEST_CASE("refresh_mode to_string and formatter", "[idfxx][epaper]") {
    TEST_ASSERT_EQUAL_STRING("full", idfxx::to_string(refresh_mode::full).c_str());
    TEST_ASSERT_EQUAL_STRING("partial", idfxx::to_string(refresh_mode::partial).c_str());
    TEST_ASSERT_EQUAL_STRING("unknown(99)", idfxx::to_string(static_cast<refresh_mode>(99)).c_str());
#ifdef CONFIG_IDFXX_STD_FORMAT
    auto s = std::format("{}", refresh_mode::fast);
    TEST_ASSERT_EQUAL_STRING("fast", s.c_str());
#endif
}

TEST_CASE("color_mode to_string and formatter", "[idfxx][epaper]") {
    TEST_ASSERT_EQUAL_STRING("mono", idfxx::to_string(color_mode::mono).c_str());
    TEST_ASSERT_EQUAL_STRING("color6", idfxx::to_string(color_mode::color6).c_str());
    TEST_ASSERT_EQUAL_STRING("unknown(99)", idfxx::to_string(static_cast<color_mode>(99)).c_str());
#ifdef CONFIG_IDFXX_STD_FORMAT
    auto s = std::format("{}", color_mode::gray4);
    TEST_ASSERT_EQUAL_STRING("gray4", s.c_str());
#endif
}

TEST_CASE("border to_string and formatter", "[idfxx][epaper]") {
    TEST_ASSERT_EQUAL_STRING("white", idfxx::to_string(border::white).c_str());
    TEST_ASSERT_EQUAL_STRING("hold", idfxx::to_string(border::hold).c_str());
    TEST_ASSERT_EQUAL_STRING("unknown(99)", idfxx::to_string(static_cast<border>(99)).c_str());
#ifdef CONFIG_IDFXX_STD_FORMAT
    auto s = std::format("{}", border::black);
    TEST_ASSERT_EQUAL_STRING("black", s.c_str());
#endif
}

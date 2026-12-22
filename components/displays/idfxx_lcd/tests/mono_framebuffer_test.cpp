// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx::lcd::mono_framebuffer
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "idfxx/lcd/mono_framebuffer"
#include "recording_panel.hpp"
#include "unity.h"

#include <system_error>
#include <type_traits>
#include <utility>

using namespace idfxx::lcd;
using idfxx_lcd_test::assert_error;
using idfxx_lcd_test::recording_panel;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// mono_framebuffer is a regular value type: copyable and movable
static_assert(std::is_copy_constructible_v<mono_framebuffer>);
static_assert(std::is_copy_assignable_v<mono_framebuffer>);
static_assert(std::is_move_constructible_v<mono_framebuffer>);
static_assert(std::is_move_assignable_v<mono_framebuffer>);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

TEST_CASE("mono_framebuffer::make rejects invalid dimensions", "[idfxx][lcd]") {
    // The number of bytes wraps to zero, or to a small value.
    for (auto [width, height] : {std::pair<size_t, size_t>{65536, 524288}, {SIZE_MAX, 16}, {SIZE_MAX, SIZE_MAX - 7}}) {
        auto too_large = mono_framebuffer::make(width, height);
        TEST_ASSERT_FALSE(too_large.has_value());
        TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), too_large.error().value());
    }

    auto zero_width = mono_framebuffer::make(0, 64);
    TEST_ASSERT_FALSE(zero_width.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), zero_width.error().value());

    auto zero_height = mono_framebuffer::make(128, 0);
    TEST_ASSERT_FALSE(zero_height.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), zero_height.error().value());

    auto unaligned_height = mono_framebuffer::make(128, 12);
    TEST_ASSERT_FALSE(unaligned_height.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), unaligned_height.error().value());
}

TEST_CASE("mono_framebuffer::make creates a cleared framebuffer", "[idfxx][lcd]") {
    auto fb = mono_framebuffer::make(128, 64);
    TEST_ASSERT_TRUE(fb.has_value());

    TEST_ASSERT_EQUAL(128, fb->width());
    TEST_ASSERT_EQUAL(64, fb->height());
    TEST_ASSERT_EQUAL(128 * 64 / 8, fb->data().size());

    for (uint8_t byte : fb->data()) {
        TEST_ASSERT_EQUAL(0x00, byte);
    }
}

TEST_CASE("mono_framebuffer set_pixel uses page-packed layout", "[idfxx][lcd]") {
    constexpr size_t width = 128;
    auto fb = mono_framebuffer::make(width, 64);
    TEST_ASSERT_TRUE(fb.has_value());

    // Pixel (3, 10) is in page 1 (rows 8-15), bit 2 of byte width + 3.
    fb->set_pixel(3, 10, true);
    TEST_ASSERT_EQUAL(0x04, fb->data()[width + 3]);

    // Pixel (0, 0) is bit 0 of byte 0.
    fb->set_pixel(0, 0, true);
    TEST_ASSERT_EQUAL(0x01, fb->data()[0]);

    // Pixel (127, 63) is bit 7 of the last byte.
    fb->set_pixel(127, 63, true);
    TEST_ASSERT_EQUAL(0x80, fb->data()[7 * width + 127]);

    // Clearing a pixel resets its bit.
    fb->set_pixel(3, 10, false);
    TEST_ASSERT_EQUAL(0x00, fb->data()[width + 3]);
}

TEST_CASE("mono_framebuffer set/get pixel round trip", "[idfxx][lcd]") {
    auto fb = mono_framebuffer::make(16, 16);
    TEST_ASSERT_TRUE(fb.has_value());

    TEST_ASSERT_FALSE(fb->get_pixel(5, 9));
    fb->set_pixel(5, 9, true);
    TEST_ASSERT_TRUE(fb->get_pixel(5, 9));

    // Neighboring pixels are unaffected.
    TEST_ASSERT_FALSE(fb->get_pixel(4, 9));
    TEST_ASSERT_FALSE(fb->get_pixel(6, 9));
    TEST_ASSERT_FALSE(fb->get_pixel(5, 8));
    TEST_ASSERT_FALSE(fb->get_pixel(5, 10));

    fb->set_pixel(5, 9, false);
    TEST_ASSERT_FALSE(fb->get_pixel(5, 9));
}

TEST_CASE("mono_framebuffer out-of-range pixels are ignored", "[idfxx][lcd]") {
    auto fb = mono_framebuffer::make(16, 16);
    TEST_ASSERT_TRUE(fb.has_value());

    // Out-of-range writes are silently ignored...
    fb->set_pixel(16, 0, true);
    fb->set_pixel(0, 16, true);
    fb->set_pixel(1000, 1000, true);

    // ...and out-of-range reads return false.
    TEST_ASSERT_FALSE(fb->get_pixel(16, 0));
    TEST_ASSERT_FALSE(fb->get_pixel(0, 16));

    for (uint8_t byte : fb->data()) {
        TEST_ASSERT_EQUAL(0x00, byte);
    }
}

TEST_CASE("mono_framebuffer fill and clear", "[idfxx][lcd]") {
    auto fb = mono_framebuffer::make(32, 8);
    TEST_ASSERT_TRUE(fb.has_value());

    fb->fill(true);
    for (uint8_t byte : fb->data()) {
        TEST_ASSERT_EQUAL(0xFF, byte);
    }
    TEST_ASSERT_TRUE(fb->get_pixel(31, 7));

    fb->clear();
    for (uint8_t byte : fb->data()) {
        TEST_ASSERT_EQUAL(0x00, byte);
    }
    TEST_ASSERT_FALSE(fb->get_pixel(31, 7));
}

TEST_CASE("panel write draws the full mono frame", "[idfxx][lcd]") {
    auto fb = mono_framebuffer::make(128, 64);
    TEST_ASSERT_TRUE(fb.has_value());

    recording_panel display(1);
    TEST_ASSERT_TRUE(display.try_write(*fb).has_value());

    TEST_ASSERT_EQUAL(1, display.draws.size());
    TEST_ASSERT_EQUAL(0, display.draws[0].x_start);
    TEST_ASSERT_EQUAL(0, display.draws[0].y_start);
    TEST_ASSERT_EQUAL(128, display.draws[0].x_end);
    TEST_ASSERT_EQUAL(64, display.draws[0].y_end);
    TEST_ASSERT_EQUAL_PTR(fb->data().data(), display.draws[0].data);
    TEST_ASSERT_EQUAL(128 * 64 / 8, display.draws[0].size);
}

TEST_CASE("panel write places a mono frame at a page-aligned offset", "[idfxx][lcd]") {
    auto fb = mono_framebuffer::make(64, 16);
    TEST_ASSERT_TRUE(fb.has_value());

    recording_panel display(1);

    // A band written lower down and to the right.
    TEST_ASSERT_TRUE(display.try_write(*fb, 4, 24).has_value());
    TEST_ASSERT_EQUAL(1, display.draws.size());
    TEST_ASSERT_EQUAL(4, display.draws[0].x_start);
    TEST_ASSERT_EQUAL(24, display.draws[0].y_start);
    TEST_ASSERT_EQUAL(68, display.draws[0].x_end);
    TEST_ASSERT_EQUAL(40, display.draws[0].y_end);
    TEST_ASSERT_EQUAL_PTR(fb->data().data(), display.draws[0].data);
    TEST_ASSERT_EQUAL(64 * 16 / 8, display.draws[0].size);

    // A destination row inside a page is rejected without drawing.
    display.draws.clear();
    auto unaligned = display.try_write(*fb, 0, 12);
    TEST_ASSERT_FALSE(unaligned.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), unaligned.error().value());
    TEST_ASSERT_EQUAL(0, display.draws.size());
}

TEST_CASE("panel write_rows sends one page-aligned mono transfer", "[idfxx][lcd]") {
    auto fb = mono_framebuffer::make(128, 64);
    TEST_ASSERT_TRUE(fb.has_value());

    recording_panel display(1);

    // Rows [26, 30) are expanded to page 3 (rows 24-31): one full-width draw.
    TEST_ASSERT_TRUE(display.try_write_rows(*fb, 26, 30).has_value());
    TEST_ASSERT_EQUAL(1, display.draws.size());
    TEST_ASSERT_EQUAL(0, display.draws[0].x_start);
    TEST_ASSERT_EQUAL(24, display.draws[0].y_start);
    TEST_ASSERT_EQUAL(128, display.draws[0].x_end);
    TEST_ASSERT_EQUAL(32, display.draws[0].y_end);
    TEST_ASSERT_EQUAL_PTR(fb->data().data() + 3 * 128, display.draws[0].data);
    TEST_ASSERT_EQUAL(128, display.draws[0].size);

    // With a destination offset, framebuffer row r is drawn at display row y + r.
    display.draws.clear();
    TEST_ASSERT_TRUE(display.try_write_rows(*fb, 26, 30, 2, 8).has_value());
    TEST_ASSERT_EQUAL(1, display.draws.size());
    TEST_ASSERT_EQUAL(2, display.draws[0].x_start);
    TEST_ASSERT_EQUAL(32, display.draws[0].y_start);
    TEST_ASSERT_EQUAL(130, display.draws[0].x_end);
    TEST_ASSERT_EQUAL(40, display.draws[0].y_end);
    TEST_ASSERT_EQUAL_PTR(fb->data().data() + 3 * 128, display.draws[0].data);
    TEST_ASSERT_EQUAL(128, display.draws[0].size);

    // Invalid row ranges are rejected.
    auto empty = display.try_write_rows(*fb, 30, 30);
    TEST_ASSERT_FALSE(empty.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), empty.error().value());

    auto overflow = display.try_write_rows(*fb, 0, 65);
    TEST_ASSERT_FALSE(overflow.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), overflow.error().value());

    // A destination row inside a page is also rejected.
    auto unaligned = display.try_write_rows(*fb, 26, 30, 0, 4);
    TEST_ASSERT_FALSE(unaligned.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), unaligned.error().value());
}

TEST_CASE("panel write_region sends one mono transfer per page", "[idfxx][lcd]") {
    auto fb = mono_framebuffer::make(128, 64);
    TEST_ASSERT_TRUE(fb.has_value());

    recording_panel display(1);

    // Columns [3, 5) over rows [10, 26): pages 1-3 (rows 8-32), one draw each.
    TEST_ASSERT_TRUE(display.try_write_region(*fb, 3, 10, 5, 26).has_value());
    TEST_ASSERT_EQUAL(3, display.draws.size());
    for (size_t i = 0; i < 3; ++i) {
        size_t page = 1 + i;
        TEST_ASSERT_EQUAL(3, display.draws[i].x_start);
        TEST_ASSERT_EQUAL(page * 8, display.draws[i].y_start);
        TEST_ASSERT_EQUAL(5, display.draws[i].x_end);
        TEST_ASSERT_EQUAL((page + 1) * 8, display.draws[i].y_end);
        TEST_ASSERT_EQUAL_PTR(fb->data().data() + page * 128 + 3, display.draws[i].data);
        TEST_ASSERT_EQUAL(2, display.draws[i].size);
    }

    // With a destination offset, framebuffer pixel (c, r) is drawn at (x + c, y + r).
    display.draws.clear();
    TEST_ASSERT_TRUE(display.try_write_region(*fb, 3, 10, 5, 26, 10, 16).has_value());
    TEST_ASSERT_EQUAL(3, display.draws.size());
    for (size_t i = 0; i < 3; ++i) {
        size_t page = 1 + i;
        TEST_ASSERT_EQUAL(13, display.draws[i].x_start);
        TEST_ASSERT_EQUAL(16 + page * 8, display.draws[i].y_start);
        TEST_ASSERT_EQUAL(15, display.draws[i].x_end);
        TEST_ASSERT_EQUAL(16 + (page + 1) * 8, display.draws[i].y_end);
        TEST_ASSERT_EQUAL_PTR(fb->data().data() + page * 128 + 3, display.draws[i].data);
        TEST_ASSERT_EQUAL(2, display.draws[i].size);
    }

    // A full-width region collapses to a single transfer.
    display.draws.clear();
    TEST_ASSERT_TRUE(display.try_write_region(*fb, 0, 0, 128, 64).has_value());
    TEST_ASSERT_EQUAL(1, display.draws.size());
    TEST_ASSERT_EQUAL(128 * 64 / 8, display.draws[0].size);

    // Invalid column ranges are rejected.
    auto empty = display.try_write_region(*fb, 5, 0, 5, 8);
    TEST_ASSERT_FALSE(empty.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), empty.error().value());

    auto overflow = display.try_write_region(*fb, 0, 0, 129, 8);
    TEST_ASSERT_FALSE(overflow.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), overflow.error().value());

    // A destination row inside a page is also rejected.
    auto unaligned = display.try_write_region(*fb, 3, 10, 5, 26, 0, 20);
    TEST_ASSERT_FALSE(unaligned.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(idfxx::errc::invalid_arg), unaligned.error().value());
}

TEST_CASE("panel rejects mono writes while a 1-bpp panel's axes are swapped", "[idfxx][lcd]") {
    auto fb = mono_framebuffer::make(128, 64);
    TEST_ASSERT_TRUE(fb.has_value());

    recording_panel display(1);
    TEST_ASSERT_TRUE(display.try_swap_xy(true).has_value());

    // The framebuffer's pages group rows, which the swapped panel cannot accept.
    assert_error(display.try_write(*fb), idfxx::errc::invalid_state);
    assert_error(display.try_write_rows(*fb, 8, 16), idfxx::errc::invalid_state);
    assert_error(display.try_write_region(*fb, 3, 10, 5, 26), idfxx::errc::invalid_state);
    TEST_ASSERT_EQUAL(0, display.draws.size());

    // An invalid argument is still reported as such.
    assert_error(display.try_write(*fb, 0, 4), idfxx::errc::invalid_arg);
    TEST_ASSERT_EQUAL(0, display.draws.size());

    // Unswapping the axes allows the writes again.
    TEST_ASSERT_TRUE(display.try_swap_xy(false).has_value());
    TEST_ASSERT_TRUE(display.try_write(*fb).has_value());
    TEST_ASSERT_TRUE(display.try_write_rows(*fb, 8, 16).has_value());
    TEST_ASSERT_TRUE(display.try_write_region(*fb, 3, 10, 5, 26).has_value());
    TEST_ASSERT_EQUAL(1 + 1 + 3, display.draws.size());
}

TEST_CASE("panel mono write on a swapped 16-bpp panel is a format mismatch", "[idfxx][lcd]") {
    auto fb = mono_framebuffer::make(16, 8);
    TEST_ASSERT_TRUE(fb.has_value());

    recording_panel display(16);
    TEST_ASSERT_TRUE(display.try_swap_xy(true).has_value());

    assert_error(display.try_write(*fb), idfxx::errc::invalid_size);
    assert_error(display.try_write_rows(*fb, 0, 8), idfxx::errc::invalid_size);
    assert_error(display.try_write_region(*fb, 2, 0, 6, 8), idfxx::errc::invalid_size);
    TEST_ASSERT_EQUAL(0, display.draws.size());
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
TEST_CASE("panel write throws on an unaligned mono destination", "[idfxx][lcd]") {
    mono_framebuffer fb(16, 8);
    recording_panel display(1);

    display.write(fb, 0, 8); // no throw on success
    TEST_ASSERT_EQUAL(1, display.draws.size());

    bool thrown = false;
    try {
        display.write(fb, 0, 3);
    } catch (const std::system_error&) {
        thrown = true;
    }
    TEST_ASSERT_TRUE(thrown);
}
#endif

TEST_CASE("panel reports native dimensions", "[idfxx][lcd]") {
    recording_panel display(1);
    TEST_ASSERT_EQUAL(0, display.width());
    TEST_ASSERT_EQUAL(0, display.height());
}

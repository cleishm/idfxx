// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/lcd/panel>
 * @file panel.hpp
 * @brief Abstract LCD panel interface.
 *
 * @defgroup idfxx_lcd LCD Component
 * @brief LCD panel interface, color types, and framebuffers.
 *
 * Provides the abstract panel base class, color types, and framebuffer
 * helpers for LCD and OLED displays. The I/O layer for SPI- and
 * I2C-connected panels is provided by @ref idfxx_panel_io.
 *
 * Depends on @ref idfxx_core for error handling and @ref idfxx_gpio for pin
 * configuration.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/byte_view>
#include <idfxx/error>
#include <idfxx/gpio>
#include <idfxx/lcd/color>

#include <climits>
#include <cstddef>

struct esp_lcd_panel_t;
typedef struct esp_lcd_panel_t* esp_lcd_panel_handle_t;
struct esp_lcd_panel_io_t;
typedef struct esp_lcd_panel_io_t* esp_lcd_panel_io_handle_t;

/**
 * @headerfile <idfxx/lcd/panel>
 * @brief LCD driver classes.
 */
namespace idfxx::lcd {

class mono_framebuffer;
class rgb565_framebuffer;

/**
 * @headerfile <idfxx/lcd/panel>
 * @brief Abstract base class for LCD panels.
 *
 * The public interface is non-virtual. Concrete drivers (e.g.
 * `idfxx::lcd::ili9341`) customize behavior by overriding the protected
 * `do_*` hooks. This is the non-virtual-interface pattern that the standard
 * library also uses (for example, `std::pmr::memory_resource`).
 *
 * Framebuffer contents are sent to the display through @ref write (the
 * whole framebuffer), @ref write_rows (a horizontal band) and
 * @ref write_region (a rectangle). Each method places the framebuffer's
 * origin at a destination pixel. A write does not retain a reference to the
 * framebuffer: the framebuffer may be redrawn immediately after the call
 * returns.
 *
 * Display coordinates are at most @ref max_coordinate(). A write or draw
 * whose region reaches past @ref max_coordinate() fails with
 * `errc::invalid_arg`.
 *
 * @code
 * idfxx::lcd::rgb565_framebuffer fb(display.width(), display.height());
 * fb.fill(idfxx::lcd::rgb565(0, 0, 255));
 * fb.set_pixel(10, 20, idfxx::lcd::rgb565(255, 255, 255));
 * display.write(fb);
 * @endcode
 */
class panel {
public:
    /**
     * @headerfile <idfxx/lcd/panel>
     * @brief Configuration structure for LCD panels.
     */
    struct config {
        /// GPIO number for hardware reset, or idfxx::gpio::nc() if not used
        gpio reset_gpio = gpio::nc();
        /// Set RGB element order, RGB or BGR
        enum rgb_element_order rgb_element_order = rgb_element_order::rgb;
        /// Set the data endian for color data larger than 1 byte
        rgb_data_endian data_endian = rgb_data_endian::big;
        /// Color depth, in bpp
        uint32_t bits_per_pixel = 16;
        /// Active level for the panel reset signal
        gpio::level reset_active_level = gpio::level::low;
        /// vendor specific configuration, optional, left as NULL if not used
        void* vendor_config = nullptr;
    };

    virtual ~panel() = default;

    panel(const panel&) = delete;
    panel& operator=(const panel&) = delete;

    /**
     * @brief Returns the underlying ESP-IDF handle.
     * @return The ESP-IDF LCD panel handle.
     */
    [[nodiscard]] esp_lcd_panel_handle_t idf_handle() const { return do_idf_handle(); }

    /**
     * @brief Returns the panel's native width in pixels.
     *
     * The native dimensions are fixed at construction and are not affected by
     * @ref swap_xy or @ref mirror.
     *
     * @return The width in pixels, or 0 if the driver does not report dimensions.
     */
    [[nodiscard]] size_t width() const noexcept { return _width; }

    /**
     * @brief Returns the panel's native height in pixels.
     *
     * The native dimensions are fixed at construction and are not affected by
     * @ref swap_xy or @ref mirror.
     *
     * @return The height in pixels, or 0 if the driver does not report dimensions.
     */
    [[nodiscard]] size_t height() const noexcept { return _height; }

    /**
     * @brief Returns the panel's width in pixels as currently addressed.
     *
     * Equal to @ref width, except that the native width and height are
     * exchanged while the axes are swapped by a successful @ref swap_xy. This
     * is the width of the area that coordinates passed to the write methods
     * span. @ref mirror does not affect it.
     *
     * @return The width in pixels, or 0 if the driver does not report dimensions.
     */
    [[nodiscard]] size_t display_width() const noexcept { return _swapped ? _height : _width; }

    /**
     * @brief Returns the panel's height in pixels as currently addressed.
     *
     * Equal to @ref height, except that the native width and height are
     * exchanged while the axes are swapped by a successful @ref swap_xy. This
     * is the height of the area that coordinates passed to the write methods
     * span. @ref mirror does not affect it.
     *
     * @return The height in pixels, or 0 if the driver does not report dimensions.
     */
    [[nodiscard]] size_t display_height() const noexcept { return _swapped ? _width : _height; }

    /**
     * @brief Returns the largest coordinate that a region can end at.
     *
     * The end column and the end row of a region are exclusive. Each is at
     * most this value. A write or draw whose region ends past it fails with
     * `errc::invalid_arg`.
     *
     * @return `INT_MAX`, the largest coordinate that an `int` holds.
     */
    [[nodiscard]] static constexpr size_t max_coordinate() noexcept { return INT_MAX; }

    /**
     * @brief Returns whether the X and Y axes are currently swapped.
     *
     * The axes are swapped by a successful @ref swap_xy and are not swapped
     * initially.
     *
     * Writing a @ref mono_framebuffer requires the axes to be unswapped. Its
     * pages group rows, but a swapped 1-bpp panel groups columns into pages.
     * Such writes fail with `errc::invalid_state` while the axes are swapped.
     *
     * @return true while the axes are swapped, false otherwise.
     */
    [[nodiscard]] bool axes_swapped() const noexcept { return _swapped; }

    /**
     * @brief Returns the size of a pixel in the panel's native format, in bits.
     *
     * This is the size of each pixel in the data passed to @ref draw_bitmap
     * (e.g. 16 for RGB565, 1 for an SSD1306). It may exceed the configured
     * color depth. For example, an ILI9341 configured for 18 bpp reports 24,
     * because it receives each pixel in three bytes.
     *
     * @return The bits per pixel of the panel's native format.
     */
    [[nodiscard]] size_t native_bits_per_pixel() const noexcept { return _bits_per_pixel; }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Draws an RGB565 framebuffer to the display.
     *
     * Places the framebuffer's origin at pixel (@p x, @p y), so a band-sized
     * framebuffer can render a taller frame in slices. The panel must use
     * the RGB565 format.
     *
     * @param fb The framebuffer to draw.
     * @param x  Destination column of the framebuffer's left edge.
     * @param y  Destination row of the framebuffer's top edge.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error, including `errc::invalid_size` if the panel does not
     *         take 16 bits per pixel.
     */
    void write(const rgb565_framebuffer& fb, size_t x = 0, size_t y = 0) {
        unwrap(try_write(fb, x, y));
    }

    /**
     * @brief Draws a monochrome framebuffer to the display.
     *
     * Places the framebuffer's origin at pixel (@p x, @p y). The panel must
     * use the page-packed 1-bpp format (e.g. an SSD1306).
     *
     * @param fb The framebuffer to draw.
     * @param x  Destination column of the framebuffer's left edge.
     * @param y  Destination row of the framebuffer's top edge. Must be a
     *           multiple of 8 (the page-packed layout groups rows into
     *           8-row pages).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error, including `errc::invalid_arg` for
     *         an unaligned @p y, `errc::invalid_size` if the panel does not
     *         take 1 bit per pixel, and `errc::invalid_state` if the axes are
     *         swapped (see @ref axes_swapped).
     */
    void write(const mono_framebuffer& fb, size_t x = 0, size_t y = 0) {
        unwrap(try_write(fb, x, y));
    }

    /**
     * @brief Draws a horizontal band of an RGB565 framebuffer to the display.
     *
     * Draws rows `[row_start, row_end)` of @p fb across its full width, with
     * the framebuffer's origin at pixel (@p x, @p y). Row `r` of the
     * framebuffer is drawn at display row `y + r`, so a band written from a
     * full-frame framebuffer is drawn exactly where the full write would place
     * it. The band is sent in a single draw. The panel must use the RGB565
     * format.
     *
     * @param fb        The framebuffer to draw from.
     * @param row_start First framebuffer row of the band, inclusive.
     * @param row_end   End framebuffer row, exclusive. Must satisfy
     *                  `row_start < row_end <= fb.height()`.
     * @param x         Destination column of the framebuffer origin.
     * @param y         Destination row of the framebuffer origin.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error, including `errc::invalid_arg` for
     *         an invalid row range, and `errc::invalid_size` if the panel does
     *         not take 16 bits per pixel.
     */
    void write_rows(
        const rgb565_framebuffer& fb,
        size_t row_start,
        size_t row_end,
        size_t x = 0,
        size_t y = 0
    ) {
        unwrap(try_write_rows(fb, row_start, row_end, x, y));
    }

    /**
     * @brief Draws a horizontal band of a monochrome framebuffer to the display.
     *
     * Draws rows `[row_start, row_end)` of @p fb across its full width, with
     * the framebuffer's origin at pixel (@p x, @p y). Row `r` of the
     * framebuffer is drawn at display row `y + r`, so a band written from a
     * full-frame framebuffer is drawn exactly where the full write would place
     * it. The rows are expanded outward to page boundaries (multiples of 8)
     * to match the page-packed layout. The band is sent in a single draw. The
     * panel must use the page-packed 1-bpp format (e.g. an SSD1306).
     *
     * @param fb        The framebuffer to draw from.
     * @param row_start First framebuffer row of the band, inclusive.
     * @param row_end   End framebuffer row, exclusive. Must satisfy
     *                  `row_start < row_end <= fb.height()`.
     * @param x         Destination column of the framebuffer origin.
     * @param y         Destination row of the framebuffer origin. Must be a
     *                  multiple of 8.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error, including `errc::invalid_arg` for
     *         an invalid row range or an unaligned @p y, `errc::invalid_size`
     *         if the panel does not take 1 bit per pixel, and
     *         `errc::invalid_state` if the axes are swapped (see
     *         @ref axes_swapped).
     */
    void write_rows(
        const mono_framebuffer& fb,
        size_t row_start,
        size_t row_end,
        size_t x = 0,
        size_t y = 0
    ) {
        unwrap(try_write_rows(fb, row_start, row_end, x, y));
    }

    /**
     * @brief Draws a rectangular region of an RGB565 framebuffer to the display.
     *
     * Draws columns `[x_start, x_end)` and rows `[y_start, y_end)` of @p fb,
     * with the framebuffer's origin at pixel (@p x, @p y). Framebuffer pixel
     * `(c, r)` is drawn at display pixel `(x + c, y + r)`. A full-width region
     * is sent in a single draw. A narrower region is sent with one draw per
     * row. The panel must use the RGB565 format.
     *
     * @param fb      The framebuffer to draw from.
     * @param x_start First framebuffer column of the region, inclusive.
     * @param y_start First framebuffer row of the region, inclusive.
     * @param x_end   End framebuffer column, exclusive. Must satisfy
     *                `x_start < x_end <= fb.width()`.
     * @param y_end   End framebuffer row, exclusive. Must satisfy
     *                `y_start < y_end <= fb.height()`.
     * @param x       Destination column of the framebuffer origin.
     * @param y       Destination row of the framebuffer origin.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error, including `errc::invalid_arg` for
     *         an invalid region, and `errc::invalid_size` if the panel does not
     *         take 16 bits per pixel.
     */
    void write_region(
        const rgb565_framebuffer& fb,
        size_t x_start,
        size_t y_start,
        size_t x_end,
        size_t y_end,
        size_t x = 0,
        size_t y = 0
    ) {
        unwrap(try_write_region(fb, x_start, y_start, x_end, y_end, x, y));
    }

    /**
     * @brief Draws a rectangular region of a monochrome framebuffer to the display.
     *
     * Draws columns `[x_start, x_end)` and rows `[y_start, y_end)` of @p fb,
     * with the framebuffer's origin at pixel (@p x, @p y). Framebuffer pixel
     * `(c, r)` is drawn at display pixel `(x + c, y + r)`. The rows are
     * expanded outward to page boundaries (multiples of 8) to match the
     * page-packed layout. A full-width region is sent in a single draw. A
     * narrower region is sent with one draw per page. The panel must use the
     * page-packed 1-bpp format (e.g. an SSD1306).
     *
     * @param fb      The framebuffer to draw from.
     * @param x_start First framebuffer column of the region, inclusive.
     * @param y_start First framebuffer row of the region, inclusive.
     * @param x_end   End framebuffer column, exclusive. Must satisfy
     *                `x_start < x_end <= fb.width()`.
     * @param y_end   End framebuffer row, exclusive. Must satisfy
     *                `y_start < y_end <= fb.height()`.
     * @param x       Destination column of the framebuffer origin.
     * @param y       Destination row of the framebuffer origin. Must be a
     *                multiple of 8.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error, including `errc::invalid_arg` for
     *         an invalid region or an unaligned @p y, `errc::invalid_size` if
     *         the panel does not take 1 bit per pixel, and
     *         `errc::invalid_state` if the axes are swapped (see
     *         @ref axes_swapped).
     */
    void write_region(
        const mono_framebuffer& fb,
        size_t x_start,
        size_t y_start,
        size_t x_end,
        size_t y_end,
        size_t x = 0,
        size_t y = 0
    ) {
        unwrap(try_write_region(fb, x_start, y_start, x_end, y_end, x, y));
    }
#endif

    /**
     * @brief Draws an RGB565 framebuffer to the display.
     *
     * Places the framebuffer's origin at pixel (@p x, @p y), so a band-sized
     * framebuffer can render a taller frame in slices. The panel must use
     * the RGB565 format.
     *
     * @param fb The framebuffer to draw.
     * @param x  Destination column of the framebuffer's left edge.
     * @param y  Destination row of the framebuffer's top edge.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_size if the panel does not take 16 bits per
     *         pixel.
     */
    [[nodiscard]] result<void> try_write(const rgb565_framebuffer& fb, size_t x = 0, size_t y = 0);

    /**
     * @brief Draws a monochrome framebuffer to the display.
     *
     * Places the framebuffer's origin at pixel (@p x, @p y). The panel must
     * use the page-packed 1-bpp format (e.g. an SSD1306).
     *
     * @param fb The framebuffer to draw.
     * @param x  Destination column of the framebuffer's left edge.
     * @param y  Destination row of the framebuffer's top edge. Must be a
     *           multiple of 8 (the page-packed layout groups rows into
     *           8-row pages).
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg if @p y is not a multiple of 8.
     * @retval idfxx::errc::invalid_size if the panel does not take 1 bit per
     *         pixel.
     * @retval idfxx::errc::invalid_state if the axes are swapped (see @ref axes_swapped).
     */
    [[nodiscard]] result<void> try_write(const mono_framebuffer& fb, size_t x = 0, size_t y = 0);

    /**
     * @brief Draws a horizontal band of an RGB565 framebuffer to the display.
     *
     * Draws rows `[row_start, row_end)` of @p fb across its full width, with
     * the framebuffer's origin at pixel (@p x, @p y). Row `r` of the
     * framebuffer is drawn at display row `y + r`, so a band written from a
     * full-frame framebuffer is drawn exactly where the full write would place
     * it. The band is sent in a single draw. The panel must use the RGB565
     * format.
     *
     * @param fb        The framebuffer to draw from.
     * @param row_start First framebuffer row of the band, inclusive.
     * @param row_end   End framebuffer row, exclusive. Must satisfy
     *                  `row_start < row_end <= fb.height()`.
     * @param x         Destination column of the framebuffer origin.
     * @param y         Destination row of the framebuffer origin.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg if the row range is invalid.
     * @retval idfxx::errc::invalid_size if the panel does not take 16 bits per
     *         pixel.
     */
    [[nodiscard]] result<void> try_write_rows(
        const rgb565_framebuffer& fb,
        size_t row_start,
        size_t row_end,
        size_t x = 0,
        size_t y = 0
    );

    /**
     * @brief Draws a horizontal band of a monochrome framebuffer to the display.
     *
     * Draws rows `[row_start, row_end)` of @p fb across its full width, with
     * the framebuffer's origin at pixel (@p x, @p y). Row `r` of the
     * framebuffer is drawn at display row `y + r`, so a band written from a
     * full-frame framebuffer is drawn exactly where the full write would place
     * it. The rows are expanded outward to page boundaries (multiples of 8)
     * to match the page-packed layout. The band is sent in a single draw. The
     * panel must use the page-packed 1-bpp format (e.g. an SSD1306).
     *
     * @param fb        The framebuffer to draw from.
     * @param row_start First framebuffer row of the band, inclusive.
     * @param row_end   End framebuffer row, exclusive. Must satisfy
     *                  `row_start < row_end <= fb.height()`.
     * @param x         Destination column of the framebuffer origin.
     * @param y         Destination row of the framebuffer origin. Must be a
     *                  multiple of 8.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg if the row range is invalid, or @p y
     *         is not a multiple of 8.
     * @retval idfxx::errc::invalid_size if the panel does not take 1 bit per
     *         pixel.
     * @retval idfxx::errc::invalid_state if the axes are swapped (see @ref axes_swapped).
     */
    [[nodiscard]] result<void> try_write_rows(
        const mono_framebuffer& fb,
        size_t row_start,
        size_t row_end,
        size_t x = 0,
        size_t y = 0
    );

    /**
     * @brief Draws a rectangular region of an RGB565 framebuffer to the display.
     *
     * Draws columns `[x_start, x_end)` and rows `[y_start, y_end)` of @p fb,
     * with the framebuffer's origin at pixel (@p x, @p y). Framebuffer pixel
     * `(c, r)` is drawn at display pixel `(x + c, y + r)`. A full-width region
     * is sent in a single draw. A narrower region is sent with one draw per
     * row. The panel must use the RGB565 format.
     *
     * @param fb      The framebuffer to draw from.
     * @param x_start First framebuffer column of the region, inclusive.
     * @param y_start First framebuffer row of the region, inclusive.
     * @param x_end   End framebuffer column, exclusive. Must satisfy
     *                `x_start < x_end <= fb.width()`.
     * @param y_end   End framebuffer row, exclusive. Must satisfy
     *                `y_start < y_end <= fb.height()`.
     * @param x       Destination column of the framebuffer origin.
     * @param y       Destination row of the framebuffer origin.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg if the region is invalid.
     * @retval idfxx::errc::invalid_size if the panel does not take 16 bits per
     *         pixel.
     */
    [[nodiscard]] result<void> try_write_region(
        const rgb565_framebuffer& fb,
        size_t x_start,
        size_t y_start,
        size_t x_end,
        size_t y_end,
        size_t x = 0,
        size_t y = 0
    );

    /**
     * @brief Draws a rectangular region of a monochrome framebuffer to the display.
     *
     * Draws columns `[x_start, x_end)` and rows `[y_start, y_end)` of @p fb,
     * with the framebuffer's origin at pixel (@p x, @p y). Framebuffer pixel
     * `(c, r)` is drawn at display pixel `(x + c, y + r)`. The rows are
     * expanded outward to page boundaries (multiples of 8) to match the
     * page-packed layout. A full-width region is sent in a single draw. A
     * narrower region is sent with one draw per page. The panel must use the
     * page-packed 1-bpp format (e.g. an SSD1306).
     *
     * @param fb      The framebuffer to draw from.
     * @param x_start First framebuffer column of the region, inclusive.
     * @param y_start First framebuffer row of the region, inclusive.
     * @param x_end   End framebuffer column, exclusive. Must satisfy
     *                `x_start < x_end <= fb.width()`.
     * @param y_end   End framebuffer row, exclusive. Must satisfy
     *                `y_start < y_end <= fb.height()`.
     * @param x       Destination column of the framebuffer origin.
     * @param y       Destination row of the framebuffer origin. Must be a
     *                multiple of 8.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg if the region is invalid, or @p y is
     *         not a multiple of 8.
     * @retval idfxx::errc::invalid_size if the panel does not take 1 bit per
     *         pixel.
     * @retval idfxx::errc::invalid_state if the axes are swapped (see @ref axes_swapped).
     */
    [[nodiscard]] result<void> try_write_region(
        const mono_framebuffer& fb,
        size_t x_start,
        size_t y_start,
        size_t x_end,
        size_t y_end,
        size_t x = 0,
        size_t y = 0
    );

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Draws bitmap data to a region of the display.
     *
     * The region is end-exclusive: it spans columns `[x_start, x_end)` and rows
     * `[y_start, y_end)`. The buffer layout of @p color_data is panel-specific
     * (e.g. RGB565 pixels for color panels, page-packed 1-bpp data for
     * monochrome OLEDs). See the concrete driver's documentation.
     * @p color_data must hold exactly
     * `(x_end - x_start) * (y_end - y_start) * native_bits_per_pixel() / 8` bytes
     * (see @ref native_bits_per_pixel). To draw from part of a larger buffer,
     * pass a view of just that part, e.g. `idfxx::byte_view{buf}.first(n)`. The
     * panel does not retain @p color_data: the buffer may be reused as soon as
     * the call returns.
     *
     * @code
     * std::vector<idfxx::lcd::rgb565> band(240 * 40, idfxx::lcd::rgb565(255, 0, 0));
     * display.draw_bitmap(0, 0, 240, 40, std::as_bytes(std::span{band}));
     * @endcode
     *
     * @param x_start    Start column, inclusive.
     * @param y_start    Start row, inclusive.
     * @param x_end      End column, exclusive. Must be greater than @p x_start
     *                   and not greater than @ref max_coordinate().
     * @param y_end      End row, exclusive. Must be greater than @p y_start
     *                   and not greater than @ref max_coordinate().
     * @param color_data Pixel data for the region in the panel's native format.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error, including `errc::invalid_arg` for an
     *         invalid region, `errc::invalid_size` if @p color_data is not
     *         exactly the size of the region, and `errc::invalid_state` if the
     *         panel has no ESP-IDF panel handle to draw through.
     */
    void
    draw_bitmap(size_t x_start, size_t y_start, size_t x_end, size_t y_end, byte_view color_data) {
        unwrap(try_draw_bitmap(x_start, y_start, x_end, y_end, color_data));
    }

    /**
     * @brief Inverts the color of the display.
     * @param invert true to invert colors, false for normal.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     */
    void invert_color(bool invert) { unwrap(try_invert_color(invert)); }

    /**
     * @brief Swaps the X and Y axes.
     * @param swap true to swap, false for normal.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     */
    void swap_xy(bool swap) { unwrap(try_swap_xy(swap)); }

    /**
     * @brief Mirrors the display.
     * @param mirror_x true to mirror horizontally.
     * @param mirror_y true to mirror vertically.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     */
    void mirror(bool mirror_x, bool mirror_y) { unwrap(try_mirror(mirror_x, mirror_y)); }

    /**
     * @brief Turns the display on or off.
     * @param on true to turn on, false to turn off.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     */
    void display_on(bool on) { unwrap(try_display_on(on)); }
#endif

    /**
     * @brief Draws bitmap data to a region of the display.
     *
     * The region is end-exclusive: it spans columns `[x_start, x_end)` and rows
     * `[y_start, y_end)`. The buffer layout of @p color_data is panel-specific
     * (e.g. RGB565 pixels for color panels, page-packed 1-bpp data for
     * monochrome OLEDs). See the concrete driver's documentation.
     * @p color_data must hold exactly
     * `(x_end - x_start) * (y_end - y_start) * native_bits_per_pixel() / 8` bytes
     * (see @ref native_bits_per_pixel). To draw from part of a larger buffer,
     * pass a view of just that part, e.g. `idfxx::byte_view{buf}.first(n)`. The
     * panel does not retain @p color_data: the buffer may be reused as soon as
     * the call returns.
     *
     * @param x_start    Start column, inclusive.
     * @param y_start    Start row, inclusive.
     * @param x_end      End column, exclusive. Must be greater than @p x_start
     *                   and not greater than @ref max_coordinate().
     * @param y_end      End row, exclusive. Must be greater than @p y_start
     *                   and not greater than @ref max_coordinate().
     * @param color_data Pixel data for the region in the panel's native format.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg if an end coordinate is not greater than
     *         its start, or is greater than @ref max_coordinate().
     * @retval idfxx::errc::invalid_size if @p color_data is not exactly the
     *         size of the region.
     * @retval idfxx::errc::invalid_state if the panel has no ESP-IDF panel
     *         handle to draw through.
     */
    [[nodiscard]] result<void> try_draw_bitmap(
        size_t x_start,
        size_t y_start,
        size_t x_end,
        size_t y_end,
        byte_view color_data
    );

    /**
     * @brief Inverts the color of the display.
     * @param invert true to invert colors, false for normal.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_invert_color(bool invert) { return do_invert_color(invert); }

    /**
     * @brief Swaps the X and Y axes.
     *
     * After a successful call, @ref axes_swapped reports @p swap, and
     * @ref display_width and @ref display_height report the dimensions with
     * the axes exchanged while it is true.
     *
     * @param swap true to swap, false for normal.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_swap_xy(bool swap) {
        auto r = do_swap_xy(swap);
        if (r) {
            _swapped = swap;
        }
        return r;
    }

    /**
     * @brief Mirrors the display.
     * @param mirror_x true to mirror horizontally.
     * @param mirror_y true to mirror vertically.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_mirror(bool mirror_x, bool mirror_y) {
        return do_mirror(mirror_x, mirror_y);
    }

    /**
     * @brief Turns the display on or off.
     * @param on true to turn on, false to turn off.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_display_on(bool on) { return do_display_on(on); }

protected:
    /**
     * @brief Constructs a panel with the given native dimensions and pixel size.
     *
     * @param width          Native width in pixels, or 0 if the driver does not
     *                       report dimensions.
     * @param height         Native height in pixels, or 0 if the driver does
     *                       not report dimensions.
     * @param bits_per_pixel Size of a pixel in the data that the panel
     *                       receives, in bits (e.g. 24 for an ILI9341
     *                       configured for 18 bpp, because each 18-bit pixel
     *                       is sent in three bytes). @ref try_draw_bitmap
     *                       checks the size of its data against this value.
     * @param queued_io      The panel I/O handle, if its color transfers
     *                       continue in the background after a write
     *                       (`idfxx::panel_io::queues_color_transfers()`).
     *                       Draws then wait for the transfers before they
     *                       return. Pass nullptr if the transfers complete
     *                       before the write returns.
     */
    panel(
        size_t width,
        size_t height,
        size_t bits_per_pixel,
        esp_lcd_panel_io_handle_t queued_io = nullptr
    ) noexcept
        : _width(width)
        , _height(height)
        , _bits_per_pixel(bits_per_pixel)
        , _queued_io(queued_io) {}
    panel(panel&&) noexcept = default;
    panel& operator=(panel&&) noexcept = default;

    // =========================================================================
    // Customization hooks
    //
    // Concrete drivers override these (typically privately). Each hook
    // implements the correspondingly named public method.
    // =========================================================================

    /// Hook for @ref idf_handle.
    [[nodiscard]] virtual esp_lcd_panel_handle_t do_idf_handle() const = 0;
    /// Hook for @ref try_draw_bitmap, called only with a valid region and with
    /// @p color_data exactly the size of that region. In a valid region, each
    /// start is less than its end, and each end is not greater than
    /// @ref max_coordinate(). An override must not return until the pixel data
    /// has been consumed, because callers may reuse the buffer at once. The
    /// default implementation draws via the panel handle returned by
    /// do_idf_handle(), then waits for queued color transfers on the panel I/O
    /// handle given at construction, if any.
    [[nodiscard]] virtual result<void> do_draw_bitmap(
        size_t x_start,
        size_t y_start,
        size_t x_end,
        size_t y_end,
        byte_view color_data
    );
    /// Hook for @ref try_invert_color. The default implementation inverts via
    /// the panel handle returned by do_idf_handle().
    [[nodiscard]] virtual result<void> do_invert_color(bool invert);
    /// Hook for @ref try_swap_xy. The default implementation swaps via the
    /// panel handle returned by do_idf_handle().
    [[nodiscard]] virtual result<void> do_swap_xy(bool swap);
    /// Hook for @ref try_mirror. The default implementation mirrors via the
    /// panel handle returned by do_idf_handle().
    [[nodiscard]] virtual result<void> do_mirror(bool mirror_x, bool mirror_y);
    /// Hook for @ref try_display_on. The default implementation switches the
    /// display via the panel handle returned by do_idf_handle().
    [[nodiscard]] virtual result<void> do_display_on(bool on);

private:
    size_t _width = 0;
    size_t _height = 0;
    size_t _bits_per_pixel = 0;
    bool _swapped = false;
    esp_lcd_panel_io_handle_t _queued_io = nullptr;
};

} // namespace idfxx::lcd

/** @} */ // end of idfxx_lcd

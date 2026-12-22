// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/epaper/panel>
 * @file panel.hpp
 * @brief Abstract ePaper panel interface.
 *
 * @defgroup idfxx_epaper ePaper Component
 * @brief Abstract ePaper panel interface, framebuffers, and shared types.
 *
 * Provides a controller-agnostic abstract base class (`idfxx::epaper::panel`).
 * Concrete drivers, such as `idfxx::epaper::ssd1680`, `idfxx::epaper::uc8179`
 * and `idfxx::epaper::el133uf1`, implement it. The component also provides
 * the framebuffers (`idfxx::epaper::mono_framebuffer`,
 * `idfxx::epaper::gray4_framebuffer`, `idfxx::epaper::color6_framebuffer`)
 * that hold pixel data in the row-major layouts that ePaper controllers
 * consume.
 *
 * The interface models the ePaper update cycle rather than an
 * immediate-mode display. Pixel data is first uploaded to the controller's
 * RAM with @ref idfxx::epaper::panel::write. Nothing changes on the glass
 * yet. @ref idfxx::epaper::panel::refresh then makes the data visible: it
 * drives the physical ink update and blocks until the controller's BUSY
 * line releases. @ref idfxx::epaper::panel::start_refresh starts the same
 * update and returns an `idfxx::future` to await instead. A driver that
 * is given an event loop also posts @ref idfxx::epaper::refresh_done on it
 * when a refresh finishes. Panels support
 * full refreshes, faster reduced-quality full refreshes, flicker-free partial
 * refreshes, 4-level grayscale, and six-color (E Ink Spectra 6) operation,
 * subject to each driver's capabilities.
 *
 * Depends on @ref idfxx_core for error handling, @ref idfxx_gpio for the
 * BUSY and reset lines, and @ref idfxx_event for the refresh events.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/epaper/events>
#include <idfxx/error>
#include <idfxx/event>
#include <idfxx/future>
#include <idfxx/gpio>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

/**
 * @headerfile <idfxx/epaper/panel>
 * @brief ePaper display driver classes.
 */
namespace idfxx::epaper {

class mono_framebuffer;
class gray4_framebuffer;
class color6_framebuffer;

/**
 * @headerfile <idfxx/epaper/panel>
 * @brief Refresh style for @ref panel::refresh.
 *
 * ePaper controllers offer several waveform families trading update speed
 * and flicker against image quality and ghosting.
 */
enum class refresh_mode : uint8_t {
    /// Full update with the controller's highest-quality waveform: the
    /// panel flashes through inverse images before settling. Slowest, but
    /// clears ghosting completely.
    full,
    /// Full-screen update with a shortened waveform. It is much faster than
    /// @ref refresh_mode::full and still updates every pixel, but with lower
    /// contrast and more ghosting. Not supported by every driver.
    fast,
    /// Differential update: only pixels that changed since the previous
    /// refresh flip, without the full-refresh flash. Fastest and
    /// flicker-free, but accumulates ghosting. Issue a
    /// @ref refresh_mode::full refresh periodically to clean the panel.
    partial,
};

/**
 * @headerfile <idfxx/epaper/panel>
 * @brief Pixel format that the panel is operating in.
 *
 * Selected with @ref panel::set_color_mode. It determines which framebuffer
 * type @ref panel::write accepts. Every driver supports
 * @ref color_mode::mono. The others depend on the controller and glass
 * (see @ref panel::supports).
 */
enum class color_mode : uint8_t {
    mono,   ///< 1 bit per pixel black-and-white (@ref mono_framebuffer).
    gray4,  ///< 2 bits per pixel, 4 gray levels (@ref gray4_framebuffer).
    color6, ///< 4 bits per pixel, six colors (E Ink Spectra 6; @ref color6_framebuffer).
};

/**
 * @headerfile <idfxx/epaper/panel>
 * @brief How the panel's border is driven.
 *
 * Many glasses have a border electrode: the strip of ink around the active
 * area, outside any pixel. The setting is selected with
 * @ref panel::set_border and applied at each full or fast refresh. A refresh
 * that runs as @ref refresh_mode::partial (one that is not promoted to full
 * because there is no baseline) always leaves the border undriven, whatever
 * the setting, so that the border does not flicker. Drivers for glasses whose
 * border is not selectable report every value as unsupported (see
 * @ref panel::supports). They report @ref border::white from
 * @ref panel::border.
 */
enum class border : uint8_t {
    /// Driven white alongside each full or fast refresh. The controller
    /// drives the border with the same waveform as a black-to-white pixel,
    /// so it flashes with the refresh. The default.
    white,
    /// Driven black alongside each full or fast refresh.
    black,
    /// Never driven: the border keeps whatever color it last had, so it
    /// never flickers.
    hold,
};

/**
 * @headerfile <idfxx/epaper/panel>
 * @brief Abstract base class for ePaper display panels.
 *
 * The public interface is non-virtual. Concrete drivers (e.g.
 * `idfxx::epaper::ssd1680`) customize behavior by overriding the protected
 * `do_*` hooks. This is the non-virtual-interface pattern that the standard
 * library also uses (for example, `std::pmr::memory_resource`).
 *
 * The interface follows the ePaper update cycle:
 *
 * 1. @ref write uploads framebuffer pixels to the controller's RAM at a
 *    pixel offset. Nothing changes on the glass yet, and writes may be
 *    repeated to compose a frame from multiple buffers. A write does not
 *    retain a reference to the framebuffer: it may be redrawn immediately
 *    after the call returns.
 * 2. @ref refresh drives the physical ink update from the controller's RAM
 *    and blocks until the panel's BUSY line reports completion.
 *    @ref start_refresh instead returns an `idfxx::future` to await, poll,
 *    or drop while the glass updates. A driver that is given an event loop
 *    also posts @ref refresh_done on it when the update finishes.
 * 3. @ref sleep puts the controller into deep sleep between updates. This is
 *    essential for ePaper longevity and power. @ref wake restores it.
 *    After a wake or a reboot, @ref restore_baseline tells the controller
 *    what is already on the glass, so partial refreshes can continue.
 *
 * @code
 * idfxx::epaper::mono_framebuffer fb(display.width(), display.height());
 * idfxx::gfx::canvas canvas(fb);
 * canvas.draw_text(idfxx::font::spleen_8x16, 4, 4, "hello", true);
 * display.write(fb);                             // upload to controller RAM
 * display.refresh();                              // make it visible
 * display.sleep();                                // deep sleep until the next update
 * @endcode
 */
class panel {
public:
    virtual ~panel() = default;

    panel(const panel&) = delete;
    panel& operator=(const panel&) = delete;

    // =========================================================================
    // Accessors
    // =========================================================================

    /** @brief Returns the panel width in pixels. */
    [[nodiscard]] size_t width() const noexcept { return _width; }

    /** @brief Returns the panel height in pixels. */
    [[nodiscard]] size_t height() const noexcept { return _height; }

    /**
     * @brief Returns the panel's width in pixels as currently addressed.
     *
     * ePaper panels have no axis swap, so this equals @ref width. It exists
     * so code can address LCD and ePaper panels alike.
     *
     * @return The width in pixels.
     */
    [[nodiscard]] size_t display_width() const noexcept { return _width; }

    /**
     * @brief Returns the panel's height in pixels as currently addressed.
     *
     * ePaper panels have no axis swap, so this equals @ref height. It exists
     * so code can address LCD and ePaper panels alike.
     *
     * @return The height in pixels.
     */
    [[nodiscard]] size_t display_height() const noexcept { return _height; }

    /**
     * @brief Returns the panel's current pixel format.
     *
     * Reflects the most recent successful @ref try_set_color_mode /
     * @ref set_color_mode, or @ref color_mode::mono before any call.
     *
     * @return The current color mode.
     */
    [[nodiscard]] enum color_mode color_mode() const noexcept { return _color_mode; }

    /**
     * @brief Returns how the panel's border is driven.
     *
     * Reflects the most recent successful @ref try_set_border /
     * @ref set_border, or @ref border::white before any call.
     *
     * @return The current border setting.
     */
    [[nodiscard]] enum border border() const noexcept { return _border; }

    /**
     * @brief Returns whether the panel is in deep sleep.
     *
     * True after a successful @ref sleep and until the next successful
     * @ref wake. Also true after a @ref wake that failed after it reset an
     * awake panel. While asleep, writes and refreshes report
     * `errc::invalid_state`.
     *
     * @return true if the panel is in deep sleep.
     */
    [[nodiscard]] bool asleep() const noexcept { return _asleep; }

    /**
     * @brief Returns whether the panel can take writes and refreshes.
     *
     * False while the panel is @ref asleep, and after a color-mode change that
     * failed, until a color-mode change or a @ref wake succeeds. Writes and
     * refreshes then report `errc::invalid_state`. A refresh that is still
     * running does not change the result.
     *
     * @return true if the panel can take writes and refreshes.
     */
    [[nodiscard]] bool usable() const noexcept { return !_asleep && !_mode_change_failed; }

    // =========================================================================
    // RAM upload
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Uploads a monochrome framebuffer to the controller's RAM.
     *
     * Places the framebuffer's origin at pixel (@p x, @p y). The upload is
     * invisible until the next @ref refresh. The panel must be operating in
     * @ref color_mode::mono.
     *
     * Controller RAM is written in whole bytes, so if the framebuffer's
     * width is not a multiple of 8, its row padding also overwrites the
     * panel columns up to the next byte boundary with white.
     *
     * @param fb The framebuffer to upload.
     * @param x  Destination column. Must be a multiple of 8 (controller RAM
     *           is byte-packed along the row).
     * @param y  Destination row.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg`
     *         for an unaligned @p x or an out-of-bounds placement, and
     *         `errc::invalid_state` if the panel is asleep or not in
     *         @ref color_mode::mono.
     */
    void write(const mono_framebuffer& fb, size_t x = 0, size_t y = 0) {
        unwrap(try_write(fb, x, y));
    }

    /**
     * @brief Uploads a grayscale framebuffer to the controller's RAM.
     *
     * Places the framebuffer's origin at pixel (@p x, @p y). The upload is
     * invisible until the next @ref refresh. The panel must be operating in
     * @ref color_mode::gray4.
     *
     * Controller RAM is written in whole bytes, so if the framebuffer's
     * width is not a multiple of 8, its row padding also overwrites the
     * panel columns up to the next byte boundary with white.
     *
     * @param fb The framebuffer to upload.
     * @param x  Destination column. Must be a multiple of 8 (controller RAM
     *           is byte-packed along the row).
     * @param y  Destination row.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg`
     *         for an unaligned @p x or an out-of-bounds placement, and
     *         `errc::invalid_state` if the panel is asleep or not in
     *         @ref color_mode::gray4.
     */
    void write(const gray4_framebuffer& fb, size_t x = 0, size_t y = 0) {
        unwrap(try_write(fb, x, y));
    }

    /**
     * @brief Uploads a six-color framebuffer to the controller's RAM.
     *
     * Places the framebuffer's origin at pixel (@p x, @p y). The upload is
     * invisible until the next @ref refresh. The panel must be operating in
     * @ref color_mode::color6.
     *
     * Controller RAM is written in whole bytes, so if the framebuffer's
     * width is odd, its row padding also overwrites the next panel column
     * with white.
     *
     * @param fb The framebuffer to upload.
     * @param x  Destination column. Must be even (controller RAM packs two
     *           pixels per byte along the row).
     * @param y  Destination row.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg`
     *         for an unaligned @p x or an out-of-bounds placement, and
     *         `errc::invalid_state` if the panel is asleep or not in
     *         @ref color_mode::color6.
     */
    void write(const color6_framebuffer& fb, size_t x = 0, size_t y = 0) {
        unwrap(try_write(fb, x, y));
    }

    /**
     * @brief Uploads a horizontal band of a monochrome framebuffer.
     *
     * Uploads rows `[row_start, row_end)` of @p fb, with the framebuffer's
     * origin at pixel (@p x, @p y). Row `r` of the framebuffer is written to
     * panel row `y + r`, so a band written from a full-frame framebuffer goes
     * exactly where the full upload would place it.
     *
     * Controller RAM is written in whole bytes, so if the framebuffer's
     * width is not a multiple of 8, its row padding also overwrites the
     * panel columns up to the next byte boundary with white.
     *
     * @param fb        The framebuffer to upload from.
     * @param row_start First framebuffer row of the band, inclusive.
     * @param row_end   End framebuffer row, exclusive. Must satisfy
     *                  `row_start < row_end <= fb.height()`.
     * @param x         Destination column of the framebuffer origin. Must be
     *                  a multiple of 8.
     * @param y         Destination row of the framebuffer origin.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg`
     *         for an invalid row range, an unaligned @p x, or an
     *         out-of-bounds placement, and `errc::invalid_state` if the
     *         panel is asleep or not in @ref color_mode::mono.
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
     * @brief Uploads a horizontal band of a grayscale framebuffer.
     *
     * Uploads rows `[row_start, row_end)` of @p fb, with the framebuffer's
     * origin at pixel (@p x, @p y). Row `r` of the framebuffer is written to
     * panel row `y + r`.
     *
     * Controller RAM is written in whole bytes, so if the framebuffer's
     * width is not a multiple of 8, its row padding also overwrites the
     * panel columns up to the next byte boundary with white.
     *
     * @param fb        The framebuffer to upload from.
     * @param row_start First framebuffer row of the band, inclusive.
     * @param row_end   End framebuffer row, exclusive. Must satisfy
     *                  `row_start < row_end <= fb.height()`.
     * @param x         Destination column of the framebuffer origin. Must be
     *                  a multiple of 8.
     * @param y         Destination row of the framebuffer origin.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg`
     *         for an invalid row range, an unaligned @p x, or an
     *         out-of-bounds placement, and `errc::invalid_state` if the
     *         panel is asleep or not in @ref color_mode::gray4.
     */
    void write_rows(
        const gray4_framebuffer& fb,
        size_t row_start,
        size_t row_end,
        size_t x = 0,
        size_t y = 0
    ) {
        unwrap(try_write_rows(fb, row_start, row_end, x, y));
    }

    /**
     * @brief Uploads a horizontal band of a six-color framebuffer.
     *
     * Uploads rows `[row_start, row_end)` of @p fb, with the framebuffer's
     * origin at pixel (@p x, @p y). Row `r` of the framebuffer is written to
     * panel row `y + r`.
     *
     * Controller RAM is written in whole bytes, so if the framebuffer's
     * width is odd, its row padding also overwrites the next panel column
     * with white.
     *
     * @param fb        The framebuffer to upload from.
     * @param row_start First framebuffer row of the band, inclusive.
     * @param row_end   End framebuffer row, exclusive. Must satisfy
     *                  `row_start < row_end <= fb.height()`.
     * @param x         Destination column of the framebuffer origin. Must be
     *                  even.
     * @param y         Destination row of the framebuffer origin.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg`
     *         for an invalid row range, an unaligned @p x, or an
     *         out-of-bounds placement, and `errc::invalid_state` if the
     *         panel is asleep or not in @ref color_mode::color6.
     */
    void write_rows(
        const color6_framebuffer& fb,
        size_t row_start,
        size_t row_end,
        size_t x = 0,
        size_t y = 0
    ) {
        unwrap(try_write_rows(fb, row_start, row_end, x, y));
    }

    /**
     * @brief Clears the controller's RAM to white, without a framebuffer.
     *
     * Fills the entire image RAM with white (blank paper) in the current
     * color mode. Like a write, the cleared frame is invisible until the
     * next @ref refresh. That refresh is promoted to @ref refresh_mode::full,
     * because the cleared RAM no longer matches what a partial refresh would
     * diff against.
     *
     * Useful for blanking the display, or for erasing previous content
     * before switching to @ref color_mode::gray4, whose waveform erases
     * less aggressively than a monochrome full refresh.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state`
     *         if the panel is asleep.
     */
    void clear() { unwrap(try_clear()); }
#endif

    /**
     * @brief Uploads a monochrome framebuffer to the controller's RAM.
     *
     * Places the framebuffer's origin at pixel (@p x, @p y). The upload is
     * invisible until the next @ref try_refresh. The panel must be operating
     * in @ref color_mode::mono.
     *
     * Controller RAM is written in whole bytes, so if the framebuffer's
     * width is not a multiple of 8, its row padding also overwrites the
     * panel columns up to the next byte boundary with white.
     *
     * @param fb The framebuffer to upload.
     * @param x  Destination column. Must be a multiple of 8 (controller RAM
     *           is byte-packed along the row).
     * @param y  Destination row.
     * @return Success, or an error.
     * @retval invalid_arg @p x is not a multiple of 8, or the framebuffer
     *         does not fit within the panel at (@p x, @p y).
     * @retval invalid_state The panel is asleep, or is not operating in
     *         @ref color_mode::mono.
     */
    [[nodiscard]] result<void> try_write(const mono_framebuffer& fb, size_t x = 0, size_t y = 0);

    /**
     * @brief Uploads a grayscale framebuffer to the controller's RAM.
     *
     * Places the framebuffer's origin at pixel (@p x, @p y). The upload is
     * invisible until the next @ref try_refresh. The panel must be operating
     * in @ref color_mode::gray4.
     *
     * Controller RAM is written in whole bytes, so if the framebuffer's
     * width is not a multiple of 8, its row padding also overwrites the
     * panel columns up to the next byte boundary with white.
     *
     * @param fb The framebuffer to upload.
     * @param x  Destination column. Must be a multiple of 8 (controller RAM
     *           is byte-packed along the row).
     * @param y  Destination row.
     * @return Success, or an error.
     * @retval invalid_arg @p x is not a multiple of 8, or the framebuffer
     *         does not fit within the panel at (@p x, @p y).
     * @retval invalid_state The panel is asleep, or is not operating in
     *         @ref color_mode::gray4.
     */
    [[nodiscard]] result<void> try_write(const gray4_framebuffer& fb, size_t x = 0, size_t y = 0);

    /**
     * @brief Uploads a six-color framebuffer to the controller's RAM.
     *
     * Places the framebuffer's origin at pixel (@p x, @p y). The upload is
     * invisible until the next @ref try_refresh. The panel must be operating
     * in @ref color_mode::color6.
     *
     * Controller RAM is written in whole bytes, so if the framebuffer's
     * width is odd, its row padding also overwrites the next panel column
     * with white.
     *
     * @param fb The framebuffer to upload.
     * @param x  Destination column. Must be even (controller RAM packs two
     *           pixels per byte along the row).
     * @param y  Destination row.
     * @return Success, or an error.
     * @retval invalid_arg @p x is odd, or the framebuffer does not fit
     *         within the panel at (@p x, @p y).
     * @retval invalid_state The panel is asleep, or is not operating in
     *         @ref color_mode::color6.
     */
    [[nodiscard]] result<void> try_write(const color6_framebuffer& fb, size_t x = 0, size_t y = 0);

    /**
     * @brief Uploads a horizontal band of a monochrome framebuffer.
     *
     * Uploads rows `[row_start, row_end)` of @p fb, with the framebuffer's
     * origin at pixel (@p x, @p y). Row `r` of the framebuffer is written to
     * panel row `y + r`, so a band written from a full-frame framebuffer goes
     * exactly where the full upload would place it.
     *
     * Controller RAM is written in whole bytes, so if the framebuffer's
     * width is not a multiple of 8, its row padding also overwrites the
     * panel columns up to the next byte boundary with white.
     *
     * @param fb        The framebuffer to upload from.
     * @param row_start First framebuffer row of the band, inclusive.
     * @param row_end   End framebuffer row, exclusive. Must satisfy
     *                  `row_start < row_end <= fb.height()`.
     * @param x         Destination column of the framebuffer origin. Must be
     *                  a multiple of 8.
     * @param y         Destination row of the framebuffer origin.
     * @return Success, or an error.
     * @retval invalid_arg The row range is invalid, @p x is not a multiple
     *         of 8, or the band does not fit within the panel.
     * @retval invalid_state The panel is asleep, or is not operating in
     *         @ref color_mode::mono.
     */
    [[nodiscard]] result<void> try_write_rows(
        const mono_framebuffer& fb,
        size_t row_start,
        size_t row_end,
        size_t x = 0,
        size_t y = 0
    );

    /**
     * @brief Uploads a horizontal band of a grayscale framebuffer.
     *
     * Uploads rows `[row_start, row_end)` of @p fb, with the framebuffer's
     * origin at pixel (@p x, @p y). Row `r` of the framebuffer is written to
     * panel row `y + r`.
     *
     * Controller RAM is written in whole bytes, so if the framebuffer's
     * width is not a multiple of 8, its row padding also overwrites the
     * panel columns up to the next byte boundary with white.
     *
     * @param fb        The framebuffer to upload from.
     * @param row_start First framebuffer row of the band, inclusive.
     * @param row_end   End framebuffer row, exclusive. Must satisfy
     *                  `row_start < row_end <= fb.height()`.
     * @param x         Destination column of the framebuffer origin. Must be
     *                  a multiple of 8.
     * @param y         Destination row of the framebuffer origin.
     * @return Success, or an error.
     * @retval invalid_arg The row range is invalid, @p x is not a multiple
     *         of 8, or the band does not fit within the panel.
     * @retval invalid_state The panel is asleep, or is not operating in
     *         @ref color_mode::gray4.
     */
    [[nodiscard]] result<void> try_write_rows(
        const gray4_framebuffer& fb,
        size_t row_start,
        size_t row_end,
        size_t x = 0,
        size_t y = 0
    );

    /**
     * @brief Uploads a horizontal band of a six-color framebuffer.
     *
     * Uploads rows `[row_start, row_end)` of @p fb, with the framebuffer's
     * origin at pixel (@p x, @p y). Row `r` of the framebuffer is written to
     * panel row `y + r`.
     *
     * Controller RAM is written in whole bytes, so if the framebuffer's
     * width is odd, its row padding also overwrites the next panel column
     * with white.
     *
     * @param fb        The framebuffer to upload from.
     * @param row_start First framebuffer row of the band, inclusive.
     * @param row_end   End framebuffer row, exclusive. Must satisfy
     *                  `row_start < row_end <= fb.height()`.
     * @param x         Destination column of the framebuffer origin. Must be
     *                  even.
     * @param y         Destination row of the framebuffer origin.
     * @return Success, or an error.
     * @retval invalid_arg The row range is invalid, @p x is odd, or the
     *         band does not fit within the panel.
     * @retval invalid_state The panel is asleep, or is not operating in
     *         @ref color_mode::color6.
     */
    [[nodiscard]] result<void> try_write_rows(
        const color6_framebuffer& fb,
        size_t row_start,
        size_t row_end,
        size_t x = 0,
        size_t y = 0
    );

    /**
     * @brief Clears the controller's RAM to white, without a framebuffer.
     *
     * Fills the entire image RAM with white (blank paper) in the current
     * color mode. Like a write, the cleared frame is invisible until the
     * next @ref try_refresh. That refresh is promoted to
     * @ref refresh_mode::full, because the cleared RAM no longer matches what
     * a partial refresh would diff against.
     *
     * Useful for blanking the display, or for erasing previous content
     * before switching to @ref color_mode::gray4, whose waveform erases
     * less aggressively than a monochrome full refresh.
     *
     * @return Success, or an error.
     * @retval invalid_state The panel is asleep.
     */
    [[nodiscard]] result<void> try_clear() {
        if (!usable()) {
            return error(errc::invalid_state);
        }
        if (auto r = _prepare_write(); !r) {
            return r;
        }
        // A clear that fails can leave part of the RAM white.
        _has_baseline = false;
        return do_clear();
    }

    // =========================================================================
    // Partial-refresh baseline
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Tells the controller which image is already on the glass.
     *
     * Loads @p fb into the controller as both the image on the glass and
     * the current RAM image, leaving the controller as if @p fb had just
     * been written and refreshed. The next @ref refresh_mode::partial
     * refresh then diffs against @p fb and stays partial instead of being
     * promoted to @ref refresh_mode::full. Nothing changes on the glass.
     *
     * Use this to keep flicker-free partial refreshes across a @ref wake
     * or an ESP32 deep sleep (a reboot), both of which lose the
     * partial-refresh baseline. The application must persist the frame across
     * the reboot (for example, in flash or on an SD card).
     *
     * The caller is responsible for @p fb matching what is on the glass.
     * A mismatch does no damage, but pixels that differ are not driven
     * correctly until the next full refresh. Monochrome only.
     *
     * @code
     * // Before deep sleep: persist the frame on the glass, then put the
     * // controller to sleep.
     * save_frame(fb.data());                         // application storage
     * display.sleep();
     * idfxx::sleep::deep_sleep(idfxx::sleep::timer_wake{15min});
     *
     * // After the reboot: construct the driver (`display`) as usual, then
     * // reload the saved frame and restore the baseline.
     * idfxx::epaper::mono_framebuffer fb(display.width(), display.height());
     * if (load_frame(fb.data())) {                   // false if nothing valid was saved
     *     display.restore_baseline(fb);
     * }
     * fb.set_pixel(10, 20, true);                    // draw the changes
     * display.write(fb);
     * display.refresh(idfxx::epaper::refresh_mode::partial); // stays partial
     * @endcode
     *
     * @param fb The image on the glass. It must match the panel's dimensions.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state`
     *         if the panel is asleep or not in @ref color_mode::mono,
     *         `errc::invalid_arg` if @p fb's dimensions differ from the
     *         panel's, and `errc::not_supported` if the driver cannot
     *         restore a baseline. Transfer errors are also reported. A
     *         call rejected before the upload (`invalid_state`,
     *         `invalid_arg`, or a BUSY `timeout`) leaves any existing
     *         baseline in place. After any other failure, the next partial
     *         refresh is promoted to @ref refresh_mode::full.
     */
    void restore_baseline(const mono_framebuffer& fb) { unwrap(try_restore_baseline(fb)); }
#endif

    /**
     * @brief Tells the controller which image is already on the glass.
     *
     * Loads @p fb into the controller as both the image on the glass and
     * the current RAM image, leaving the controller as if @p fb had just
     * been written and refreshed. The next @ref refresh_mode::partial
     * refresh then diffs against @p fb and stays partial instead of being
     * promoted to @ref refresh_mode::full. Nothing changes on the glass.
     *
     * Use this to keep flicker-free partial refreshes across a
     * @ref try_wake or an ESP32 deep sleep (a reboot), both of which lose
     * the partial-refresh baseline. The application must persist the frame
     * across the reboot (for example, in flash or on an SD card). See
     * @ref restore_baseline for an example.
     *
     * The caller is responsible for @p fb matching what is on the glass.
     * A mismatch does no damage, but pixels that differ are not driven
     * correctly until the next full refresh. Monochrome only.
     *
     * @param fb The image on the glass. It must match the panel's dimensions.
     * @return Success, or an error. A call rejected before the upload
     *         (`invalid_state`, `invalid_arg`, or `timeout`) leaves any
     *         existing baseline in place. After any other failure, the next
     *         partial refresh is promoted to @ref refresh_mode::full.
     * @retval invalid_state The panel is asleep, or is not operating in
     *         @ref color_mode::mono.
     * @retval invalid_arg @p fb's dimensions differ from the panel's.
     * @retval not_supported The driver cannot restore a baseline.
     * @retval timeout The BUSY line did not release before the upload.
     * @retval other Errors from the transfer to the controller are
     *         propagated.
     */
    [[nodiscard]] result<void> try_restore_baseline(const mono_framebuffer& fb);

    // =========================================================================
    // Refresh
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Refreshes the panel from the controller's RAM.
     *
     * Drives the physical ink update, making previously written pixel data
     * visible, and blocks until the controller's BUSY line reports
     * completion. Depending on the panel, a full refresh takes seconds and a
     * partial refresh takes well under a second. Use
     * @ref start_refresh to do other work while the glass updates. A driver
     * that is given an event loop also posts @ref refresh_done on it when the
     * update finishes.
     *
     * A @ref refresh_mode::partial refresh needs a baseline image from a
     * previous refresh to diff against. The first refresh after construction,
     * @ref wake, or a color-mode change is silently promoted to
     * @ref refresh_mode::full. @ref restore_baseline re-establishes a
     * baseline without a refresh.
     *
     * @param mode The refresh style to use.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::timeout` if
     *         the BUSY line does not release in time, `errc::invalid_state`
     *         if the panel is asleep, and `errc::not_supported` if the
     *         driver does not support @p mode in the current color mode
     *         (checked before any promotion to full).
     */
    void refresh(refresh_mode mode = refresh_mode::full) { unwrap(try_refresh(mode)); }

    /**
     * @brief Starts a refresh from the controller's RAM and returns a future.
     *
     * Starts the physical ink update and returns immediately with an
     * `idfxx::future` that completes when the controller's BUSY line
     * releases. The caller can wait on it, poll it with `done()`, or drop it.
     * The panel must not be commanded while the glass is updating, so the
     * next panel operation (a write, clear, refresh, color-mode change, or
     * sleep) first completes the outstanding update. A caller that only
     * refreshes periodically therefore does not wait for the update. Some
     * drivers keep a shadow frame: a copy of the frame in host memory.
     * Their writes and clears do not wait, so the next frame can be written
     * while the glass updates. Such a driver says so in its documentation.
     *
     * Dropping the future is safe: the update continues and is completed
     * by the next operation. To check later whether the update is done, keep
     * the future. A future that outlives the panel only reads the BUSY line.
     *
     * A driver that is given an event loop also posts @ref refresh_done on
     * it when the update finishes. A task that must not block, such as the
     * task of that loop, can then write the next frame from a listener
     * instead of waiting on the future. Such a caller drops the future, so
     * the result is not `[[nodiscard]]`.
     *
     * Baseline handling matches @ref refresh. A @ref refresh_mode::partial
     * request without a baseline is silently promoted to
     * @ref refresh_mode::full. @ref restore_baseline re-establishes a
     * baseline without a refresh.
     *
     * @code
     * display.write(fb);
     * auto done = display.start_refresh();
     * do_other_work();              // the glass updates during this work
     * done.wait();                  // or: if (done.done()) ...
     * display.sleep();
     * @endcode
     *
     * @param mode The refresh style to use.
     * @return A future that completes when the update finishes. Waiting on
     *         it fails with `errc::timeout` if the BUSY line does not
     *         release within the driver's configured timeout (or the
     *         timeout given to the future's `wait_for`).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure to start the update, including
     *         `errc::invalid_state` if the panel is asleep, and
     *         `errc::not_supported` if the driver does not support @p mode
     *         in the current color mode (checked before any promotion to
     *         full).
     */
    idfxx::future<void> start_refresh(refresh_mode mode = refresh_mode::full) {
        return unwrap(try_start_refresh(mode));
    }
#endif

    /**
     * @brief Refreshes the panel from the controller's RAM.
     *
     * Drives the physical ink update, making previously written pixel data
     * visible, and blocks until the controller's BUSY line reports
     * completion. Depending on the panel, a full refresh takes seconds and a
     * partial refresh takes well under a second. Use
     * @ref try_start_refresh to do other work while the glass updates. A
     * driver that is given an event loop also posts @ref refresh_done on it
     * when the update finishes.
     *
     * A @ref refresh_mode::partial refresh needs a baseline image from a
     * previous refresh to diff against. The first refresh after construction,
     * @ref try_wake, or a color-mode change is silently promoted to
     * @ref refresh_mode::full. @ref try_restore_baseline re-establishes a
     * baseline without a refresh.
     *
     * @param mode The refresh style to use.
     * @return Success, or an error.
     * @retval timeout The BUSY line did not release in time. The update
     *         keeps running. The next panel operation waits for it to
     *         complete before proceeding.
     * @retval invalid_state The panel is asleep.
     * @retval not_supported The driver does not support @p mode in the
     *         current color mode (e.g. `fast`/`partial` in
     *         @ref color_mode::gray4 on current drivers), checked before
     *         any promotion to full.
     */
    [[nodiscard]] result<void> try_refresh(refresh_mode mode = refresh_mode::full) {
        if (auto r = _start_refresh(mode); !r) {
            return r;
        }
        return do_wait(std::nullopt);
    }

    /**
     * @brief Starts a refresh from the controller's RAM and returns a future.
     *
     * Starts the physical ink update and returns immediately with an
     * `idfxx::future` that completes when the controller's BUSY line
     * releases (see @ref start_refresh). The next panel operation first
     * completes the outstanding update. Dropping the future is safe. A
     * driver that is given an event loop also posts @ref refresh_done on it
     * when the update finishes.
     * Baseline handling, including the promotion of a partial request
     * without a baseline, matches @ref try_refresh.
     *
     * @param mode The refresh style to use.
     * @return A future that completes when the update finishes, or an error
     *         if the update could not be started. Waiting on the future
     *         fails with `errc::timeout` if the BUSY line does not release
     *         in time.
     * @retval invalid_state The panel is asleep.
     * @retval not_supported The driver does not support @p mode in the
     *         current color mode, checked before any promotion to full.
     */
    [[nodiscard]] result<idfxx::future<void>>
    try_start_refresh(refresh_mode mode = refresh_mode::full) {
        if (auto r = _start_refresh(mode); !r) {
            return error(r.error());
        }
        return _busy_future();
    }

    // =========================================================================
    // Color mode
    // =========================================================================

    /**
     * @brief Reports whether the driver can operate in a pixel format.
     *
     * Every driver supports @ref color_mode::mono. Support for
     * @ref color_mode::gray4 and @ref color_mode::color6 depends on the
     * controller and glass. @ref set_color_mode rejects any mode that this
     * function reports as unsupported with `errc::not_supported`.
     *
     * @code
     * if (display.supports(idfxx::epaper::color_mode::color6)) {
     *     display.set_color_mode(idfxx::epaper::color_mode::color6);
     * }
     * @endcode
     *
     * @param mode The pixel format to query.
     * @return true if the driver supports @p mode.
     */
    [[nodiscard]] bool supports(enum color_mode mode) const noexcept {
        return mode == color_mode::mono || do_supports(mode);
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Switches the panel's pixel format.
     *
     * Reconfigures the controller for the new pixel format (monochrome,
     * 4-level grayscale, or six-color) and invalidates the partial-refresh
     * baseline: the next refresh is promoted to @ref refresh_mode::full. A
     * no-op if the panel is already in the requested mode.
     *
     * If the change fails, @ref color_mode() still reports the previous mode,
     * but the controller can be configured for neither. Writes and refreshes
     * then report `errc::invalid_state` until a color-mode change or a
     * @ref wake succeeds.
     *
     * @param mode The pixel format to operate in.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state`
     *         if the panel is asleep, and `errc::not_supported` if
     *         @ref supports reports @p mode as unsupported.
     */
    void set_color_mode(enum color_mode mode) { unwrap(try_set_color_mode(mode)); }
#endif

    /**
     * @brief Switches the panel's pixel format.
     *
     * Reconfigures the controller for the new pixel format (monochrome,
     * 4-level grayscale, or six-color) and invalidates the partial-refresh
     * baseline: the next refresh is promoted to @ref refresh_mode::full. A
     * no-op if the panel is already in the requested mode.
     *
     * If the change fails, @ref color_mode() still reports the previous mode,
     * but the controller can be configured for neither. Writes and refreshes
     * then report `errc::invalid_state` until a color-mode change or a
     * @ref wake succeeds.
     *
     * @param mode The pixel format to operate in.
     * @return Success, or an error.
     * @retval invalid_state The panel is asleep.
     * @retval not_supported @ref supports reports @p mode as unsupported.
     */
    [[nodiscard]] result<void> try_set_color_mode(enum color_mode mode) {
        if (_asleep) {
            return error(errc::invalid_state);
        }
        if (!supports(mode)) {
            return error(errc::not_supported);
        }
        if (mode == _color_mode && !_mode_change_failed) {
            return {};
        }
        if (auto r = do_wait(std::nullopt); !r) {
            return r;
        }
        _has_baseline = false;
        if (auto r = do_set_color_mode(mode); !r) {
            // The controller can be configured for neither mode.
            _mode_change_failed = true;
            return r;
        }
        _color_mode = mode;
        _mode_change_failed = false;
        return {};
    }

    // =========================================================================
    // Border
    // =========================================================================

    /**
     * @brief Reports whether the driver can drive the panel's border as @p b.
     *
     * Drivers for glasses whose border is not selectable report false for
     * every value, including @ref border::white, which @ref border reports
     * for those drivers. @ref set_border rejects any value that this
     * function reports as unsupported with `errc::not_supported`.
     *
     * @code
     * if (display.supports(idfxx::epaper::border::hold)) {
     *     display.set_border(idfxx::epaper::border::hold);
     * }
     * @endcode
     *
     * @param b The border drive to query.
     * @return true if the driver supports @p b.
     */
    [[nodiscard]] bool supports(enum border b) const noexcept { return do_supports(b); }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Selects how the panel's border is driven.
     *
     * Stores the setting. The driver applies it at each subsequent full or
     * fast refresh. Refreshes that run as @ref refresh_mode::partial (not
     * promoted to full) always hold the border, whatever the setting.
     * Nothing is sent to the controller, so this call works while the panel
     * is asleep, does not wait for an outstanding update, and does not
     * invalidate the partial-refresh baseline.
     *
     * @code
     * display.set_border(idfxx::epaper::border::black);
     * display.refresh();            // the border turns black with this refresh
     * @endcode
     *
     * @param b The border drive to use.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::not_supported`
     *         if @ref supports reports @p b as unsupported.
     */
    void set_border(enum border b) { unwrap(try_set_border(b)); }
#endif

    /**
     * @brief Selects how the panel's border is driven.
     *
     * Stores the setting. The driver applies it at each subsequent full or
     * fast refresh. Refreshes that run as @ref refresh_mode::partial (not
     * promoted to full) always hold the border, whatever the setting.
     * Nothing is sent to the controller, so this call works while the panel
     * is asleep, does not wait for an outstanding update, and does not
     * invalidate the partial-refresh baseline.
     *
     * @param b The border drive to use.
     * @return Success, or an error.
     * @retval not_supported @ref supports reports @p b as unsupported.
     */
    [[nodiscard]] result<void> try_set_border(enum border b) {
        if (!supports(b)) {
            return error(errc::not_supported);
        }
        _border = b;
        return {};
    }

    // =========================================================================
    // Power management
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Puts the panel controller into deep sleep.
     *
     * ePaper retains its image without power, so sleeping between updates does
     * not change what is shown. Sleeping is strongly recommended, both to save
     * power and for panel longevity. Controllers left active can degrade the
     * glass. While the panel is asleep, writes and refreshes report
     * `errc::invalid_state`. Call @ref wake to resume. A no-op if the panel is
     * already asleep.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void sleep() { unwrap(try_sleep()); }

    /**
     * @brief Wakes the panel controller from deep sleep.
     *
     * ePaper controllers require a hardware reset to leave deep sleep, so
     * this pulses the driver's reset line and re-runs the full controller
     * initialization, restoring the configured color mode. The
     * partial-refresh baseline is lost: the next refresh is promoted to
     * @ref refresh_mode::full unless @ref restore_baseline re-establishes it.
     *
     * If the panel is awake, an outstanding update (see
     * @ref start_refresh) completes first, so the reset does not
     * interrupt the glass mid-update. If the BUSY line does not release
     * within the driver's configured timeout, the reset follows anyway. This
     * recovers a controller that hangs. The timeout must therefore be longer
     * than the slowest refresh of the panel.
     *
     * If the wake fails after the reset, the panel counts as asleep, and
     * only another wake can make it usable. @ref sleep then still puts the
     * controller into deep sleep.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state`
     *         if no reset line is configured, and `errc::timeout` if the
     *         BUSY line does not release in time after the reset.
     */
    void wake() { unwrap(try_wake()); }
#endif

    /**
     * @brief Puts the panel controller into deep sleep.
     *
     * ePaper retains its image without power, so sleeping between updates does
     * not change what is shown. Sleeping is strongly recommended, both to save
     * power and for panel longevity. Controllers left active can degrade the
     * glass. While the panel is asleep, writes and refreshes report
     * `errc::invalid_state`. Call @ref try_wake to resume. A no-op if the panel
     * is already asleep.
     *
     * @return Success, or an error.
     */
    result<void> try_sleep() {
        if (_asleep && !_wake_failed) {
            return {};
        }
        // Cutting power mid-waveform stresses the glass: let a running
        // update finish first. After a wake that failed, no update runs, and
        // BUSY can be stuck.
        if (!_wake_failed) {
            if (auto r = do_wait(std::nullopt); !r) {
                return r;
            }
        }
        if (auto r = do_sleep(); !r) {
            return r;
        }
        _asleep = true;
        _wake_failed = false;
        return {};
    }

    /**
     * @brief Wakes the panel controller from deep sleep.
     *
     * ePaper controllers require a hardware reset to leave deep sleep, so
     * this pulses the driver's reset line and re-runs the full controller
     * initialization, restoring the configured color mode. The
     * partial-refresh baseline is lost: the next refresh is promoted to
     * @ref refresh_mode::full unless @ref try_restore_baseline
     * re-establishes it.
     *
     * If the panel is awake, an outstanding update (see
     * @ref try_start_refresh) completes first, so the reset does not
     * interrupt the glass mid-update. If the BUSY line does not release
     * within the driver's configured timeout, the reset follows anyway. This
     * recovers a controller that hangs. The timeout must therefore be longer
     * than the slowest refresh of the panel.
     *
     * If the wake fails after the reset, the panel counts as asleep, and
     * only another wake can make it usable. @ref try_sleep then still puts the
     * controller into deep sleep.
     *
     * @return Success, or an error.
     * @retval invalid_state No reset line is configured.
     * @retval timeout The BUSY line did not release in time after the reset.
     */
    [[nodiscard]] result<void> try_wake() {
        // Resetting mid-waveform stresses the glass: let a running update
        // finish first. If the wait fails, the controller does not respond
        // correctly, and only the reset can recover it.
        if (!_asleep) {
            std::ignore = do_wait(std::nullopt);
        }
        if (auto r = do_wake(); !r) {
            if (_reset_gpio.is_connected()) {
                // The controller was reset but is not initialized. Only
                // another wake can make it usable. Its drive rails can be up,
                // so it still needs a sleep.
                _asleep = true;
                _wake_failed = true;
                _update_pending = false;
            }
            return r;
        }
        _asleep = false;
        _wake_failed = false;
        _update_pending = false;
        _mode_change_failed = false;
        _has_baseline = false;
        return {};
    }

protected:
    /**
     * @brief Constructs the panel base with the given dimensions and no
     *        control lines.
     *
     * The default @ref do_wait then returns success immediately. Drivers that
     * manage BUSY themselves should override it.
     *
     * @param width  Panel width in pixels.
     * @param height Panel height in pixels.
     */
    panel(size_t width, size_t height) noexcept
        : _width(width)
        , _height(height) {}

    /**
     * @brief Constructs the panel base with the given dimensions and
     *        control lines.
     *
     * The base then owns the physical control lines: the default
     * @ref do_wait waits for @p busy_gpio, and @ref hardware_reset pulses
     * @p reset_gpio. Configure the pin directions first (see
     * @ref configure_control_lines).
     *
     * @param width        Panel width in pixels.
     * @param height       Panel height in pixels.
     * @param busy_gpio    The BUSY input pin, or `gpio::nc()`.
     * @param busy_level   The level that the controller drives while busy.
     * @param busy_timeout Default maximum time to wait for BUSY to release.
     * @param reset_gpio   The reset output pin, or `gpio::nc()`.
     */
    panel(
        size_t width,
        size_t height,
        gpio busy_gpio,
        enum gpio::level busy_level,
        std::chrono::milliseconds busy_timeout,
        gpio reset_gpio
    ) noexcept
        : _width(width)
        , _height(height)
        , _busy_gpio(busy_gpio)
        , _busy_level(busy_level)
        , _busy_timeout(busy_timeout)
        , _reset_gpio(reset_gpio) {}

    panel(panel&&) noexcept = default;
    panel& operator=(panel&&) noexcept = default;

    /** @brief Returns the BUSY input pin (may be unconnected). */
    [[nodiscard]] gpio busy_gpio() const noexcept { return _busy_gpio; }

    /** @brief Returns the reset output pin (may be unconnected). */
    [[nodiscard]] gpio reset_gpio() const noexcept { return _reset_gpio; }

    /** @brief Returns the default BUSY timeout. */
    [[nodiscard]] std::chrono::milliseconds busy_timeout() const noexcept { return _busy_timeout; }

    // =========================================================================
    // Customization hooks
    //
    // Concrete drivers override these (typically privately). Each hook
    // implements the correspondingly named public method. The public
    // wrappers have already performed the validation common to all
    // controllers (the framebuffer's x_alignment, bounds, sleep state,
    // color-mode match, refresh-mode support, partial-refresh baseline
    // promotion). Every hook that commands the controller (do_write,
    // do_clear, do_restore_baseline, do_refresh, do_set_color_mode,
    // do_sleep, and do_wake on an awake panel) is preceded by a do_wait()
    // that completes any update that a previous do_refresh left running.
    // When do_has_shadow_frame() reports true, do_write and do_clear do not
    // wait for an update that is still running.
    // =========================================================================

    /// Hook for @ref try_write / @ref try_write_rows (monochrome). Uploads
    /// rows `[row_start, row_end)` of @p fb with its origin at (@p x, @p y).
    /// The placement is aligned and in-bounds, the row range is valid, and
    /// the panel is awake and in @ref color_mode::mono. Must not reference
    /// @p fb's storage after returning: callers may mutate the framebuffer
    /// immediately.
    [[nodiscard]] virtual result<void>
    do_write(const mono_framebuffer& fb, size_t row_start, size_t row_end, size_t x, size_t y) = 0;
    /// Hook for @ref try_write / @ref try_write_rows (grayscale). Uploads
    /// rows `[row_start, row_end)` of @p fb with its origin at (@p x, @p y).
    /// The placement is aligned and in-bounds, the row range is valid, and
    /// the panel is awake and in @ref color_mode::gray4. Must not reference
    /// @p fb's storage after returning: callers may mutate the framebuffer
    /// immediately. The default returns `errc::not_supported`. Drivers that
    /// report @ref color_mode::gray4 from @ref do_supports override it.
    /// Otherwise the panel never enters that mode, so this hook is never
    /// reached.
    [[nodiscard]] virtual result<void>
    do_write(const gray4_framebuffer& fb, size_t row_start, size_t row_end, size_t x, size_t y) {
        (void)fb;
        (void)row_start;
        (void)row_end;
        (void)x;
        (void)y;
        return error(errc::not_supported);
    }
    /// Hook for @ref try_write / @ref try_write_rows (six-color). Uploads
    /// rows `[row_start, row_end)` of @p fb with its origin at (@p x, @p y).
    /// The placement is aligned (even @p x) and in-bounds, the row range is
    /// valid, and the panel is awake and in @ref color_mode::color6. Must
    /// not reference @p fb's storage after returning: callers may mutate
    /// the framebuffer immediately. The default returns
    /// `errc::not_supported`. Drivers that report @ref color_mode::color6
    /// from @ref do_supports override it. Otherwise the panel never enters
    /// that mode, so this hook is never reached.
    [[nodiscard]] virtual result<void>
    do_write(const color6_framebuffer& fb, size_t row_start, size_t row_end, size_t x, size_t y) {
        (void)fb;
        (void)row_start;
        (void)row_end;
        (void)x;
        (void)y;
        return error(errc::not_supported);
    }

    /// Hook for @ref try_clear. Fills the entire image RAM with white in
    /// the current color mode. The panel is awake. The base class
    /// invalidates the partial-refresh baseline after a successful clear.
    [[nodiscard]] virtual result<void> do_clear() = 0;

    /// Hook for @ref try_restore_baseline. @p fb matches the panel's
    /// dimensions, and the panel is awake and in @ref color_mode::mono.
    /// Must load @p fb into both the old-image plane and the new-image
    /// plane, so that a later write of only a region followed by a
    /// partial refresh leaves the rest of the glass undisturbed. Must not
    /// reference @p fb's storage after returning. The base class records
    /// the baseline on success and invalidates it on failure. The default
    /// returns `errc::not_supported`.
    [[nodiscard]] virtual result<void> do_restore_baseline(const mono_framebuffer& fb) {
        (void)fb;
        return error(errc::not_supported);
    }

    /// Hook for @ref try_refresh / @ref try_start_refresh. The panel is
    /// awake, @p mode is one that @ref do_supports(refresh_mode) const
    /// accepts in the current color mode, and a `partial` request has
    /// already been promoted to `full` when no baseline exists.
    ///
    /// May return as soon as the update is started, while the glass is
    /// still updating. The base class waits via @ref do_wait before the
    /// next controller hook (and in @ref try_refresh). When
    /// @ref do_has_shadow_frame reports true, it does not wait before
    /// @ref do_write and @ref do_clear. The BUSY line must
    /// already be asserted on return, so that a @ref try_start_refresh
    /// future cannot read a stale idle level. A driver with work to do after
    /// the update (for example, re-arming an old-image plane) does it in
    /// @ref do_finish_refresh. If that work is also needed when a later step
    /// of this hook fails, call @ref update_started before that step.
    [[nodiscard]] virtual result<void> do_refresh(refresh_mode mode) = 0;

    /// Hook for the work that is left when an update has finished, such as
    /// powering off the drive rails. The default @ref do_wait calls it once
    /// for each update, after BUSY has released. If it fails, the work stays
    /// outstanding, and the next @ref do_wait calls it again. A reset by
    /// @ref try_wake discards the update and this work. The default does
    /// nothing.
    [[nodiscard]] virtual result<void> do_finish_refresh() { return {}; }

    /// Hook for @ref supports. Reports whether the driver can operate in
    /// @p mode, which is never @ref color_mode::mono (always supported).
    /// @ref try_set_color_mode rejects a mode that this hook reports as
    /// unsupported before calling @ref do_set_color_mode. Every driver declares
    /// its pixel formats explicitly, and a newly added mode is unsupported
    /// until a driver reports support for it.
    [[nodiscard]] virtual bool do_supports(enum color_mode mode) const noexcept = 0;

    /// Hook for refresh-mode validation. Reports whether the driver can
    /// perform a @p mode refresh in the current color mode.
    /// @ref try_refresh and @ref try_start_refresh reject a mode that this
    /// hook reports as unsupported with `errc::not_supported`. They do this
    /// before they promote a `partial` request without a baseline to `full`.
    /// @ref do_refresh only receives supported modes. The default supports
    /// every mode.
    [[nodiscard]] virtual bool do_supports(refresh_mode mode) const noexcept {
        (void)mode;
        return true;
    }

    /// Hook for border-drive validation. Reports whether the driver can
    /// drive the panel's border electrode as @p b. @ref try_set_border
    /// rejects a value that this hook reports as unsupported. There is no
    /// matching setter hook: the base class stores the setting, and drivers
    /// consult @ref border() in @ref do_refresh. A driver that reports support must
    /// honor the documented contract there: drive the border as selected
    /// on full and fast refreshes, never drive it on a
    /// @ref refresh_mode::partial refresh, and never drive it while
    /// @ref border::hold is selected. The default reports every value as
    /// unsupported, so a driver whose border is not selectable needs no
    /// change.
    [[nodiscard]] virtual bool do_supports(enum border b) const noexcept {
        (void)b;
        return false;
    }

    /// Hook for @ref try_set_color_mode. Called only for an actual mode
    /// change, to a mode that @ref do_supports accepts (or back to
    /// @ref color_mode::mono), while the panel is awake. After a change that
    /// failed, it can also be called for the mode that @ref color_mode()
    /// reports. It must then configure the controller again. The default returns
    /// `errc::not_supported`. Drivers that support a mode other than
    /// @ref color_mode::mono override it.
    [[nodiscard]] virtual result<void> do_set_color_mode(enum color_mode mode) {
        (void)mode;
        return error(errc::not_supported);
    }

    /// Hook for @ref try_sleep. Called only while the panel is awake.
    [[nodiscard]] virtual result<void> do_sleep() = 0;
    /// Hook for @ref try_wake. Must hardware-reset the controller,
    /// re-initialize it, and restore the current color mode.
    [[nodiscard]] virtual result<void> do_wake() = 0;

    /// Hook for the wait that the base performs before every controller hook,
    /// and for the completion of @ref try_refresh. A `std::nullopt` timeout
    /// selects the driver's configured default. The default implementation
    /// waits for the BUSY line configured at construction (see @ref wait_busy).
    /// It then calls @ref do_finish_refresh if an update is outstanding.
    [[nodiscard]] virtual result<void> do_wait(std::optional<std::chrono::milliseconds> timeout) {
        if (auto r = wait_busy(timeout); !r) {
            return r;
        }
        if (_update_pending) {
            if (auto r = do_finish_refresh(); !r) {
                return r;
            }
            _update_pending = false;
        }
        return {};
    }

    /// Hook that reports whether the driver keeps a shadow frame: a copy of
    /// the frame in host memory. Such a driver's @ref do_write and
    /// @ref do_clear change only the shadow frame and send nothing to the
    /// controller. Its @ref do_refresh sends the shadow frame to the
    /// controller before it starts the update, and nothing else reads the
    /// shadow frame while the glass updates. When this hook
    /// reports true, the base calls @ref do_write and @ref do_clear without
    /// first waiting for a running update. A write or clear then does not
    /// block while the glass updates. If an outstanding update has already
    /// finished, the base still calls @ref do_wait first, so that
    /// @ref do_finish_refresh does not stay outstanding. The other hooks are
    /// always preceded by @ref do_wait. The default reports false.
    [[nodiscard]] virtual bool do_has_shadow_frame() const noexcept { return false; }

    /**
     * @brief Records that an update is outstanding.
     *
     * The base records this itself when @ref do_refresh succeeds. Call this
     * from @ref do_refresh only if @ref do_finish_refresh must also run when
     * a later step of @ref do_refresh fails.
     */
    void update_started() noexcept { _update_pending = true; }

    /**
     * @brief Puts the controller into deep sleep when the driver is done
     *        with it.
     *
     * An active controller degrades the glass. Call this from the driver's
     * destructor, and from its move assignment before the panel is replaced.
     * Do not call it on a moved-from panel. An outstanding update finishes
     * first, because deep sleep during a waveform also stresses the glass.
     * Errors are ignored. Does nothing if the controller is in deep sleep.
     */
    void shut_down() noexcept;

#ifdef CONFIG_ESP_EVENT_POST_FROM_ISR
    /**
     * @brief Makes the panel post @ref refresh_done and @ref refresh_timeout
     * on an event loop.
     *
     * Shared helper for driver factories that accept an event loop. It
     * installs a GPIO interrupt on the BUSY pin configured at construction.
     * While a refresh runs, the interrupt fires when the line releases. Each
     * refresh then posts @ref refresh_done on @p loop. While a refresh runs,
     * @ref wait_busy also returns at the interrupt instead of reading the pin
     * once per RTOS tick. Without a BUSY pin, the panel posts the event as
     * soon as each refresh starts.
     *
     * If the line does not release within the busy timeout configured at
     * construction, the panel posts @ref refresh_timeout instead. The time
     * starts when the refresh starts. A refresh that has timed out posts
     * nothing more.
     *
     * The GPIO ISR service must already be installed (see
     * `idfxx::gpio::install_isr_service()`) without `intr_flag::iram`. The
     * panel's interrupt handler is not in IRAM. The panel removes the
     * interrupt when it is destroyed. If the loop's queue is full when the
     * refresh ends, the event is lost. A @ref hardware_reset during a
     * refresh ends the refresh without an event.
     *
     * An event can arrive while the panel is being destroyed or assigned to,
     * because both can wait for a refresh that still runs. Remove each
     * listener that uses the panel first.
     *
     * The interrupt cannot fire in light sleep. With
     * CONFIG_PM_ENABLE, the panel therefore keeps the chip out of automatic
     * light sleep until the refresh finishes or times out. If the
     * application starts a light sleep itself and the line releases during
     * it, the panel posts the event after the chip wakes.
     *
     * @param loop The loop to post on. It must outlive the panel.
     * @return Success, or an error.
     * @retval invalid_state Refresh events are already enabled, or the GPIO
     *         ISR service is not installed.
     * @retval not_supported The GPIO ISR service was installed with
     *         `intr_flag::iram`.
     *
     * @note Only available when CONFIG_ESP_EVENT_POST_FROM_ISR is enabled in menuconfig.
     */
    [[nodiscard]] result<void> enable_refresh_events(event_loop& loop);
#endif

    /**
     * @brief Configures the direction of the BUSY and reset pins.
     *
     * Shared helper for driver factories, run before construction. It sets
     * @p busy_gpio as an input (the panel drives it, so no pull is needed).
     * When @p reset_gpio is connected, it sets that pin as an output that
     * idles high.
     *
     * @param busy_gpio  The BUSY input pin (required).
     * @param reset_gpio The reset output pin, or `gpio::nc()`.
     * @return Success, or an error.
     * @retval invalid_arg @p busy_gpio is not connected.
     */
    [[nodiscard]] static result<void> configure_control_lines(gpio busy_gpio, gpio reset_gpio);

    /**
     * @brief Waits for the BUSY line to release.
     *
     * Waits until the BUSY pin configured at construction leaves the busy
     * level. Reports `errc::timeout` if it does not release in time. Returns
     * success immediately if no BUSY pin is configured. While a refresh runs
     * on a panel with refresh events (see @ref enable_refresh_events), the
     * wait ends at the interrupt for the release, and reads the pin at least
     * every 50 ms. Otherwise, it reads the pin once per RTOS tick.
     *
     * @param timeout Maximum time to wait, or `std::nullopt` for the
     *                default configured at construction.
     * @return Success, or an error.
     * @retval timeout The BUSY line did not release in time.
     */
    [[nodiscard]] result<void>
    wait_busy(std::optional<std::chrono::milliseconds> timeout = std::nullopt);

    /**
     * @brief Reports whether the controller is busy.
     *
     * Reads the BUSY pin configured at construction once, without waiting.
     *
     * @return True if the BUSY pin is at the busy level. False if it is not,
     *         or if no BUSY pin is configured.
     */
    [[nodiscard]] bool is_busy() const noexcept {
        return _busy_gpio.is_connected() && _busy_gpio.get_level() == _busy_level;
    }

    /**
     * @brief Pulses the reset line and waits for the controller to settle.
     *
     * Drives the reset pin configured at construction low for @p pulse,
     * back high for @p pulse, then waits for the BUSY line to release.
     *
     * @param pulse How long to hold the reset line low, and to wait after
     *              releasing it before polling BUSY.
     * @return Success, or an error.
     * @retval invalid_state No reset pin is configured.
     * @retval timeout The BUSY line did not release after the reset.
     */
    [[nodiscard]] result<void>
    hardware_reset(std::chrono::milliseconds pulse = std::chrono::milliseconds{10});

private:
    // Waits before a write or a clear, if the driver needs it.
    [[nodiscard]] result<void> _prepare_write();

    template<typename FB>
    [[nodiscard]] result<void> _try_write_rows(
        const FB& fb,
        enum color_mode expected,
        size_t row_start,
        size_t row_end,
        size_t x,
        size_t y
    );

    // Shared body of try_refresh / try_start_refresh: validates, settles the
    // previous update, starts this one, and records the baseline.
    [[nodiscard]] result<void> _start_refresh(refresh_mode mode);

    // A future that completes when the BUSY line releases. It captures the
    // line and the busy signal by value (never `this`), so it stays valid if
    // the panel is moved or destroyed. It is done immediately when no BUSY
    // line is configured.
    [[nodiscard]] idfxx::future<void> _busy_future() const;

    // The BUSY interrupt state of a panel with refresh events: the
    // interrupt, the timer that limits a refresh, the event loop, and the
    // semaphore that wakes waiters.
    // Defined in panel.cpp. Futures share it, so it can outlive the panel.
    struct busy_signal;

    // Owns the panel's busy_signal. Destroying or move-assigning the owner
    // removes the interrupt and the timer, and wakes the waiters, which then
    // read the pin once per tick. The panel's moves can stay defaulted,
    // because the owner does this itself.
    class busy_signal_owner {
    public:
        busy_signal_owner() = default;
        busy_signal_owner(busy_signal_owner&&) noexcept = default;
        busy_signal_owner& operator=(busy_signal_owner&& other) noexcept;
        ~busy_signal_owner();

        busy_signal_owner(const busy_signal_owner&) = delete;
        busy_signal_owner& operator=(const busy_signal_owner&) = delete;

        std::shared_ptr<busy_signal> signal;
    };

    // Shared body of wait_busy and the start_refresh future. `signal` may be
    // null.
    [[nodiscard]] static result<void> _wait_busy(
        gpio busy,
        enum gpio::level busy_level,
        busy_signal* signal,
        std::optional<std::chrono::milliseconds> timeout,
        std::chrono::milliseconds default_timeout
    );

    size_t _width;
    size_t _height;
    gpio _busy_gpio = gpio::nc();
    enum gpio::level _busy_level = gpio::level::high;
    std::chrono::milliseconds _busy_timeout{15'000};
    gpio _reset_gpio = gpio::nc();
    busy_signal_owner _busy_signal;
    enum color_mode _color_mode = color_mode::mono;
    enum border _border = border::white;
    bool _asleep = false;
    // Whether a wake failed after the reset, so that the controller can be
    // active although _asleep is true.
    bool _wake_failed = false;
    // Whether the controller holds a refreshed image that a partial update
    // can diff against. Set by refreshes and restore_baseline. Cleared by
    // wake, clears, color-mode changes, and a failed refresh or
    // restore_baseline.
    bool _has_baseline = false;
    // Set by a color-mode change that failed. Cleared by one that succeeds,
    // and by a wake.
    bool _mode_change_failed = false;
    // Whether an update was started and do_finish_refresh has not succeeded
    // since.
    bool _update_pending = false;
};

} // namespace idfxx::epaper

namespace idfxx {

/**
 * @headerfile <idfxx/epaper/panel>
 * @brief Returns a string representation of a refresh mode.
 *
 * @param m The refresh mode to convert.
 * @return The enumerator name (e.g. "full"), or "unknown(N)" for unrecognized values.
 */
[[nodiscard]] inline std::string to_string(epaper::refresh_mode m) {
    switch (m) {
    case epaper::refresh_mode::full:
        return "full";
    case epaper::refresh_mode::fast:
        return "fast";
    case epaper::refresh_mode::partial:
        return "partial";
    default:
        return "unknown(" + std::to_string(std::to_underlying(m)) + ')';
    }
}

/**
 * @headerfile <idfxx/epaper/panel>
 * @brief Returns a string representation of a pixel format.
 *
 * @param m The color mode to convert.
 * @return The enumerator name (e.g. "gray4"), or "unknown(N)" for unrecognized values.
 */
[[nodiscard]] inline std::string to_string(epaper::color_mode m) {
    switch (m) {
    case epaper::color_mode::mono:
        return "mono";
    case epaper::color_mode::gray4:
        return "gray4";
    case epaper::color_mode::color6:
        return "color6";
    default:
        return "unknown(" + std::to_string(std::to_underlying(m)) + ')';
    }
}

/**
 * @headerfile <idfxx/epaper/panel>
 * @brief Returns a string representation of a border drive mode.
 *
 * @param b The border mode to convert.
 * @return The enumerator name (e.g. "hold"), or "unknown(N)" for unrecognized values.
 */
[[nodiscard]] inline std::string to_string(epaper::border b) {
    switch (b) {
    case epaper::border::white:
        return "white";
    case epaper::border::black:
        return "black";
    case epaper::border::hold:
        return "hold";
    default:
        return "unknown(" + std::to_string(std::to_underlying(b)) + ')';
    }
}

} // namespace idfxx

/** @} */ // end of idfxx_epaper

#ifdef CONFIG_IDFXX_STD_FORMAT
/** @cond INTERNAL */
#include <algorithm>
#include <format>
namespace std {
template<>
struct formatter<idfxx::epaper::refresh_mode> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::epaper::refresh_mode v, FormatContext& ctx) const {
        auto s = idfxx::to_string(v);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
template<>
struct formatter<idfxx::epaper::color_mode> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::epaper::color_mode v, FormatContext& ctx) const {
        auto s = idfxx::to_string(v);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
template<>
struct formatter<idfxx::epaper::border> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::epaper::border v, FormatContext& ctx) const {
        auto s = idfxx::to_string(v);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
} // namespace std
/** @endcond */
#endif // CONFIG_IDFXX_STD_FORMAT

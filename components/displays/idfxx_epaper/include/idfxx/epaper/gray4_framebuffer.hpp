// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/epaper/gray4_framebuffer>
 * @file gray4_framebuffer.hpp
 * @brief Framebuffer for 4-level grayscale ePaper displays.
 * @ingroup idfxx_epaper
 */

#include "sdkconfig.h"

#include <idfxx/epaper/color>
#include <idfxx/error>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

/**
 * @headerfile <idfxx/epaper/gray4_framebuffer>
 * @brief ePaper display driver classes.
 */
namespace idfxx::epaper {

/**
 * @headerfile <idfxx/epaper/gray4_framebuffer>
 * @brief In-memory framebuffer for 4-level grayscale ePaper displays.
 *
 * Each pixel is a @ref gray4 level (2 bits). The levels are stored as two
 * separate 1-bit-per-pixel planes. Plane 0 holds bit 0 of each pixel's
 * level, and plane 1 holds bit 1. This is how ePaper controllers consume
 * grayscale data: one plane per controller RAM bank. Within each plane, the
 * layout is the same as in @ref mono_framebuffer. It is row-major and
 * MSB-first, with rows padded to whole bytes (@ref stride_bytes).
 *
 * A new framebuffer starts all-white (`gray4::white`, level 0), so generic
 * drawing code that clears with a value-initialized pixel (e.g.
 * `idfxx::gfx::canvas::clear`) clears to blank paper.
 *
 * Draw into the framebuffer with @ref set_pixel, @ref fill and @ref clear.
 * Then upload it to a panel's RAM with @ref panel::write (full frame) or
 * @ref panel::write_rows (a horizontal band), and make it visible with
 * @ref panel::refresh. This is a plain value type: copyable, movable, and
 * independent of any panel.
 *
 * @code
 * display.set_color_mode(idfxx::epaper::color_mode::gray4);
 * idfxx::epaper::gray4_framebuffer fb(display.width(), display.height());
 * fb.set_pixel(10, 20, idfxx::epaper::gray4::dark);
 * display.write(fb);
 * display.refresh();
 * @endcode
 */
class gray4_framebuffer {
public:
    /** @brief The value type written by @ref set_pixel. */
    using pixel_type = gray4;

    /**
     * @brief Destination-column alignment required by @ref panel::write.
     * Eight pixels share a byte in each plane, so a framebuffer must start on
     * a byte boundary.
     */
    static constexpr size_t x_alignment = 8;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a framebuffer of the given dimensions, with all pixels white.
     *
     * @param width  Width in pixels. Must be non-zero.
     * @param height Height in pixels. Must be non-zero.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error (e.g. invalid dimensions).
     */
    [[nodiscard]] explicit gray4_framebuffer(size_t width, size_t height)
        : gray4_framebuffer(unwrap(make(width, height))) {}
#endif

    /**
     * @brief Creates a framebuffer of the given dimensions, with all pixels white.
     *
     * @param width  Width in pixels. Must be non-zero.
     * @param height Height in pixels. Must be non-zero.
     *
     * @return The new gray4_framebuffer, or an error.
     * @retval idfxx::errc::invalid_arg if @p width or @p height is zero, or the size in bytes
     *         does not fit in a `size_t`.
     */
    [[nodiscard]] static result<gray4_framebuffer> make(size_t width, size_t height) {
        if (width == 0 || height == 0) {
            return error(errc::invalid_arg);
        }
        const size_t stride = width / 8 + (width % 8 != 0 ? 1 : 0);
        if (height > SIZE_MAX / 2 / stride) {
            return error(errc::invalid_arg);
        }
        // Both planes live in one allocation: plane 0 first, then plane 1.
        return gray4_framebuffer{width, height, std::vector<uint8_t>(2 * stride * height)};
    }

    /** @brief Returns the width in pixels. */
    [[nodiscard]] size_t width() const noexcept { return _width; }

    /** @brief Returns the height in pixels. */
    [[nodiscard]] size_t height() const noexcept { return _height; }

    /**
     * @brief Returns the number of bytes per row within each plane.
     *
     * Rows are padded to whole bytes: `(width() + 7) / 8`. Padding bits sit
     * past the right edge and stay white.
     *
     * @return The row stride, in bytes.
     */
    [[nodiscard]] size_t stride_bytes() const noexcept { return (_width + 7) / 8; }

    /**
     * @brief Sets a single pixel to the given gray level.
     *
     * Out-of-range coordinates are ignored.
     *
     * @param x     Column, in `[0, width())`.
     * @param y     Row, in `[0, height())`.
     * @param level The gray level to write.
     */
    void set_pixel(size_t x, size_t y, gray4 level) noexcept {
        if (x >= _width || y >= _height) {
            return;
        }
        const size_t index = y * stride_bytes() + x / 8;
        const uint8_t mask = static_cast<uint8_t>(1u << (7 - x % 8));
        const auto bits = std::to_underlying(level);
        _set_plane_bit(_data[index], mask, (bits & 0x01) != 0);
        _set_plane_bit(_data[_plane_size() + index], mask, (bits & 0x02) != 0);
    }

    /**
     * @brief Returns the gray level of a single pixel.
     *
     * @param x Column, in `[0, width())`.
     * @param y Row, in `[0, height())`.
     * @return The pixel's gray level, or `gray4::white` if the coordinates are
     *         out of range.
     */
    [[nodiscard]] gray4 get_pixel(size_t x, size_t y) const noexcept {
        if (x >= _width || y >= _height) {
            return gray4::white;
        }
        const size_t index = y * stride_bytes() + x / 8;
        const uint8_t mask = static_cast<uint8_t>(1u << (7 - x % 8));
        uint8_t bits = 0;
        if ((_data[index] & mask) != 0) {
            bits |= 0x01;
        }
        if ((_data[_plane_size() + index] & mask) != 0) {
            bits |= 0x02;
        }
        return static_cast<gray4>(bits);
    }

    /**
     * @brief Sets every pixel to the given gray level.
     * @param level The gray level to fill with.
     */
    void fill(gray4 level) noexcept {
        const auto bits = std::to_underlying(level);
        auto plane0 = std::span<uint8_t>(_data).first(_plane_size());
        auto plane1 = std::span<uint8_t>(_data).last(_plane_size());
        std::ranges::fill(plane0, (bits & 0x01) != 0 ? uint8_t{0xFF} : uint8_t{0x00});
        std::ranges::fill(plane1, (bits & 0x02) != 0 ? uint8_t{0xFF} : uint8_t{0x00});
        // Keep the row padding bits white (level 0) in both planes.
        if (_width % 8 != 0) {
            const auto pixels = static_cast<uint8_t>(~(0xFF >> (_width % 8)));
            const size_t stride = stride_bytes();
            for (size_t y = 0; y < _height; ++y) {
                plane0[y * stride + stride - 1] &= pixels;
                plane1[y * stride + stride - 1] &= pixels;
            }
        }
    }

    /** @brief Blanks every pixel to white (equivalent to `fill(gray4::white)`). */
    void clear() noexcept { fill(gray4::white); }

    /**
     * @brief Returns the raw pixel data of one plane.
     *
     * Each plane holds `stride_bytes() * height()` bytes in the row-major
     * MSB-first layout described in the class documentation. Plane 0 holds
     * bit 0 of each pixel's gray level, and plane 1 holds bit 1.
     *
     * Unlike @ref set_pixel / @ref get_pixel, the raw views do not tolerate
     * out-of-range arguments: passing one is undefined behavior.
     *
     * @param index The plane to view: 0 or 1.
     * @return A read-only view of the plane's pixel data.
     */
    [[nodiscard]] std::span<const uint8_t> plane(size_t index) const noexcept {
        return std::span<const uint8_t>(_data).subspan(index * _plane_size(), _plane_size());
    }

    /**
     * @brief Returns the raw pixel data of one plane for modification.
     *
     * The same `stride_bytes() * height()` bytes as the read-only overload,
     * in the same layout, for filling a whole plane in one copy, for example
     * to load a previously saved frame.
     *
     * Bytes written this way are not checked. The pixel accessors keep the
     * padding bits past the right edge white (clear in both planes). Raw
     * writes should keep them white too, because padding is uploaded to the
     * panel along with its row. Passing an out-of-range @p index is undefined
     * behavior.
     *
     * @param index The plane to view: 0 or 1.
     * @return A mutable view of the plane's pixel data.
     */
    [[nodiscard]] std::span<uint8_t> plane(size_t index) noexcept {
        return std::span<uint8_t>(_data).subspan(index * _plane_size(), _plane_size());
    }

    /**
     * @brief Returns the raw bytes of a single row of one plane.
     *
     * Unlike @ref set_pixel / @ref get_pixel, the raw views do not tolerate
     * out-of-range arguments: passing one is undefined behavior.
     *
     * @param index The plane to view: 0 or 1.
     * @param y     Row, in `[0, height())`.
     * @return A read-only view of the row's @ref stride_bytes bytes.
     */
    [[nodiscard]] std::span<const uint8_t> plane_row(size_t index, size_t y) const noexcept {
        return plane(index).subspan(y * stride_bytes(), stride_bytes());
    }

private:
    gray4_framebuffer(size_t width, size_t height, std::vector<uint8_t> data)
        : _width(width)
        , _height(height)
        , _data(std::move(data)) {}

    [[nodiscard]] size_t _plane_size() const noexcept { return stride_bytes() * _height; }

    static void _set_plane_bit(uint8_t& byte, uint8_t mask, bool on) noexcept {
        if (on) {
            byte |= mask;
        } else {
            byte &= static_cast<uint8_t>(~mask);
        }
    }

    size_t _width;
    size_t _height;
    std::vector<uint8_t> _data; // plane 0 followed by plane 1
};

} // namespace idfxx::epaper

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/image>
 * @file image.hpp
 * @brief Pixel images: views, owning buffers, orientation transforms and geometry.
 *
 * @defgroup idfxx_image Image Component
 * @brief In-memory pixel images, the eight EXIF orientations, and placing images on a screen.
 *
 * Provides a small vocabulary for decoded images held in memory:
 *
 * - @ref idfxx::image::rgb888, a 24-bit RGB pixel.
 * - @ref idfxx::image::view, a non-owning, row-major window onto pixels
 *   (optionally strided, so a view can address a rectangle inside a larger
 *   image).
 * - @ref idfxx::image::buffer, an owning, tightly packed image with a
 *   configurable allocator (e.g. to place large images in PSRAM).
 * - @ref idfxx::image::orientation, the eight EXIF orientations, with
 *   functions to invert and compose them, map pixel coordinates through them,
 *   and apply them to an image (@ref idfxx::image::orient,
 *   @ref idfxx::image::oriented).
 * - @ref idfxx::image::sink, the interface through which a producer such as
 *   an image decoder delivers pixels block by block.
 * - @ref idfxx::image::rect, @ref idfxx::image::size and
 *   @ref idfxx::image::filter, the vocabulary for placing an image on a
 *   screen.
 * - @ref idfxx::image::renderer, which takes the rows of an image and delivers
 *   the rows of the picture placed on a screen. It turns the picture to its
 *   displayed orientation, crops it, resamples it to the size of its target
 *   rectangle, and clips it to the screen. It works row by row, so an image far
 *   larger than the available memory can be shown. Memory for a whole output
 *   frame is needed only for orientations that cannot be produced top to
 *   bottom.
 * - @ref idfxx::image::render, which connects a decoder to a renderer: it
 *   reads the image's orientation, picks the decode scale, and decodes through
 *   the renderer.
 *
 * Images, views and orientations have no failure modes. Their functions have
 * documented preconditions instead of error results. Memory allocation follows
 * the allocator's own behavior. Only a @ref idfxx::image::sink reports errors.
 * It returns them to the producer that feeds it. Rendering can fail, and
 * returns or throws an error.
 *
 * Depends on @ref idfxx_core for error handling.
 *
 * @code
 * idfxx::image::buffer<> photo(640, 480);
 * decode_jpeg_into(photo);                        // fills photo's pixels
 *
 * // Display upright according to the photo's EXIF orientation tag.
 * auto o = static_cast<idfxx::image::orientation>(exif_orientation_tag);
 * idfxx::image::buffer<> upright = idfxx::image::oriented(photo, o);
 * @endcode
 *
 * @code
 * idfxx::memory_source src{jpeg_bytes};
 * idfxx::jpeg::decoder dec(src);
 *
 * // Fill a 320x240 screen, upright according to the image's EXIF orientation.
 * // write_rows() stands for your own display code.
 * idfxx::image::render(
 *     dec,
 *     [&](idfxx::image::point at, idfxx::image::view<const idfxx::image::rgb888> rows)
 *         -> idfxx::result<void> {
 *         return write_rows(at, rows);
 *     },
 *     {},
 *     {.screen_width = 320, .screen_height = 240}
 * );
 * @endcode
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/error>
#include <idfxx/flags>
#include <idfxx/memory>
#include <idfxx/required>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <esp_err.h>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

/**
 * @headerfile <idfxx/image>
 * @brief Pixel images, views, and orientation transforms.
 */
namespace idfxx::image {

/**
 * @headerfile <idfxx/image>
 * @brief Error codes for working with images.
 */
enum class errc : esp_err_t {
    // clang-format off
    too_large = 1, /*!< Rendering or decoding needs more working memory than the configured limit. */
    // clang-format on
};

/**
 * @headerfile <idfxx/image>
 * @brief Error category for image errors.
 */
class error_category : public std::error_category {
public:
    /**
     * @brief Returns the name of the error category.
     *
     * @return The category name.
     */
    [[nodiscard]] const char* name() const noexcept override final;

    /**
     * @brief Returns a human-readable message for the given error code.
     *
     * @param ec The error code value.
     *
     * @return A descriptive error message.
     */
    [[nodiscard]] std::string message(int ec) const override final;
};

/**
 * @headerfile <idfxx/image>
 * @brief Returns a reference to the image error category singleton.
 *
 * @return Reference to the singleton image::error_category instance.
 */
[[nodiscard]] const error_category& image_category() noexcept;

/**
 * @headerfile <idfxx/image>
 * @brief Creates an error code from an idfxx::image::errc value.
 *
 * @param e The image error code.
 *
 * @return The corresponding std::error_code in the image category.
 */
[[nodiscard]] inline std::error_code make_error_code(errc e) noexcept {
    return {std::to_underlying(e), image_category()};
}

/**
 * @headerfile <idfxx/image>
 * @brief A 24-bit RGB pixel with 8 bits per channel.
 *
 * Laid out as three consecutive bytes in red, green, blue order, so an array
 * of `rgb888` has the same memory layout as packed RGB888 image data.
 */
struct rgb888 {
    uint8_t r = 0; ///< Red channel (0-255).
    uint8_t g = 0; ///< Green channel (0-255).
    uint8_t b = 0; ///< Blue channel (0-255).

    /**
     * @brief Compares two pixels channel by channel.
     *
     * @param other The pixel to compare with.
     * @return true if all three channels are equal.
     */
    [[nodiscard]] constexpr bool operator==(const rgb888& other) const noexcept = default;
};

static_assert(sizeof(rgb888) == 3, "rgb888 must be exactly three bytes");
static_assert(std::is_trivially_copyable_v<rgb888>, "rgb888 must be trivially copyable");
static_assert(std::is_standard_layout_v<rgb888>, "rgb888 must be standard layout");

/**
 * @headerfile <idfxx/image>
 * @brief A non-owning, row-major view of a two-dimensional pixel array.
 *
 * Pixels of a row are contiguous, and the first pixels of consecutive rows are
 * `stride()` pixels apart. With a stride wider than the width, a view can
 * address a rectangular region inside a larger image (see @ref subview).
 *
 * A view is cheap to copy and does not own its pixels. The underlying storage
 * must outlive it. Constness is shallow, as with `std::span`. A
 * `const view<P>` still grants mutable access to the pixels, while
 * `view<const P>` is read-only. A `view<P>` converts implicitly to
 * `view<const P>`.
 *
 * @tparam P The pixel type, optionally const-qualified.
 *
 * @code
 * std::array<idfxx::image::rgb888, 4 * 3> pixels{};
 * idfxx::image::view<idfxx::image::rgb888> v(pixels.data(), 4, 3);
 *
 * v[1, 2] = {255, 0, 0};                  // pixel at x = 1, y = 2
 * auto inner = v.subview(1, 1, 2, 2);     // 2x2 region, stride 4
 * for (auto& px : inner.row(0)) {
 *     px = {0, 0, 255};
 * }
 * @endcode
 */
template<typename P>
class view {
public:
    /// @brief The pixel type as accessed through the view (possibly const).
    using pixel_type = P;
    /// @brief The pixel type without const qualification.
    using value_type = std::remove_const_t<P>;

    /**
     * @brief Constructs an empty view (0x0, no pixels).
     */
    constexpr view() noexcept = default;

    /**
     * @brief Constructs a view of tightly packed pixels.
     *
     * The stride equals the width.
     *
     * @param data Pointer to the first pixel (top-left). Must address at least
     *             `width * height` pixels.
     * @param width Width in pixels.
     * @param height Height in pixels.
     */
    constexpr view(P* data, size_t width, size_t height) noexcept
        : _data(data)
        , _width(width)
        , _height(height)
        , _stride(width) {}

    /**
     * @brief Constructs a view of pixels with a given row stride.
     *
     * @param data Pointer to the first pixel (top-left). Must address at least
     *             `(height - 1) * stride + width` pixels when the view is not
     *             empty.
     * @param width Width in pixels.
     * @param height Height in pixels.
     * @param stride Distance, in pixels, between the starts of consecutive
     *               rows.
     * @pre `stride >= width`.
     */
    constexpr view(P* data, size_t width, size_t height, size_t stride) noexcept
        : _data(data)
        , _width(width)
        , _height(height)
        , _stride(stride) {}

    /**
     * @brief Converts a mutable view to a read-only view of the same pixels.
     *
     * @tparam U The source view's (non-const) pixel type. `P` must be `const U`.
     * @param other The view to convert.
     */
    template<typename U>
        requires(std::is_const_v<P> && std::same_as<const U, P> && !std::same_as<U, P>)
    constexpr view(const view<U>& other) noexcept
        : _data(other.data())
        , _width(other.width())
        , _height(other.height())
        , _stride(other.stride()) {}

    /**
     * @brief Returns a pointer to the top-left pixel.
     *
     * @return The pointer that the view was constructed with, or nullptr for a
     *         default-constructed view.
     */
    [[nodiscard]] constexpr P* data() const noexcept { return _data; }

    /**
     * @brief Returns the width in pixels.
     *
     * @return The number of pixels in each row.
     */
    [[nodiscard]] constexpr size_t width() const noexcept { return _width; }

    /**
     * @brief Returns the height in pixels.
     *
     * @return The number of rows.
     */
    [[nodiscard]] constexpr size_t height() const noexcept { return _height; }

    /**
     * @brief Returns the row stride in pixels.
     *
     * @return The distance, in pixels, between the starts of consecutive rows.
     */
    [[nodiscard]] constexpr size_t stride() const noexcept { return _stride; }

    /**
     * @brief Checks whether the view contains no pixels.
     *
     * @return true if the width or height is zero.
     */
    [[nodiscard]] constexpr bool empty() const noexcept { return _width == 0 || _height == 0; }

    /**
     * @brief Returns the pixels of one row.
     *
     * @param y Row index.
     * @pre `y < height()`.
     * @return A span of `width()` pixels, left to right.
     */
    [[nodiscard]] constexpr std::span<P> row(size_t y) const noexcept {
        return {_data + y * _stride, _width};
    }

    /**
     * @brief Accesses the pixel at column x, row y.
     *
     * @param x Column index.
     * @param y Row index.
     * @pre `x < width()` and `y < height()`.
     * @return A reference to the pixel.
     */
    [[nodiscard]] constexpr P& operator[](size_t x, size_t y) const noexcept {
        return _data[y * _stride + x];
    }

    /**
     * @brief Writes the pixel at column x, row y, if it is inside the view.
     *
     * Unlike `operator[]`, any coordinates are accepted. A write outside
     * `[0, width()) x [0, height())` is ignored, so it never changes pixels
     * outside the view, even within a larger image. This makes a view of
     * non-const pixels an `idfxx::gfx::pixel_surface`, so idfxx_gfx can draw
     * on it, clipped to the view.
     *
     * @param x Column index.
     * @param y Row index.
     * @param pixel The pixel value to write.
     */
    constexpr void set_pixel(size_t x, size_t y, value_type pixel) const noexcept(
        std::is_nothrow_copy_assignable_v<value_type>
    )
        requires(!std::is_const_v<P>)
    {
        if (x < _width && y < _height) {
            _data[y * _stride + x] = pixel;
        }
    }

    /**
     * @brief Returns the value of the pixel at column x, row y.
     *
     * Unlike `operator[]`, any coordinates are accepted.
     *
     * @param x Column index.
     * @param y Row index.
     * @return The pixel's value, or a value-initialized pixel (black for
     *         @ref rgb888) if the coordinates are outside the view.
     */
    [[nodiscard]] constexpr value_type get_pixel(size_t x, size_t y) const noexcept(
        std::is_nothrow_default_constructible_v<value_type> &&
        std::is_nothrow_copy_constructible_v<value_type>
    ) {
        if (x >= _width || y >= _height) {
            return value_type{};
        }
        return _data[y * _stride + x];
    }

    /**
     * @brief Sets every pixel of the view to the given value.
     *
     * Writes one row at a time, so pixels of a larger image between the rows of
     * a strided view are left as they are.
     *
     * @param pixel The value to fill with.
     */
    constexpr void
    fill(value_type pixel) const noexcept(std::is_nothrow_copy_assignable_v<value_type>)
        requires(!std::is_const_v<P>)
    {
        for (size_t y = 0; y < _height; ++y) {
            std::ranges::fill(row(y), pixel);
        }
    }

    /**
     * @brief Sets every pixel of the view to a value-initialized pixel (equivalent to
     * `fill(value_type{})`).
     *
     * For @ref rgb888 every pixel becomes black (0, 0, 0).
     */
    constexpr void clear() const noexcept(
        std::is_nothrow_default_constructible_v<value_type> &&
        std::is_nothrow_copy_assignable_v<value_type>
    )
        requires(!std::is_const_v<P>)
    {
        fill(value_type{});
    }

    /**
     * @brief Returns a view of a rectangular region of this view.
     *
     * The returned view shares this view's pixels and stride, so writes
     * through it are visible here.
     *
     * @param x Left column of the region.
     * @param y Top row of the region.
     * @param w Width of the region in pixels.
     * @param h Height of the region in pixels.
     * @pre `x + w <= width()` and `y + h <= height()`.
     * @return A view of the region, with (0, 0) at (x, y) of this view.
     */
    [[nodiscard]] constexpr view subview(size_t x, size_t y, size_t w, size_t h) const noexcept {
        return view(_data + y * _stride + x, w, h, _stride);
    }

private:
    P* _data = nullptr;
    size_t _width = 0;
    size_t _height = 0;
    size_t _stride = 0;
};

/**
 * @headerfile <idfxx/image>
 * @brief An owning image of tightly packed pixels.
 *
 * Holds `width * height` pixels in row-major order with no row padding (the
 * stride equals the width). Copying a buffer copies its pixels and moving it
 * transfers them, as for `std::vector`. A moved-from buffer must not be used:
 * any operation other than destruction or assignment is undefined behavior.
 * A buffer converts implicitly to a @ref view of its pixels, so it can be
 * passed anywhere a view is accepted.
 *
 * Allocation failure is handled by the allocator: with the default
 * `std::allocator`, construction throws `std::bad_alloc` (or aborts when
 * exceptions are disabled).
 *
 * @tparam P The pixel type.
 * @tparam Allocator The allocator for the pixel storage, e.g.
 *                   `idfxx::spiram_allocator<P>` from `<idfxx/memory>` to
 *                   place a large image in PSRAM.
 *
 * @code
 * idfxx::image::buffer<> img(320, 240, {0, 0, 0});     // black 320x240
 * img[10, 20] = {255, 255, 255};
 *
 * // PSRAM-backed buffer on ESP-IDF.
 * using idfxx::image::rgb888;
 * idfxx::image::buffer<rgb888, idfxx::spiram_allocator<rgb888>> big(1024, 768);
 * @endcode
 */
template<typename P = rgb888, typename Allocator = std::allocator<P>>
class buffer {
public:
    /// @brief The pixel type.
    using pixel_type = P;
    /// @brief The pixel type (same as @ref pixel_type).
    using value_type = P;
    /// @brief The allocator type.
    using allocator_type = Allocator;

    /**
     * @brief Constructs an empty (0x0) buffer.
     */
    constexpr buffer() = default;

    /**
     * @brief Constructs a buffer of value-initialized pixels.
     *
     * For @ref rgb888 every pixel is black (0, 0, 0). A width or height of
     * zero produces an empty buffer. A size whose pixel count can't be
     * represented fails as an allocation failure does.
     *
     * @param width Width in pixels.
     * @param height Height in pixels.
     * @param alloc The allocator for the pixel storage.
     */
    [[nodiscard]] constexpr buffer(
        size_t width,
        size_t height,
        const Allocator& alloc = Allocator()
    )
        : _pixels(_pixel_count(width, height), alloc)
        , _width(width)
        , _height(height) {}

    /**
     * @brief Constructs a buffer with every pixel set to a given value.
     *
     * A size whose pixel count can't be represented fails as an allocation
     * failure does.
     *
     * @param width Width in pixels.
     * @param height Height in pixels.
     * @param fill The value of every pixel.
     * @param alloc The allocator for the pixel storage.
     */
    [[nodiscard]] constexpr buffer(
        size_t width,
        size_t height,
        const P& fill,
        const Allocator& alloc = Allocator()
    )
        : _pixels(_pixel_count(width, height), fill, alloc)
        , _width(width)
        , _height(height) {}

    /**
     * @brief Constructs a copy of another buffer's pixels.
     *
     * @param other The buffer to copy.
     */
    constexpr buffer(const buffer& other) = default;

    /**
     * @brief Constructs a buffer by taking another buffer's pixels.
     *
     * @param other The buffer to move from. A moved-from buffer must not be
     *              used: any operation other than destruction or assignment is
     *              undefined behavior.
     */
    constexpr buffer(buffer&& other) noexcept
        : _pixels(std::move(other._pixels))
        , _width(std::exchange(other._width, 0))
        , _height(std::exchange(other._height, 0)) {}

    /**
     * @brief Replaces this buffer's pixels with a copy of another's.
     *
     * @param other The buffer to copy.
     * @return A reference to this buffer.
     */
    constexpr buffer& operator=(const buffer& other) = default;

    /**
     * @brief Replaces this buffer's pixels with another buffer's.
     *
     * @param other The buffer to move from. A moved-from buffer must not be
     *              used: any operation other than destruction or assignment is
     *              undefined behavior.
     * @return A reference to this buffer.
     */
    constexpr buffer& operator=(buffer&& other) noexcept(
        std::allocator_traits<Allocator>::propagate_on_container_move_assignment::value ||
        std::allocator_traits<Allocator>::is_always_equal::value
    ) {
        if (this != &other) {
            _pixels = std::move(other._pixels);
            other._pixels.clear();
            _width = std::exchange(other._width, 0);
            _height = std::exchange(other._height, 0);
        }
        return *this;
    }

    /**
     * @brief Destroys the buffer and releases its pixels.
     */
    constexpr ~buffer() = default;

    /**
     * @brief Returns the width in pixels.
     *
     * @return The number of pixels in each row.
     */
    [[nodiscard]] constexpr size_t width() const noexcept { return _width; }

    /**
     * @brief Returns the height in pixels.
     *
     * @return The number of rows.
     */
    [[nodiscard]] constexpr size_t height() const noexcept { return _height; }

    /**
     * @brief Returns the row stride in pixels.
     *
     * @return Always equal to @ref width, as buffers are tightly packed.
     */
    [[nodiscard]] constexpr size_t stride() const noexcept { return _width; }

    /**
     * @brief Checks whether the buffer contains no pixels.
     *
     * @return true if the width or height is zero.
     */
    [[nodiscard]] constexpr bool empty() const noexcept { return _width == 0 || _height == 0; }

    /**
     * @brief Returns a pointer to the top-left pixel.
     *
     * @return A pointer to `width() * height()` contiguous pixels in row-major
     *         order. It may be nullptr for an empty buffer.
     */
    [[nodiscard]] constexpr P* data() noexcept { return _pixels.data(); }

    /**
     * @brief Returns a read-only pointer to the top-left pixel.
     *
     * @return A pointer to `width() * height()` contiguous pixels in row-major
     *         order. It may be nullptr for an empty buffer.
     */
    [[nodiscard]] constexpr const P* data() const noexcept { return _pixels.data(); }

    /**
     * @brief Returns the pixels of one row.
     *
     * @param y Row index.
     * @pre `y < height()`.
     * @return A span of `width()` pixels, left to right.
     */
    [[nodiscard]] constexpr std::span<P> row(size_t y) & noexcept {
        return {_pixels.data() + y * _width, _width};
    }

    /**
     * @brief Returns the read-only pixels of one row.
     *
     * @param y Row index.
     * @pre `y < height()`.
     * @return A span of `width()` pixels, left to right.
     */
    [[nodiscard]] constexpr std::span<const P> row(size_t y) const& noexcept {
        return {_pixels.data() + y * _width, _width};
    }

    /**
     * @brief Accesses the pixel at column x, row y.
     *
     * @param x Column index.
     * @param y Row index.
     * @pre `x < width()` and `y < height()`.
     * @return A reference to the pixel.
     */
    [[nodiscard]] constexpr P& operator[](size_t x, size_t y) noexcept {
        return _pixels[y * _width + x];
    }

    /**
     * @brief Accesses the pixel at column x, row y (read-only).
     *
     * @param x Column index.
     * @param y Row index.
     * @pre `x < width()` and `y < height()`.
     * @return A const reference to the pixel.
     */
    [[nodiscard]] constexpr const P& operator[](size_t x, size_t y) const noexcept {
        return _pixels[y * _width + x];
    }

    /**
     * @brief Writes the pixel at column x, row y, if it is inside the buffer.
     *
     * Unlike `operator[]`, any coordinates are accepted. A write outside
     * `[0, width()) x [0, height())` is ignored. This makes a buffer an
     * `idfxx::gfx::pixel_surface`, so idfxx_gfx can draw on it.
     *
     * @param x Column index.
     * @param y Row index.
     * @param pixel The pixel value to write.
     */
    constexpr void
    set_pixel(size_t x, size_t y, P pixel) noexcept(std::is_nothrow_copy_assignable_v<P>) {
        if (x < _width && y < _height) {
            _pixels[y * _width + x] = pixel;
        }
    }

    /**
     * @brief Returns the value of the pixel at column x, row y.
     *
     * Unlike `operator[]`, any coordinates are accepted.
     *
     * @param x Column index.
     * @param y Row index.
     * @return The pixel's value, or a value-initialized pixel (black for
     *         @ref rgb888) if the coordinates are outside the buffer.
     */
    [[nodiscard]] constexpr P get_pixel(size_t x, size_t y) const noexcept(
        std::is_nothrow_default_constructible_v<P> && std::is_nothrow_copy_constructible_v<P>
    ) {
        if (x >= _width || y >= _height) {
            return P{};
        }
        return _pixels[y * _width + x];
    }

    /**
     * @brief Sets every pixel to the given value.
     *
     * @param pixel The value to fill with.
     */
    constexpr void fill(P pixel) noexcept(std::is_nothrow_copy_assignable_v<P>) {
        std::ranges::fill(_pixels, pixel);
    }

    /**
     * @brief Sets every pixel to a value-initialized pixel (equivalent to `fill(P{})`).
     *
     * For @ref rgb888 every pixel becomes black (0, 0, 0).
     */
    constexpr void clear() noexcept(
        std::is_nothrow_default_constructible_v<P> && std::is_nothrow_copy_assignable_v<P>
    ) {
        fill(P{});
    }

    /**
     * @brief Returns a view of a rectangular region of the buffer.
     *
     * @param x Left column of the region.
     * @param y Top row of the region.
     * @param w Width of the region in pixels.
     * @param h Height of the region in pixels.
     * @pre `x + w <= width()` and `y + h <= height()`.
     * @return A view of the region with stride `width()`.
     */
    [[nodiscard]] constexpr view<P> subview(size_t x, size_t y, size_t w, size_t h) & noexcept {
        return view<P>(*this).subview(x, y, w, h);
    }

    /**
     * @brief Returns a read-only view of a rectangular region of the buffer.
     *
     * @param x Left column of the region.
     * @param y Top row of the region.
     * @param w Width of the region in pixels.
     * @param h Height of the region in pixels.
     * @pre `x + w <= width()` and `y + h <= height()`.
     * @return A read-only view of the region with stride `width()`.
     */
    [[nodiscard]] constexpr view<const P>
    subview(size_t x, size_t y, size_t w, size_t h) const& noexcept {
        return view<const P>(*this).subview(x, y, w, h);
    }

    /**
     * @brief Returns a copy of the allocator.
     *
     * @return The allocator used for the pixel storage.
     */
    [[nodiscard]] constexpr allocator_type get_allocator() const noexcept {
        return _pixels.get_allocator();
    }

    /**
     * @brief Returns a view of all pixels.
     *
     * @return A mutable view of the whole buffer.
     */
    constexpr operator view<P>() & noexcept { return view<P>(_pixels.data(), _width, _height); }

    /**
     * @brief Returns a read-only view of all pixels.
     *
     * @return A read-only view of the whole buffer.
     */
    constexpr operator view<const P>() const noexcept {
        return view<const P>(_pixels.data(), _width, _height);
    }

private:
    static constexpr size_t _pixel_count(size_t width, size_t height) {
        size_t count;
        if (__builtin_mul_overflow(width, height, &count)) {
            raise_no_mem();
        }
        return count;
    }

    std::vector<P, Allocator> _pixels;
    size_t _width = 0;
    size_t _height = 0;
};

/**
 * @headerfile <idfxx/image>
 * @brief The eight image orientations defined by the EXIF Orientation tag.
 *
 * The enumerator values are those of EXIF tag 0x0112, so a parsed tag value in
 * the range 1-8 can be cast directly to this type. Each value names the
 * transform that makes the stored image display upright. Apply it with
 * @ref orient or @ref oriented. Rotations are clockwise.
 *
 * Orientations @ref orientation::transpose, @ref orientation::rotate_90,
 * @ref orientation::transverse, and @ref orientation::rotate_270 exchange width and height (see
 * @ref swaps_axes).
 *
 * The result of applying each orientation to an image of the letter F, numbered
 * by EXIF value:
 *
 * @verbatim
   1 identity         2 flip_horizontal  3 rotate_180       4 flip_vertical
   #####              #####              ....#              #....
   #....              ....#              ....#              #....
   #....              ....#              ....#              #....
   ###..              ..###              ..###              ###..
   #....              ....#              ....#              #....
   #....              ....#              ....#              #....
   #....              ....#              #####              #####

   5 transpose        6 rotate_90        7 transverse       8 rotate_270
   #######            #######            ......#            #......
   #..#...            ...#..#            ......#            #......
   #..#...            ...#..#            ...#..#            #..#...
   #......            ......#            ...#..#            #..#...
   #......            ......#            #######            #######
   @endverbatim
 */
enum class orientation : uint8_t {
    /// @brief EXIF 1: stored upright. Displayed as is.
    identity = 1,
    /// @brief EXIF 2: stored mirrored left-to-right. Flip horizontally to display.
    flip_horizontal = 2,
    /// @brief EXIF 3: stored upside down. Rotate 180 degrees to display.
    rotate_180 = 3,
    /// @brief EXIF 4: stored mirrored top-to-bottom. Flip vertically to display.
    flip_vertical = 4,
    /// @brief EXIF 5: stored mirrored across the main diagonal. Transpose (swap rows and columns)
    /// to display.
    transpose = 5,
    /// @brief EXIF 6: stored rotated 90 degrees counter-clockwise. Rotate 90 degrees clockwise to
    /// display.
    rotate_90 = 6,
    /// @brief EXIF 7: stored mirrored across the anti-diagonal. Transverse (flip across the
    /// anti-diagonal) to display.
    transverse = 7,
    /// @brief EXIF 8: stored rotated 90 degrees clockwise. Rotate 270 degrees clockwise to display.
    rotate_270 = 8,
};

/** @cond INTERNAL */
namespace detail {

// Each orientation is a signed axis permutation: optionally swap the axes,
// then optionally negate each displayed axis (about the image center). Bit 0
// negates the displayed x axis, bit 1 the displayed y axis, bit 2 swaps axes.
constexpr uint8_t orientation_bits(orientation o) noexcept {
    switch (o) {
    case orientation::identity:
        return 0b000;
    case orientation::flip_horizontal:
        return 0b001;
    case orientation::rotate_180:
        return 0b011;
    case orientation::flip_vertical:
        return 0b010;
    case orientation::transpose:
        return 0b100;
    case orientation::rotate_90:
        return 0b101;
    case orientation::transverse:
        return 0b111;
    case orientation::rotate_270:
        return 0b110;
    }
    return 0b000;
}

constexpr orientation orientation_from_bits(uint8_t bits) noexcept {
    constexpr orientation table[8] = {
        orientation::identity,
        orientation::flip_horizontal,
        orientation::flip_vertical,
        orientation::rotate_180,
        orientation::transpose,
        orientation::rotate_90,
        orientation::rotate_270,
        orientation::transverse,
    };
    return table[bits & 0b111];
}

// Exchanges the two negation bits.
constexpr uint8_t swap_negations(uint8_t bits) noexcept {
    return static_cast<uint8_t>((bits & 0b100) | ((bits & 0b001) << 1) | ((bits & 0b010) >> 1));
}

} // namespace detail
/** @endcond */

/**
 * @headerfile <idfxx/image>
 * @brief Checks whether an orientation exchanges width and height.
 *
 * @param o The orientation.
 * @return true for @ref orientation::transpose, @ref orientation::rotate_90,
 *         @ref orientation::transverse, and @ref orientation::rotate_270.
 */
[[nodiscard]] constexpr bool swaps_axes(orientation o) noexcept {
    return (detail::orientation_bits(o) & 0b100) != 0;
}

/**
 * @headerfile <idfxx/image>
 * @brief Returns the orientation that undoes another.
 *
 * Applying `o` and then `inverse(o)` restores the original image.
 *
 * @param o The orientation to invert.
 * @return @ref orientation::rotate_270 for @ref orientation::rotate_90 and
 *         vice versa. Every other orientation is its own inverse.
 */
[[nodiscard]] constexpr orientation inverse(orientation o) noexcept {
    const uint8_t bits = detail::orientation_bits(o);
    return detail::orientation_from_bits((bits & 0b100) != 0 ? detail::swap_negations(bits) : bits);
}

/**
 * @headerfile <idfxx/image>
 * @brief Combines two orientations into one.
 *
 * Useful for fusing transforms, e.g. an image's EXIF orientation with the
 * rotation of the panel that shows it, so that the image is transformed once.
 *
 * @param first The orientation applied first.
 * @param second The orientation applied to the result of `first`.
 * @return The single orientation equivalent to applying `first` and then
 *         `second`.
 *
 * @code
 * using idfxx::image::orientation;
 * static_assert(
 *     compose(orientation::rotate_90, orientation::rotate_90) == orientation::rotate_180
 * );
 * static_assert(
 *     compose(orientation::flip_horizontal, orientation::rotate_90) == orientation::transverse
 * );
 * @endcode
 */
[[nodiscard]] constexpr orientation compose(orientation first, orientation second) noexcept {
    const uint8_t a = detail::orientation_bits(first);
    const uint8_t b = detail::orientation_bits(second);
    // second is (negate N2) after (swap S2); moving swap S2 past first's
    // negations N1 exchanges N1's axes, giving N2 * S2(N1) * S2 * S1.
    const uint8_t n1 = (b & 0b100) != 0 ? detail::swap_negations(a) : a;
    return detail::orientation_from_bits(
        static_cast<uint8_t>(((a ^ b) & 0b100) | ((n1 ^ b) & 0b011))
    );
}

/**
 * @headerfile <idfxx/image>
 * @brief Returns a string representation of an orientation.
 *
 * @param o The orientation to convert.
 * @return The enumerator's name, such as "rotate_90", or "unknown(N)" for a value
 *         that isn't an orientation.
 */
[[nodiscard]] inline std::string to_string(orientation o) {
    switch (o) {
    case orientation::identity:
        return "identity";
    case orientation::flip_horizontal:
        return "flip_horizontal";
    case orientation::rotate_180:
        return "rotate_180";
    case orientation::flip_vertical:
        return "flip_vertical";
    case orientation::transpose:
        return "transpose";
    case orientation::rotate_90:
        return "rotate_90";
    case orientation::transverse:
        return "transverse";
    case orientation::rotate_270:
        return "rotate_270";
    }
    return "unknown(" + std::to_string(std::to_underlying(o)) + ")";
}

/**
 * @headerfile <idfxx/image>
 * @brief A pixel coordinate.
 */
struct point {
    size_t x = 0; ///< Column, counted from the left edge.
    size_t y = 0; ///< Row, counted from the top edge.

    /**
     * @brief Compares two points.
     *
     * @param other The point to compare with.
     * @return true if both coordinates are equal.
     */
    [[nodiscard]] constexpr bool operator==(const point& other) const noexcept = default;
};

/**
 * @headerfile <idfxx/image>
 * @brief A rectangle of pixels.
 *
 * The origin is signed, so a rectangle can overhang the left or top edge of the
 * area that it is placed on.
 */
struct rect {
    int x = 0;         ///< Column of the left edge.
    int y = 0;         ///< Row of the top edge.
    size_t width = 0;  ///< Width in pixels.
    size_t height = 0; ///< Height in pixels.

    /**
     * @brief Returns the column just after the right edge.
     *
     * The result must fit in an `int`.
     *
     * @return `x + width`.
     */
    [[nodiscard]] constexpr int right() const noexcept {
        return static_cast<int>(x + static_cast<int64_t>(width));
    }

    /**
     * @brief Returns the row just after the bottom edge.
     *
     * The result must fit in an `int`.
     *
     * @return `y + height`.
     */
    [[nodiscard]] constexpr int bottom() const noexcept {
        return static_cast<int>(y + static_cast<int64_t>(height));
    }

    /**
     * @brief Compares two rectangles.
     *
     * @param other The rectangle to compare with.
     * @return true if the origin and the size are both equal.
     */
    [[nodiscard]] constexpr bool operator==(const rect& other) const noexcept = default;
};

/**
 * @headerfile <idfxx/image>
 * @brief A width and a height in pixels.
 */
struct size {
    size_t width = 0;  ///< Width in pixels.
    size_t height = 0; ///< Height in pixels.

    /**
     * @brief Compares two sizes.
     *
     * @param other The size to compare with.
     * @return true if the width and the height are both equal.
     */
    [[nodiscard]] constexpr bool operator==(const size& other) const noexcept = default;
};

/**
 * @headerfile <idfxx/image>
 * @brief Returns the size of an image after an orientation is applied.
 *
 * @param o The orientation.
 * @param width Width of the image in pixels.
 * @param height Height of the image in pixels.
 * @return The image's width and height, exchanged when @ref swaps_axes is true
 *         for `o`.
 *
 * @code
 * using idfxx::image::orientation;
 * constexpr auto rotated = idfxx::image::oriented_size(orientation::rotate_90, 640, 480);
 * static_assert(rotated == idfxx::image::size{480, 640});
 * @endcode
 */
[[nodiscard]] constexpr size oriented_size(orientation o, size_t width, size_t height) noexcept {
    return swaps_axes(o) ? size{height, width} : size{width, height};
}

/**
 * @headerfile <idfxx/image>
 * @brief A resampling filter.
 *
 * Listed from fastest to sharpest. When an image shrinks, every filter widens
 * with the reduction, so it averages all the source pixels that an output
 * pixel covers.
 */
enum class filter : uint8_t {
    /// @brief Averages the covered pixels. It is the fastest, and blocky when enlarging.
    box,
    /// @brief Linear interpolation.
    bilinear,
    /// @brief Cubic interpolation (Keys, a = -0.5).
    bicubic,
    /// @brief Lanczos with three lobes. It is the sharpest, and the slowest.
    lanczos3,
};

/**
 * @headerfile <idfxx/image>
 * @brief A destination that receives decoded pixels as blocks.
 *
 * A producer, such as an image decoder, delivers an image to a sink in
 * rectangular blocks. Each call passes the block's top-left position in the
 * full image and a read-only view of the block's pixels, which is valid only
 * for the duration of the call. Blocks arrive in the producer's order (e.g.
 * top to bottom).
 *
 * The sink returns success to receive the next block, or an error to stop the
 * producer. The producer then returns that same error to its caller.
 *
 * A type models `sink<S, P>` when an lvalue `S&` is invocable with
 * `(point, view<const P>)` and returns `idfxx::result<void>`. Lambdas,
 * function objects and function pointers all qualify.
 *
 * @tparam S The sink type.
 * @tparam P The pixel type that the producer delivers.
 *
 * @code
 * idfxx::image::buffer<> screen(320, 240);
 * auto to_screen = [&](
 *     idfxx::image::point at, idfxx::image::view<const idfxx::image::rgb888> block
 * ) -> idfxx::result<void> {
 *     if (at.x + block.width() > screen.width() || at.y + block.height() > screen.height()) {
 *         return idfxx::error(idfxx::errc::invalid_size); // stops the producer
 *     }
 *     for (size_t y = 0; y < block.height(); ++y) {
 *         std::ranges::copy(block.row(y), screen.row(at.y + y).begin() + at.x);
 *     }
 *     return {};
 * };
 * static_assert(idfxx::image::sink<decltype(to_screen)>);
 * @endcode
 */
template<typename S, typename P = rgb888>
concept sink = std::invocable<S&, point, view<const P>> &&
    std::same_as<std::invoke_result_t<S&, point, view<const P>>, result<void>>;

/**
 * @headerfile <idfxx/image>
 * @brief Maps a pixel of an oriented image back to the source pixel that it shows.
 *
 * For a source image of `src_width` x `src_height` pixels displayed with
 * orientation `o` applied, returns the source coordinate whose pixel appears
 * at `p` in the displayed image. The displayed image is `src_width` x
 * `src_height`, or `src_height` x `src_width` when @ref swaps_axes is true for `o`.
 *
 * @param o The orientation applied to the source image.
 * @param p A pixel of the displayed image.
 * @param src_width Width of the source image in pixels.
 * @param src_height Height of the source image in pixels.
 * @pre `p` is within the displayed image's bounds.
 * @return The corresponding source pixel coordinate.
 *
 * @code
 * using idfxx::image::orientation;
 * // Rotating 90 degrees clockwise moves the source's bottom-left pixel to the
 * // displayed top-left.
 * auto s = idfxx::image::source_point(orientation::rotate_90, {0, 0}, 640, 480);
 * // s == {0, 479}
 * @endcode
 */
[[nodiscard]] constexpr point
source_point(orientation o, point p, size_t src_width, size_t src_height) noexcept {
    switch (o) {
    case orientation::identity:
        break;
    case orientation::flip_horizontal:
        return {src_width - 1 - p.x, p.y};
    case orientation::rotate_180:
        return {src_width - 1 - p.x, src_height - 1 - p.y};
    case orientation::flip_vertical:
        return {p.x, src_height - 1 - p.y};
    case orientation::transpose:
        return {p.y, p.x};
    case orientation::rotate_90:
        return {p.y, src_height - 1 - p.x};
    case orientation::transverse:
        return {src_width - 1 - p.y, src_height - 1 - p.x};
    case orientation::rotate_270:
        return {src_width - 1 - p.y, p.x};
    }
    return p;
}

/** @cond INTERNAL */
namespace detail {

template<typename P>
constexpr view<P> as_view(view<P> v) noexcept {
    return v;
}

template<typename P, typename A>
constexpr view<P> as_view(buffer<P, A>& b) noexcept {
    return b;
}

template<typename P, typename A>
constexpr view<const P> as_view(const buffer<P, A>& b) noexcept {
    return b;
}

// The view type through which an argument of type T (with value category) is accessed.
template<typename T>
using view_type_t = decltype(detail::as_view(std::declval<T>()));

// T is a buffer or view (of any constness).
template<typename T>
concept image_like = requires { typename view_type_t<T>; };

// T is a buffer or view whose pixels can be written.
template<typename T>
concept writable_image = image_like<T> && !std::is_const_v<typename view_type_t<T>::pixel_type>;

template<typename T>
using image_value_t = typename view_type_t<T>::value_type;

// The allocator that a derived image uses by default: a buffer's own, else std::allocator.
template<typename P>
constexpr std::allocator<std::remove_const_t<P>> default_allocator(const view<P>&) noexcept {
    return {};
}

template<typename P, typename A>
constexpr A default_allocator(const buffer<P, A>& b) noexcept {
    return b.get_allocator();
}

template<typename T>
using default_allocator_t = decltype(detail::default_allocator(std::declval<T>()));

} // namespace detail
/** @endcond */

/**
 * @headerfile <idfxx/image>
 * @brief Copies an image into another with an orientation applied.
 *
 * Writes every pixel of `dst` from the pixel of `src` that appears there when
 * `o` is applied (see @ref source_point). Both arguments may be any
 * @ref buffer or @ref view, const or not, and are passed directly:
 *
 * @code
 * idfxx::image::buffer<> photo(640, 480);
 * idfxx::image::buffer<> upright(480, 640);
 * idfxx::image::orient(photo, upright, idfxx::image::orientation::rotate_90);
 *
 * // Or into a region of a larger image.
 * idfxx::image::buffer<> screen(800, 800);
 * idfxx::image::orient(
 *     photo, screen.subview(160, 80, 480, 640), idfxx::image::orientation::rotate_90
 * );
 * @endcode
 *
 * @tparam Src A @ref buffer or @ref view type.
 * @tparam Dst A non-const @ref buffer, or a @ref view of non-const pixels,
 *             with the same pixel type as `Src`.
 * @param src The source image.
 * @param dst The destination image.
 * @param o The orientation to apply.
 * @pre `dst`'s dimensions are those of `src`, exchanged when @ref swaps_axes is
 *      true for `o`. `dst` does not overlap `src`.
 */
template<typename Src, typename Dst>
    requires detail::image_like<const Src&> && detail::writable_image<Dst&&> &&
    std::same_as<detail::image_value_t<const Src&>, detail::image_value_t<Dst&&>>
constexpr void orient(const Src& src, Dst&& dst, orientation o) noexcept(
    std::is_nothrow_copy_assignable_v<detail::image_value_t<Dst&&>>
) {
    const view<const detail::image_value_t<const Src&>> s = detail::as_view(src);
    const auto d = detail::as_view(std::forward<Dst>(dst));
    for (size_t y = 0; y < d.height(); ++y) {
        for (size_t x = 0; x < d.width(); ++x) {
            const point sp = source_point(o, {x, y}, s.width(), s.height());
            d[x, y] = s[sp.x, sp.y];
        }
    }
}

/**
 * @headerfile <idfxx/image>
 * @brief Returns a new image with an orientation applied, using a given allocator.
 *
 * The result is `src`'s width and height, exchanged when @ref swaps_axes is true for `o`.
 * `src` may be any @ref buffer or @ref view, const or not.
 *
 * @code
 * auto o = static_cast<idfxx::image::orientation>(exif_orientation_tag);
 * auto upright = idfxx::image::oriented(photo, o, idfxx::spiram_allocator<idfxx::image::rgb888>());
 * @endcode
 *
 * @tparam Src A @ref buffer or @ref view type.
 * @tparam Allocator The allocator type for the result's pixel storage. Its
 *                   value type must be the pixel type of `Src`.
 * @param src The source image.
 * @param o The orientation to apply.
 * @param alloc The allocator for the result's pixel storage.
 * @return A buffer holding the oriented image, allocated with `alloc`.
 */
template<typename Src, typename Allocator>
    requires detail::image_like<const Src&> &&
    std::same_as<typename std::allocator_traits<Allocator>::value_type,
                 detail::image_value_t<const Src&>>
[[nodiscard]] constexpr buffer<detail::image_value_t<const Src&>, Allocator>
oriented(const Src& src, orientation o, const Allocator& alloc) {
    const view<const detail::image_value_t<const Src&>> s = detail::as_view(src);
    const bool swap = swaps_axes(o);
    buffer<detail::image_value_t<const Src&>, Allocator> result(
        swap ? s.height() : s.width(), swap ? s.width() : s.height(), alloc
    );
    orient(s, result, o);
    return result;
}

/**
 * @headerfile <idfxx/image>
 * @brief Returns a new image with an orientation applied.
 *
 * The result is `src`'s width and height, exchanged when @ref swaps_axes is true for `o`.
 * `src` may be any @ref buffer or @ref view, const or not.
 *
 * When `src` is a @ref buffer, the result uses the same allocator type and a
 * copy of `src`'s allocator, so e.g. an image in PSRAM is oriented into PSRAM.
 * When `src` is a @ref view, the result uses `std::allocator`. Pass an
 * allocator explicitly to choose otherwise.
 *
 * @code
 * auto o = static_cast<idfxx::image::orientation>(exif_orientation_tag);
 * idfxx::image::buffer<> upright = idfxx::image::oriented(photo, o);
 * @endcode
 *
 * @tparam Src A @ref buffer or @ref view type.
 * @param src The source image.
 * @param o The orientation to apply.
 * @return A buffer holding the oriented image.
 */
template<typename Src>
    requires detail::image_like<const Src&>
[[nodiscard]] constexpr buffer<
    detail::image_value_t<const Src&>,
    detail::default_allocator_t<const Src&>>
oriented(const Src& src, orientation o) {
    return oriented(src, o, detail::default_allocator(src));
}

/**
 * @headerfile <idfxx/image>
 * @brief How a picture is sized to its target rectangle.
 */
enum class layout : uint8_t {
    /// @brief Scales to fill the target, keeping the aspect ratio, and crops the excess equally
    /// from both sides.
    cover,
    /// @brief Scales to fit inside the target, keeping the aspect ratio, and centers it on the
    /// background.
    fit,
    /// @brief Scales each axis to the target exactly, changing the aspect ratio if they differ.
    stretch,
};

/**
 * @headerfile <idfxx/image>
 * @brief Where and how a picture appears on the screen.
 *
 * By default, the picture fills the whole screen and the excess is cropped. The
 * picture is upright according to the source's own orientation.
 */
struct placement {
    /**
     * @brief The rectangle that the picture is placed in, in screen coordinates.
     *
     * It may overhang the screen. Only its visible part is output, and that
     * part is exactly what the whole rectangle would show there. `std::nullopt`
     * is the whole screen.
     */
    std::optional<rect> target = std::nullopt;
    /// @brief How the picture is sized to the target.
    image::layout layout = image::layout::cover;
    /// @brief An orientation applied after the source's own orientation.
    image::orientation orientation = image::orientation::identity;
    /**
     * @brief The part of the image to show, with both orientations applied.
     *
     * The layout then applies to this rectangle in place of the whole image.
     * Its coordinates are those of the full-size image, also when decoding at a
     * reduced scale. `std::nullopt` is the whole image.
     */
    std::optional<rect> crop = std::nullopt;
    /// @brief The color of the target left uncovered by @ref layout::fit, and of the gap
    /// from @ref fill_to_alignment.
    image::rgb888 background{255, 255, 255};
    /// @brief The resampling filter.
    image::filter filter = image::filter::lanczos3;
    /**
     * @brief Extends the output to meet @ref render_config::x_alignment.
     *
     * When the visible part of the target is not aligned and this is false,
     * the placement is an error. When it is true, the output is rounded outward
     * to the alignment and clamped to the screen. The picture stays exactly
     * where it was placed, and the gap shows @ref background.
     */
    bool fill_to_alignment = false;
};

/**
 * @headerfile <idfxx/image>
 * @brief The screen that a picture is rendered for, and the limits of doing so.
 */
struct render_config {
    required<size_t> screen_width;  ///< Screen width in pixels.
    required<size_t> screen_height; ///< Screen height in pixels.
    /**
     * @brief The column alignment that the destination requires.
     *
     * The left edge of the output must be a multiple of this, and so must its
     * right edge unless it reaches the right edge of the screen. It is for a
     * destination that writes whole bytes of several pixels each.
     */
    size_t x_alignment = 1;
    /**
     * @brief Maximum working memory for rendering, in bytes.
     *
     * Bounds everything that the renderer allocates: the resampling state, its
     * row buffers, and the frame for orientations that need one. The resampling
     * state and the row buffers grow with the output width and the filter's
     * reach. The bound is checked before anything is allocated, and allocator
     * overhead is not counted.
     * `std::nullopt` sets no limit.
     */
    std::optional<size_t> memory_limit = std::nullopt;
    /**
     * @brief The memory that the frame is allocated from.
     *
     * For orientations other than @ref orientation::identity and
     * @ref orientation::flip_horizontal, the renderer holds one frame of the
     * output's size, at 3 bytes a pixel. That is over 1 MB for an 800x480
     * screen. Use e.g.
     * `idfxx::memory::capabilities::spiram` to place it in PSRAM. The rest of
     * the working memory grows only with the output width, and comes from the
     * default heap.
     */
    flags<memory::capabilities> frame_mem = memory::capabilities::default_heap;
};

class renderer;

/** @cond INTERNAL */
namespace detail {

// A sink for checking what a decoder accepts.
struct any_sink {
    result<void> operator()(point, view<const rgb888>);
};

// What render() needs to know before it decodes anything.
struct decode_plan {
    bool visible;    // false: the target is fully off-screen
    size cover_size; // the smallest stored-orientation decode that covers the output
};

[[nodiscard]] result<decode_plan> plan_decode(
    size_t width,
    size_t height,
    orientation source,
    const placement& where,
    const render_config& config
);

// Makes a renderer for an image of full_width x full_height decoded at
// decoded_width x decoded_height. The crop stays in full-size coordinates.
[[nodiscard]] result<renderer> make_decoded_renderer(
    size_t decoded_width,
    size_t decoded_height,
    size_t full_width,
    size_t full_height,
    orientation source,
    const placement& where,
    const render_config& config
);

// Makes a renderer that delivers nothing, for a target fully off-screen.
[[nodiscard]] result<renderer> make_offscreen_renderer(size_t width, size_t height);

} // namespace detail
/** @endcond */

/**
 * @headerfile <idfxx/image>
 * @brief An image decoder that a renderer can read from.
 *
 * A decoder reports the properties of an image, then delivers its pixels to a
 * sink. A type models `decoder<D>` when an lvalue `D&` provides:
 *
 * - `info()`, whose result has `width` and `height` convertible to `size_t`
 *   and an `orientation` convertible to @ref idfxx::image::orientation. These
 *   are the image's size and orientation as stored.
 * - `try_decode(sink)`, which takes an @ref idfxx::image::sink of
 *   @ref idfxx::image::rgb888 and returns `idfxx::result<void>`. It delivers the
 *   image to the sink in the stored orientation, as blocks of full-width rows
 *   from the top row down. Each block is at column zero and starts at the row
 *   after the previous block. If the sink fails, `try_decode` returns the
 *   sink's error unchanged.
 *
 * A decoder is decoded once. @ref idfxx::image::render and
 * @ref idfxx::image::renderer take one that has not been decoded yet.
 *
 * @tparam D The decoder type.
 *
 * @see scaling_decoder, a decoder that can also decode at a reduced scale.
 */
template<typename D>
concept decoder = requires(D& d, detail::any_sink& s) {
    { d.info().width } -> std::convertible_to<size_t>;
    { d.info().height } -> std::convertible_to<size_t>;
    { d.info().orientation } -> std::convertible_to<orientation>;
    { d.try_decode(s) } -> std::same_as<result<void>>;
};

/**
 * @headerfile <idfxx/image>
 * @brief A @ref idfxx::image::decoder that can decode at a reduced scale.
 *
 * Decoding smaller than the full image saves time and memory. A type models
 * `scaling_decoder<D>` when it is a @ref idfxx::image::decoder and an lvalue `D&` also
 * provides:
 *
 * - `scale_to_cover(width, height)`, which selects the smallest scale at which
 *   the decoded image still covers `width` x `height` pixels, in the image's
 *   stored orientation.
 * - `output_width()` and `output_height()`, convertible to `size_t`: the size
 *   that the decode produces at the selected scale. This is the image's size
 *   until `scale_to_cover` reduces it.
 *
 * A renderer uses these to decode no larger than its output needs. A decoder
 * that does not model this concept is decoded at full size, so the author of a
 * scaling decoder should assert it:
 *
 * @code
 * static_assert(idfxx::image::scaling_decoder<my_decoder>);
 * @endcode
 *
 * @tparam D The decoder type.
 */
template<typename D>
concept scaling_decoder = decoder<D> && requires(D& d, size_t w, size_t h) {
    d.scale_to_cover(w, h);
    { d.output_width() } -> std::convertible_to<size_t>;
    { d.output_height() } -> std::convertible_to<size_t>;
};

/**
 * @headerfile <idfxx/image>
 * @brief Turns the rows of an image into the rows of a picture placed on a screen.
 *
 * Source rows are pushed from top to bottom, in the image's stored orientation,
 * in blocks of any height. Output goes to an @ref idfxx::image::sink of
 * @ref idfxx::image::rgb888 pixels, in rows of the full width of @ref output,
 * strictly from top to bottom, at their position on the screen.
 *
 * The layout works in the displayed orientation: the source's orientation
 * composed with @ref placement::orientation. When the result is
 * @ref orientation::identity or @ref orientation::flip_horizontal, rows are
 * delivered as the source rows that complete them arrive, with no frame in
 * memory. For any other orientation, the renderer holds one frame of
 * @ref output's size, allocated from @ref render_config::frame_mem, and
 * delivers its rows after the last source row. The image itself is never held,
 * at any size.
 *
 * Every output pixel is computed by the same fixed-point arithmetic on every
 * target. A clipped pixel is identical to the same pixel of the unclipped
 * picture.
 *
 * This type is non-copyable and move-only. A moved-from object must not be
 * used: any operation other than destruction or assignment is undefined
 * behavior.
 *
 * Running out of memory follows the idfxx policy: `std::bad_alloc` is thrown
 * when exceptions are enabled. Otherwise, the program aborts. Set
 * @ref render_config::memory_limit to have a placement that would need too much
 * memory fail with `idfxx::image::errc::too_large` instead.
 *
 * @code
 * // A 400x300 photo, shown in the right half of a 320x240 screen and turned a
 * // quarter turn. draw_rows() stands for your own display code.
 * idfxx::image::renderer r(
 *     400,
 *     300,
 *     idfxx::image::orientation::identity,
 *     {
 *         .target = idfxx::image::rect{.x = 160, .y = 0, .width = 160, .height = 240},
 *         .orientation = idfxx::image::orientation::rotate_90,
 *     },
 *     {.screen_width = 320, .screen_height = 240}
 * );
 * for (size_t y = 0; y < 300; ++y) {
 *     r.push({0, y}, next_source_row(), draw_rows);
 * }
 * @endcode
 */
class renderer {
public:
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a renderer for an image.
     *
     * @param width Width of the image as pushed, in pixels.
     * @param height Height of the image as pushed, in pixels.
     * @param source The image's own orientation.
     * @param where Where and how to place the picture.
     * @param config The screen, and the limits of rendering on it.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if the image, the
     *         screen or the target is empty, `x_alignment` is zero, the crop is
     *         empty or outside the displayed image, or the visible part of the
     *         target is not aligned and @ref placement::fill_to_alignment is
     *         false; idfxx::errc::invalid_size if the image is over 65535
     *         pixels a side or 100 megapixels, or needs more working memory than
     *         a `size_t` can count; idfxx::image::errc::too_large if
     *         it needs more working memory than
     *         @ref render_config::memory_limit.
     */
    [[nodiscard]] explicit renderer(
        size_t width,
        size_t height,
        orientation source,
        const placement& where,
        const render_config& config
    )
        : renderer(unwrap(make(width, height, source, where, config))) {}

    /**
     * @brief Creates a renderer for the image of a decoder, ready for its rows.
     *
     * Reads the image's size and orientation from @p decoder. If the decoder can
     * scale, this selects the decode scale, no larger than needed to cover the
     * output. @ref output and @ref empty then say what will be delivered, before
     * anything is decoded. See @ref make, which returns the error instead.
     *
     * @code
     * idfxx::memory_source src{jpeg_bytes};
     * idfxx::jpeg::decoder dec(src);
     *
     * idfxx::image::renderer r(dec, {}, {.screen_width = 320, .screen_height = 240});
     * if (r.empty()) {
     *     return;
     * }
     * prepare_destination(r.output()); // stands for your own display code
     * dec.decode(
     *     [&](idfxx::image::point at, idfxx::image::view<const idfxx::image::rgb888> rows)
     *         -> idfxx::result<void> {
     *         r.push(at, rows, write_rows);
     *         return {};
     *     }
     * );
     * @endcode
     *
     * @tparam Decoder The decoder type. See @ref idfxx::image::decoder.
     * @param decoder The decoder, which must not have been decoded yet. It isn't
     *                decoded here, but its scale may change.
     * @param where Where and how to place the picture.
     * @param config The screen, and the limits of rendering on it.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if the image, the
     *         screen or the target is empty, `x_alignment` is zero, the crop is
     *         empty or outside the displayed image, or the visible part of the
     *         target is not aligned and @ref placement::fill_to_alignment is
     *         false; idfxx::errc::invalid_size if the image as it will be decoded
     *         is over 65535 pixels a side or 100 megapixels, or needs more working
     *         memory than a `size_t` can count; idfxx::image::errc::too_large if
     *         it needs more working memory than @ref render_config::memory_limit.
     */
    template<decoder Decoder>
    [[nodiscard]] explicit renderer(
        Decoder& decoder,
        const placement& where,
        const render_config& config
    );
#endif

    /**
     * @brief Creates a renderer for an image.
     *
     * @param width Width of the image as pushed, in pixels.
     * @param height Height of the image as pushed, in pixels.
     * @param source The image's own orientation.
     * @param where Where and how to place the picture.
     * @param config The screen, and the limits of rendering on it.
     *
     * @return The renderer, or an error.
     * @retval idfxx::errc::invalid_arg The image, the screen or the target is
     *         empty, `x_alignment` is zero, the crop is empty or outside the
     *         displayed image, or the visible part of the target is not aligned
     *         and @ref placement::fill_to_alignment is false.
     * @retval idfxx::errc::invalid_size The image is over 65535 pixels a side or
     *         100 megapixels, or needs more working memory than a `size_t` can count.
     * @retval idfxx::image::errc::too_large The image needs more working memory
     *         than @ref render_config::memory_limit.
     */
    [[nodiscard]] static result<renderer> make(
        size_t width,
        size_t height,
        orientation source,
        const placement& where,
        const render_config& config
    );

    /**
     * @brief Creates a renderer for the image of a decoder, ready for its rows.
     *
     * Reads the image's size and orientation from @p decoder. If the decoder can
     * scale (see @ref idfxx::image::scaling_decoder), this selects the decode
     * scale, no larger than needed to cover the output. This saves time and
     * memory. Use it instead of @ref try_render when the destination has to know
     * the size of the picture before its first row. @ref output says what will be
     * delivered. @ref empty is true when the target is fully off-screen, and then
     * there is no need to decode. The caller then decodes through the renderer's
     * @ref try_push.
     *
     * @tparam Decoder The decoder type. See @ref idfxx::image::decoder.
     * @param decoder The decoder, which must not have been decoded yet. It isn't
     *                decoded here, but its scale may change.
     * @param where Where and how to place the picture.
     * @param config The screen, and the limits of rendering on it.
     *
     * @return The renderer, or an error. A target fully off-screen gives an empty
     *         renderer, not an error.
     * @retval idfxx::errc::invalid_arg The image, the screen or the target is
     *         empty, `x_alignment` is zero, the crop is empty or outside the displayed
     *         image, or the visible part of the target is not aligned and
     *         @ref placement::fill_to_alignment is false.
     * @retval idfxx::errc::invalid_size The image as it will be decoded is over 65535
     *         pixels a side or 100 megapixels, or needs more working memory than a
     *         `size_t` can count.
     * @retval idfxx::image::errc::too_large The image needs more working memory than
     *         @ref render_config::memory_limit.
     */
    template<decoder Decoder>
    [[nodiscard]] static result<renderer>
    make(Decoder& decoder, const placement& where, const render_config& config);

    renderer(const renderer&) = delete;
    renderer& operator=(const renderer&) = delete;

    /**
     * @brief Move-constructs a renderer, taking over its state.
     *
     * @param other The renderer to move from. It must not be used afterward,
     *              other than to be destroyed or assigned to.
     */
    renderer(renderer&& other) noexcept;

    /**
     * @brief Move-assigns a renderer, releasing this one's state.
     *
     * @param other The renderer to move from. It must not be used afterward,
     *              other than to be destroyed or assigned to.
     * @return A reference to this renderer.
     */
    renderer& operator=(renderer&& other) noexcept;

    /**
     * @brief Destroys the renderer and releases its working memory.
     */
    ~renderer();

    /**
     * @brief Returns the rectangle of rows that the renderer delivers.
     *
     * @return The visible part of the target, plus any fill to the alignment, in
     *         screen coordinates. It is never negative, and has no pixels when
     *         the target is fully off-screen.
     */
    [[nodiscard]] rect output() const noexcept { return _output; }

    /**
     * @brief Checks whether the renderer delivers nothing.
     *
     * @return true if the target is fully off-screen. Pushed rows are then
     *         accepted and ignored.
     */
    [[nodiscard]] bool empty() const noexcept { return _output.width == 0; }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Takes the next source rows, and delivers the output rows that they complete.
     *
     * Calls @p out once for each completed output row, from top to bottom, at
     * the row's position on the screen. Each call passes a view of the row's
     * pixels, as wide as @ref output, that is valid only during the call. Each
     * push delivers all the rows that are ready, so the push of the last source
     * row delivers every remaining row.
     *
     * After a sink returns an error or throws an exception, the renderer cannot
     * continue. After an error, a further push fails with
     * idfxx::errc::invalid_state. After an exception, a further push must not be
     * made.
     *
     * @tparam S The sink type. See @ref idfxx::image::sink.
     * @param at The position of the block in the image: `{0, y}`, with `y` the
     *           first row not yet pushed.
     * @param rows The source rows, of the full image width and any height.
     * @param out The destination for the output rows. If it returns an error,
     *            the push stops and fails with that error.
     *
     * @note During a long operation, this yields to let lower-priority tasks run, so
     *       it must not be called where blocking is not allowed (from an ISR or
     *       critical section).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_state if the block is
     *         not the next one in the image or runs past its end, or an earlier
     *         push failed; idfxx::errc::invalid_size if the width of the rows is
     *         not the image's; or the error returned by @p out.
     */
    template<sink S>
    void push(point at, view<const rgb888> rows, S&& out) {
        unwrap(try_push(at, rows, std::forward<S>(out)));
    }
#endif

    /**
     * @brief Takes the next source rows, and delivers the output rows that they complete.
     *
     * Calls @p out once for each completed output row, from top to bottom, at
     * the row's position on the screen. Each call passes a view of the row's
     * pixels, as wide as @ref output, that is valid only during the call. Each
     * push delivers all the rows that are ready, so the push of the last source
     * row delivers every remaining row.
     *
     * After a sink returns an error or throws an exception, the renderer cannot
     * continue. After an error, a further push fails with
     * idfxx::errc::invalid_state. After an exception, a further push must not be
     * made.
     *
     * @tparam S The sink type. See @ref idfxx::image::sink.
     * @param at The position of the block in the image: `{0, y}`, with `y` the
     *           first row not yet pushed.
     * @param rows The source rows, of the full image width and any height.
     * @param out The destination for the output rows. If it returns an error,
     *            the push stops and fails with that error.
     *
     * @note During a long operation, this yields to let lower-priority tasks run, so
     *       it must not be called where blocking is not allowed (from an ISR or
     *       critical section).
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_state The block is not the next one in the
     *         image or runs past its end, or an earlier push failed.
     * @retval idfxx::errc::invalid_size The width of the rows is not the image's.
     * @retval other The error returned by @p out, unchanged.
     */
    template<sink S>
    [[nodiscard]] result<void> try_push(point at, view<const rgb888> rows, S&& out) {
        if (auto r = _check_rows(at, rows); !r) {
            return r;
        }
        for (size_t y = 0; y < rows.height(); ++y) {
            _accept_row(rows.row(y).data());
            while (const auto row = _next_row()) {
                result<void> r = std::invoke(out, row->at, row->pixels);
                if (!r) {
                    _abort();
                    return r;
                }
            }
        }
        return {};
    }

private:
    /** @cond INTERNAL */
    struct state;

    struct output_row {
        point at;
        view<const rgb888> pixels;
    };

    friend result<renderer> detail::make_decoded_renderer(
        size_t,
        size_t,
        size_t,
        size_t,
        orientation,
        const placement&,
        const render_config&
    );
    friend result<renderer> detail::make_offscreen_renderer(size_t, size_t);

    renderer(std::unique_ptr<state> s, rect output) noexcept;

    [[nodiscard]] result<void> _check_rows(point at, const view<const rgb888>& rows) const;
    void _accept_row(const rgb888* row);
    // The next output row, if it is ready.
    [[nodiscard]] std::optional<output_row> _next_row();
    void _abort() noexcept;

    std::unique_ptr<state> _state;
    rect _output;
    /** @endcond */
};

template<decoder Decoder>
result<renderer>
renderer::make(Decoder& decoder, const placement& where, const render_config& config) {
    const auto& info = decoder.info();
    auto plan = detail::plan_decode(info.width, info.height, info.orientation, where, config);
    if (!plan) {
        return error(plan.error());
    }
    if (!plan->visible) {
        return detail::make_offscreen_renderer(info.width, info.height);
    }
    size decoded{info.width, info.height};
    if constexpr (scaling_decoder<Decoder>) {
        decoder.scale_to_cover(plan->cover_size.width, plan->cover_size.height);
        decoded = {decoder.output_width(), decoder.output_height()};
    }
    return detail::make_decoded_renderer(
        decoded.width, decoded.height, info.width, info.height, info.orientation, where, config
    );
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
template<decoder Decoder>
renderer::renderer(Decoder& decoder, const placement& where, const render_config& config)
    : renderer(unwrap(make(decoder, where, config))) {}

/**
 * @headerfile <idfxx/image>
 * @brief Decodes an image and renders it through a sink.
 *
 * Reads the image's size and orientation from @p decoder. If the decoder can
 * scale, the image is decoded no larger than needed to cover the output. This
 * saves time and memory. If the target is fully off-screen, the function
 * returns at once, without decoding. A target whose visible part shows only
 * background, such as @ref layout::fit with the picture off-screen, is still
 * decoded, at the smallest scale that the decoder offers. Everything else
 * behaves as for @ref renderer.
 *
 * @tparam Decoder The decoder type. See @ref idfxx::image::decoder. When it is
 *                 an @ref idfxx::image::scaling_decoder, the image is decoded at
 *                 a reduced scale. It has not been decoded yet.
 * @tparam S The sink type. See @ref idfxx::image::sink.
 * @param decoder The decoder, which the render decodes. It cannot be decoded
 *                again.
 * @param out The destination for the output rows, as for @ref renderer::push.
 * @param where Where and how to place the picture.
 * @param config The screen, and the limits of rendering on it.
 *
 * @note During a long operation, this yields to let lower-priority tasks run, so
 *       it must not be called where blocking is not allowed (from an ISR or
 *       critical section).
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error with idfxx::errc::invalid_arg if the image, the
 *         screen or the target is empty, `x_alignment` is zero, the crop is empty or
 *         outside the displayed image, or the visible part of the target is not aligned
 *         and @ref placement::fill_to_alignment is false; idfxx::errc::invalid_size if
 *         the image as it will be decoded is over 65535 pixels a side or 100 megapixels,
 *         or needs more working memory than a `size_t` can count;
 *         idfxx::image::errc::too_large if it needs more working memory than
 *         @ref render_config::memory_limit; the decoder's error; or the error returned
 *         by @p out.
 *
 * @code
 * idfxx::memory_source src{jpeg_bytes};
 * idfxx::jpeg::decoder dec(src);
 *
 * // Fit the photo into the left half of the screen, on a black background.
 * idfxx::image::render(
 *     dec,
 *     write_rows,
 *     {
 *         .target = idfxx::image::rect{.x = 0, .y = 0, .width = 160, .height = 240},
 *         .layout = idfxx::image::layout::fit,
 *         .background = {0, 0, 0},
 *     },
 *     {.screen_width = 320, .screen_height = 240}
 * );
 * @endcode
 */
template<decoder Decoder, sink S>
void render(Decoder& decoder, S&& out, const placement& where, const render_config& config) {
    unwrap(try_render(decoder, std::forward<S>(out), where, config));
}
#endif

/**
 * @headerfile <idfxx/image>
 * @brief Decodes an image and renders it through a sink.
 *
 * Reads the image's size and orientation from @p decoder. If the decoder can
 * scale, the image is decoded no larger than needed to cover the output. This
 * saves time and memory. If the target is fully off-screen, the function
 * returns at once, without decoding. A target whose visible part shows only
 * background, such as @ref layout::fit with the picture off-screen, is still
 * decoded, at the smallest scale that the decoder offers. Everything else
 * behaves as for @ref renderer.
 *
 * @tparam Decoder The decoder type. See @ref idfxx::image::decoder. When it is
 *                 an @ref idfxx::image::scaling_decoder, the image is decoded at
 *                 a reduced scale. It has not been decoded yet.
 * @tparam S The sink type. See @ref idfxx::image::sink.
 * @param decoder The decoder, which the render decodes. It cannot be decoded
 *                again.
 * @param out The destination for the output rows, as for @ref renderer::try_push.
 * @param where Where and how to place the picture.
 * @param config The screen, and the limits of rendering on it.
 *
 * @note During a long operation, this yields to let lower-priority tasks run, so
 *       it must not be called where blocking is not allowed (from an ISR or
 *       critical section).
 * @return Success, or an error.
 * @retval idfxx::errc::invalid_arg The image, the screen or the target is empty,
 *         `x_alignment` is zero, the crop is empty or outside the displayed image, or
 *         the visible part of the target is not aligned and
 *         @ref placement::fill_to_alignment is false.
 * @retval idfxx::errc::invalid_size The image as it will be decoded is over 65535
 *         pixels a side or 100 megapixels, or needs more working memory than a `size_t`
 *         can count.
 * @retval idfxx::image::errc::too_large The image needs more working memory than
 *         @ref render_config::memory_limit.
 * @retval other The decoder's error, or the error returned by @p out, unchanged.
 */
template<decoder Decoder, sink S>
[[nodiscard]] result<void>
try_render(Decoder& decoder, S&& out, const placement& where, const render_config& config) {
    auto r = renderer::make(decoder, where, config);
    if (!r) {
        return error(r.error());
    }
    if (r->empty()) {
        return {};
    }
    return decoder.try_decode([&](point at, view<const rgb888> rows) -> result<void> {
        return r->try_push(at, rows, out);
    });
}

} // namespace idfxx::image

/** @cond INTERNAL */
namespace std {
template<>
struct is_error_code_enum<idfxx::image::errc> : true_type {};
} // namespace std
/** @endcond */

#ifdef CONFIG_IDFXX_STD_FORMAT
/** @cond INTERNAL */
#include <format>
namespace std {
template<>
struct formatter<idfxx::image::orientation> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::image::orientation o, FormatContext& ctx) const {
        auto s = to_string(o);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
} // namespace std
/** @endcond */
#endif // CONFIG_IDFXX_STD_FORMAT

/** @} */ // end of idfxx_image

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/epaper/ink_writer>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

namespace idfxx::epaper::detail {

namespace {

// A bit for each nibble that is a color6 value.
constexpr uint16_t valid_color6_nibbles = (1u << std::to_underlying(color6::black)) |
    (1u << std::to_underlying(color6::white)) | (1u << std::to_underlying(color6::yellow)) |
    (1u << std::to_underlying(color6::red)) | (1u << std::to_underlying(color6::blue)) |
    (1u << std::to_underlying(color6::green));

[[nodiscard]] constexpr bool valid_color6_nibble(uint8_t nibble) noexcept {
    return ((valid_color6_nibbles >> nibble) & 1u) != 0;
}

struct rectangle {
    size_t x;
    size_t y;
    size_t width;
    size_t height;
};

// The rectangle that the options describe on a destination, once it is known to fit and to be
// aligned.
[[nodiscard]] result<rectangle>
place(size_t dest_width, size_t dest_height, size_t x_alignment, const ink_options& options) {
    if (options.band_rows == 0 || options.x >= dest_width || options.y >= dest_height) {
        return error(errc::invalid_arg);
    }
    const size_t width = options.width.value_or(dest_width - options.x);
    const size_t height = options.height.value_or(dest_height - options.y);
    if (width == 0 || height == 0 || width > dest_width - options.x ||
        height > dest_height - options.y) {
        return error(errc::invalid_arg);
    }
    const size_t right = options.x + width;
    if (options.x % x_alignment != 0 || (right != dest_width && right % x_alignment != 0)) {
        return error(errc::invalid_arg);
    }
    return rectangle{.x = options.x, .y = options.y, .width = width, .height = height};
}

// Fills the buffer from the source. Reads nothing past the buffer's end, and doesn't wait for the
// end of the stream.
[[nodiscard]] result<void>
read_exactly(idfxx::detail::byte_source_ref source, std::span<uint8_t> into) {
    while (!into.empty()) {
        auto n = source(into);
        if (!n) {
            return error(n.error());
        }
        if (*n == 0) {
            return error(errc::invalid_size);
        }
        into = into.subspan(std::min(*n, into.size()));
    }
    return {};
}

// Reads the first rows of a band. The bytes of a mono band are the input's, with the padding bits
// white: a framebuffer's padding is uploaded with its row, and the next column may be on the glass.
[[nodiscard]] result<void> read_band(
    mono_framebuffer& band,
    size_t rows,
    idfxx::detail::byte_source_ref source,
    std::span<uint8_t> /* packed_row */
) {
    const size_t stride = band.stride_bytes();
    const auto bytes = band.data().first(rows * stride);
    if (auto r = read_exactly(source, bytes); !r) {
        return r;
    }
    if (const size_t used = band.width() % 8; used != 0) {
        for (size_t y = 0; y < rows; ++y) {
            bytes[y * stride + stride - 1] |= static_cast<uint8_t>(0xFF >> used);
        }
    }
    return {};
}

// The bytes of a color6 band are the input's, once they are known to be valid, with the padding
// nibble white, as in a mono band.
[[nodiscard]] result<void> read_band(
    color6_framebuffer& band,
    size_t rows,
    idfxx::detail::byte_source_ref source,
    std::span<uint8_t> /* packed_row */
) {
    const auto bytes = band.data().first(rows * band.stride_bytes());
    if (auto r = read_exactly(source, bytes); !r) {
        return r;
    }
    const bool valid = std::ranges::all_of(bytes, [](uint8_t byte) {
        return valid_color6_nibble(byte >> 4) && valid_color6_nibble(byte & 0x0F);
    });
    if (!valid) {
        return error(errc::invalid_arg);
    }
    if (band.width() % 2 != 0) {
        const size_t stride = band.stride_bytes();
        for (size_t y = 0; y < rows; ++y) {
            uint8_t& last = bytes[y * stride + stride - 1];
            last = static_cast<uint8_t>((last & 0xF0) | std::to_underlying(color6::white));
        }
    }
    return {};
}

// Packs the even-numbered bits into a byte, in the same order.
[[nodiscard]] constexpr uint8_t even_bits(uint32_t bits) noexcept {
    bits &= 0x5555;
    bits = (bits | (bits >> 1)) & 0x3333;
    bits = (bits | (bits >> 2)) & 0x0F0F;
    return static_cast<uint8_t>(bits | (bits >> 4));
}

// A gray4 band keeps its levels in two planes. The input's code 0 is the darkest and a level's 0 is
// white, so a level is the inverse of its code. Two bytes of the input hold the pixels of one byte
// of each plane. Padding bits stay white.
[[nodiscard]] result<void> read_band(
    gray4_framebuffer& band,
    size_t rows,
    idfxx::detail::byte_source_ref source,
    std::span<uint8_t> packed_row
) {
    const size_t stride = band.stride_bytes();
    const auto last_mask = static_cast<uint8_t>(0xFF << (stride * 8 - band.width()));
    for (size_t y = 0; y < rows; ++y) {
        if (auto r = read_exactly(source, packed_row); !r) {
            return r;
        }
        const auto plane0 = band.plane(0).subspan(y * stride, stride);
        const auto plane1 = band.plane(1).subspan(y * stride, stride);
        for (size_t i = 0; i < stride; ++i) {
            // The input has no second byte if the last 4 pixels are padding.
            const uint32_t left = packed_row[2 * i];
            const uint32_t right = 2 * i + 1 < packed_row.size() ? packed_row[2 * i + 1] : 0;
            const uint32_t levels = ~((left << 8) | right);
            plane0[i] = even_bits(levels);
            plane1[i] = even_bits(levels >> 1);
        }
        plane0.back() &= last_mask;
        plane1.back() &= last_mask;
    }
    return {};
}

// Reads the rectangle's rows a band at a time, passing each band to write_band with the
// number of rows that it holds and the destination row of the first.
template<typename Framebuffer, typename WriteBand>
[[nodiscard]] result<void> write_bands(
    idfxx::detail::byte_source_ref source,
    const rectangle& at,
    size_t band_rows,
    WriteBand&& write_band
) {
    const size_t band_height = std::min(band_rows, at.height);
    auto band = Framebuffer::make(at.width, band_height);
    if (!band) {
        return error(band.error());
    }
    std::vector<uint8_t> packed_row;
    if constexpr (std::same_as<Framebuffer, gray4_framebuffer>) {
        packed_row.resize((at.width + 3) / 4);
    }
    for (size_t done = 0; done < at.height;) {
        const size_t rows = std::min(band_height, at.height - done);
        if (auto r = read_band(*band, rows, source, packed_row); !r) {
            return r;
        }
        if (auto r = write_band(std::as_const(*band), rows, at.y + done); !r) {
            return r;
        }
        done += rows;
    }
    return {};
}

template<typename Framebuffer>
[[nodiscard]] result<void>
write_to_panel(panel& display, idfxx::detail::byte_source_ref source, const ink_options& options) {
    const auto at =
        place(display.display_width(), display.display_height(), Framebuffer::x_alignment, options);
    if (!at) {
        return error(at.error());
    }
    return write_bands<Framebuffer>(
        source, *at, options.band_rows, [&](const Framebuffer& band, size_t rows, size_t y) {
            return display.try_write_rows(band, 0, rows, at->x, y);
        }
    );
}

// Copies the rows of a band's bytes to a destination's. The left edge is on a byte boundary. The
// right edge is also on a byte boundary, or else it is the destination's right edge, where both
// have the same padding. The band's stride never extends past the rectangle's bytes.
void copy_rows(
    std::span<const uint8_t> band,
    size_t band_stride,
    size_t rows,
    std::span<uint8_t> dest,
    size_t dest_stride,
    size_t dest_x_byte,
    size_t dest_y
) {
    for (size_t row = 0; row < rows; ++row) {
        std::memcpy(
            dest.data() + (dest_y + row) * dest_stride + dest_x_byte,
            band.data() + row * band_stride,
            band_stride
        );
    }
}

template<typename Framebuffer>
[[nodiscard]] result<void> write_to_framebuffer(
    Framebuffer& dest,
    idfxx::detail::byte_source_ref source,
    const ink_options& options
) {
    const auto at = place(dest.width(), dest.height(), Framebuffer::x_alignment, options);
    if (!at) {
        return error(at.error());
    }
    // A framebuffer's alignment is the number of pixels in a byte of its rows.
    const size_t x_byte = at->x / Framebuffer::x_alignment;
    return write_bands<Framebuffer>(
        source,
        *at,
        options.band_rows,
        [&](const Framebuffer& band, size_t rows, size_t y) -> result<void> {
            const size_t band_stride = band.stride_bytes();
            const size_t dest_stride = dest.stride_bytes();
            if constexpr (std::same_as<Framebuffer, gray4_framebuffer>) {
                copy_rows(band.plane(0), band_stride, rows, dest.plane(0), dest_stride, x_byte, y);
                copy_rows(band.plane(1), band_stride, rows, dest.plane(1), dest_stride, x_byte, y);
            } else {
                copy_rows(band.data(), band_stride, rows, dest.data(), dest_stride, x_byte, y);
            }
            return {};
        }
    );
}

} // namespace

result<void>
try_write_inks(panel& display, idfxx::detail::byte_source_ref source, const ink_options& options) {
    if (!display.usable()) {
        return error(errc::invalid_state);
    }
    switch (display.color_mode()) {
    case color_mode::mono:
        return write_to_panel<mono_framebuffer>(display, source, options);
    case color_mode::gray4:
        return write_to_panel<gray4_framebuffer>(display, source, options);
    case color_mode::color6:
        return write_to_panel<color6_framebuffer>(display, source, options);
    }
    return error(errc::invalid_state);
}

result<void> try_write_inks(
    mono_framebuffer& framebuffer,
    idfxx::detail::byte_source_ref source,
    const ink_options& options
) {
    return write_to_framebuffer(framebuffer, source, options);
}

result<void> try_write_inks(
    gray4_framebuffer& framebuffer,
    idfxx::detail::byte_source_ref source,
    const ink_options& options
) {
    return write_to_framebuffer(framebuffer, source, options);
}

result<void> try_write_inks(
    color6_framebuffer& framebuffer,
    idfxx::detail::byte_source_ref source,
    const ink_options& options
) {
    return write_to_framebuffer(framebuffer, source, options);
}

} // namespace idfxx::epaper::detail

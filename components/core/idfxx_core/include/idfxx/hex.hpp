// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/hex>
 * @file hex.hpp
 * @brief Hexadecimal text for byte buffers.
 *
 * @defgroup idfxx_core_hex Hex Formatting and Parsing
 * @ingroup idfxx_core
 * @brief Render byte buffers as hexadecimal text, and parse hexadecimal text into bytes.
 *
 * `idfxx::hex` presents any byte buffer accepted by `idfxx::byte_view` as hexadecimal text, two
 * digits per byte, for digests, hardware addresses, identifiers and hex dumps. It works with
 * `std::format` and with `idfxx::to_string`.
 *
 * `idfxx::parse_hex` does the reverse. It reads hexadecimal text, two digits per byte with an
 * optional separator, into the caller's buffer or into a `std::array`:
 *
 * @code
 * std::array<std::byte, 32> digest = ...;
 * std::string s = std::format("{}", idfxx::hex(digest)); // "9f86d081884c7d65..."
 *
 * std::array<uint8_t, 6> mac = ...;
 * auto opts = idfxx::hex_options{.separator = ":", .letter_case = idfxx::hex_case::upper};
 * std::string m = idfxx::to_string(idfxx::hex(mac, opts)); // "AA:BB:CC:DD:EE:FF"
 *
 * auto addr = idfxx::parse_hex<6>("AA:BB:CC:DD:EE:FF", ":"); // std::array<std::byte, 6>
 *
 * std::array<std::byte, 64> buf;
 * idfxx::byte_span key = idfxx::parse_hex("000102030405", buf); // the first 6 bytes of buf
 * @endcode
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/byte_view>
#include <idfxx/error>

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace idfxx {

/**
 * @headerfile <idfxx/hex>
 * @brief Letter case of the hex digits `a`–`f`.
 */
enum class hex_case {
    lower, ///< Digits `0`–`9` and `a`–`f`.
    upper, ///< Digits `0`–`9` and `A`–`F`.
};

/**
 * @headerfile <idfxx/hex>
 * @brief Options controlling how @ref hex renders bytes.
 */
struct hex_options {
    /** @brief Text placed between consecutive bytes, such as `":"` or `" "`. Empty for none. */
    std::string_view separator = {};
    /** @brief Letter case of the hex digits. */
    hex_case letter_case = hex_case::lower;
};

/**
 * @headerfile <idfxx/hex>
 * @brief Hexadecimal presentation of a byte buffer.
 *
 * A lightweight, non-owning value that refers to a byte buffer and the @ref hex_options to render
 * it with. Pass it to `std::format` or `idfxx::to_string` to produce the text. Each byte becomes
 * two hex digits, most significant digit first, in buffer order. An empty buffer renders as empty
 * text.
 *
 * The bytes and the separator are referenced, not copied: both must outlive every use of the
 * `hex` value. Creating it inside the formatting expression, as in the examples below, satisfies
 * this.
 *
 * With `CONFIG_IDFXX_STD_FORMAT` enabled, `std::format` accepts the standard fill, alignment and
 * width options for strings (for example `{:>20}`), applied to the text as a whole. Precision and
 * the debug (`?`) presentation are rejected, since they would shorten or quote the digits. Letter
 * case and separator are chosen through @ref hex_options, not the format spec.
 *
 * @code
 * std::format("{}", idfxx::hex(buf));                          // "deadbeef"
 * std::format("{}", idfxx::hex(buf, {.separator = " "}));      // "de ad be ef"
 * std::format("{}", idfxx::hex(buf, {.letter_case = idfxx::hex_case::upper})); // "DEADBEEF"
 * std::format("[{:>12}]", idfxx::hex(buf));                    // "[    deadbeef]"
 * @endcode
 */
class hex {
public:
    /**
     * @brief Creates a hex presentation of a byte buffer.
     *
     * @param bytes The bytes to render. Must outlive every use of this value.
     * @param options How to render them. Its separator must outlive every use of this value.
     */
    explicit constexpr hex(byte_view bytes, hex_options options = {}) noexcept
        : _bytes(bytes)
        , _options(options) {}

    /**
     * @brief Returns the bytes being rendered.
     * @return A view of the bytes.
     */
    [[nodiscard]] constexpr byte_view bytes() const noexcept { return _bytes; }

    /**
     * @brief Returns the rendering options.
     * @return The options given at construction.
     */
    [[nodiscard]] constexpr hex_options options() const noexcept { return _options; }

private:
    byte_view _bytes;
    hex_options _options;
};

/**
 * @headerfile <idfxx/hex>
 * @brief Returns the hexadecimal text of a byte buffer.
 *
 * @param h The bytes and options to render.
 * @return Two hex digits per byte in buffer order, with the separator between bytes, such as
 *         "deadbeef" or "AA:BB:CC:DD:EE:FF".
 */
[[nodiscard]] std::string to_string(hex h);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @headerfile <idfxx/hex>
 * @brief Parses hexadecimal text into a buffer.
 *
 * Each byte is two hex digits, most significant digit first. The digits `a`–`f` can be in either
 * letter case, and the cases can be mixed. With a non-empty @p separator, the separator appears
 * exactly once between consecutive bytes, and nowhere else. With an empty @p separator, the
 * digits are contiguous. Empty text encodes zero bytes.
 *
 * The bytes are written to the front of @p out. Bytes of @p out after the returned prefix are not
 * changed. If parsing fails, the contents of @p out are unspecified.
 *
 * Badly formed text fails with `idfxx::errc::invalid_arg`, even if it also encodes too many bytes.
 *
 * @param text      The hexadecimal text, such as "deadbeef" or "DE:AD:BE:EF".
 * @param out       The buffer to fill: any contiguous range of `std::byte` or `uint8_t`. It can be
 *                  larger than the number of bytes that @p text encodes.
 * @param separator The text between consecutive bytes, such as `":"` or `" "`. Empty for none.
 *
 * @return The prefix of @p out that holds the bytes, in text order.
 *
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error with `idfxx::errc::invalid_arg` if @p text is badly formed, or with
 *         `idfxx::errc::invalid_size` if @p text encodes more bytes than @p out holds.
 *
 * @code
 * std::array<uint8_t, 16> buf;
 * auto bytes = idfxx::parse_hex("01:02:03", buf, ":"); // 3 bytes: 0x01, 0x02, 0x03
 * @endcode
 */
[[nodiscard]] byte_span
parse_hex(std::string_view text, byte_span out, std::string_view separator = {});

/**
 * @headerfile <idfxx/hex>
 * @brief Parses hexadecimal text that encodes exactly @p N bytes.
 *
 * The text has the same form as for the buffer form of @ref parse_hex. It must encode exactly
 * @p N bytes.
 *
 * Badly formed text fails with `idfxx::errc::invalid_arg`, even if it also encodes the wrong number
 * of bytes.
 *
 * @tparam N The number of bytes that @p text encodes. Must be greater than 0.
 *
 * @param text      The hexadecimal text, such as "deadbeef" or "DE:AD:BE:EF".
 * @param separator The text between consecutive bytes, such as `":"` or `" "`. Empty for none.
 *
 * @return The bytes, in text order.
 *
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error with `idfxx::errc::invalid_arg` if @p text is badly formed, or with
 *         `idfxx::errc::invalid_size` if @p text does not encode exactly @p N bytes. Empty text
 *         encodes zero bytes, so it fails with this error.
 *
 * @code
 * auto mac = idfxx::parse_hex<6>("aa:bb:cc:01:02:03", ":"); // std::array<std::byte, 6>
 * @endcode
 */
template<size_t N>
    requires(N > 0)
[[nodiscard]] std::array<std::byte, N>
parse_hex(std::string_view text, std::string_view separator = {});
#endif

/**
 * @headerfile <idfxx/hex>
 * @brief Parses hexadecimal text into a buffer.
 *
 * Each byte is two hex digits, most significant digit first. The digits `a`–`f` can be in either
 * letter case, and the cases can be mixed. With a non-empty @p separator, the separator appears
 * exactly once between consecutive bytes, and nowhere else. With an empty @p separator, the
 * digits are contiguous. Empty text encodes zero bytes.
 *
 * The bytes are written to the front of @p out. Bytes of @p out after the returned prefix are not
 * changed. If parsing fails, the contents of @p out are unspecified.
 *
 * Badly formed text fails with `idfxx::errc::invalid_arg`, even if it also encodes too many bytes.
 *
 * @param text      The hexadecimal text, such as "deadbeef" or "DE:AD:BE:EF".
 * @param out       The buffer to fill: any contiguous range of `std::byte` or `uint8_t`. It can be
 *                  larger than the number of bytes that @p text encodes.
 * @param separator The text between consecutive bytes, such as `":"` or `" "`. Empty for none.
 *
 * @return The prefix of @p out that holds the bytes, in text order, or an error.
 * @retval idfxx::errc::invalid_arg @p text is badly formed: a character that is not a hex digit
 *         where a digit is expected, a byte with only one digit, or a missing, extra or misplaced
 *         separator.
 * @retval idfxx::errc::invalid_size @p text encodes more bytes than @p out holds.
 */
[[nodiscard]] result<byte_span>
try_parse_hex(std::string_view text, byte_span out, std::string_view separator = {});

/**
 * @headerfile <idfxx/hex>
 * @brief Parses hexadecimal text that encodes exactly @p N bytes.
 *
 * The text has the same form as for the buffer form of @ref try_parse_hex. It must encode exactly
 * @p N bytes.
 *
 * Badly formed text fails with `idfxx::errc::invalid_arg`, even if it also encodes the wrong number
 * of bytes.
 *
 * @tparam N The number of bytes that @p text encodes. Must be greater than 0.
 *
 * @param text      The hexadecimal text, such as "deadbeef" or "DE:AD:BE:EF".
 * @param separator The text between consecutive bytes, such as `":"` or `" "`. Empty for none.
 *
 * @return The bytes, in text order, or an error.
 * @retval idfxx::errc::invalid_arg @p text is badly formed: a character that is not a hex digit
 *         where a digit is expected, a byte with only one digit, or a missing, extra or misplaced
 *         separator.
 * @retval idfxx::errc::invalid_size @p text does not encode exactly @p N bytes. Empty text
 *         encodes zero bytes, so it fails with this error.
 */
template<size_t N>
    requires(N > 0)
[[nodiscard]] result<std::array<std::byte, N>>
try_parse_hex(std::string_view text, std::string_view separator = {}) {
    std::array<std::byte, N> out{};
    auto r = try_parse_hex(text, out, separator);
    if (!r) {
        return error(r.error());
    }
    if (r->size() != N) {
        return error(errc::invalid_size);
    }
    return out;
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
template<size_t N>
    requires(N > 0)
std::array<std::byte, N> parse_hex(std::string_view text, std::string_view separator) {
    return unwrap(try_parse_hex<N>(text, separator));
}
#endif

/// @cond INTERNAL
namespace detail {

// Writes the hex text of h to out and returns the advanced iterator.
template<typename OutputIt>
constexpr OutputIt write_hex(hex h, OutputIt out) {
    constexpr std::string_view lower_digits = "0123456789abcdef";
    constexpr std::string_view upper_digits = "0123456789ABCDEF";
    const auto options = h.options();
    const auto digits = options.letter_case == hex_case::upper ? upper_digits : lower_digits;
    const auto bytes = h.bytes();
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i > 0) {
            out = std::ranges::copy(options.separator, out).out;
        }
        const auto v = std::to_integer<unsigned>(bytes[i]);
        *out++ = digits[v >> 4];
        *out++ = digits[v & 0xF];
    }
    return out;
}

} // namespace detail
/// @endcond

} // namespace idfxx

/** @} */ // end of idfxx_core_hex

#ifdef CONFIG_IDFXX_STD_FORMAT
/// @cond INTERNAL
#include <cstdlib>
#include <format>
#include <iterator>
namespace std {

// Accepts the standard fill, align and width spec for strings, applied to the whole text.
// Rejects anything else, because precision or '?' would shorten or quote the digits. Without a
// spec, the digits are written straight to the output.
template<>
struct formatter<idfxx::hex> {
    std::formatter<std::string_view> _underlying;
    bool _has_spec = false;

    constexpr auto parse(format_parse_context& ctx) {
        auto it = ctx.begin();
        const auto end = ctx.end();
        _has_spec = it != end && *it != '}';
        if (!_has_spec) {
            return it;
        }
        // Accept exactly [[fill]align][width], where width is digits or a nested {arg-id}.
        auto is_align = [](char c) { return c == '<' || c == '^' || c == '>'; };
        auto fill_end = std::next(it);
        while (fill_end != end && (static_cast<unsigned char>(*fill_end) & 0xC0) == 0x80) {
            ++fill_end; // continuation bytes of a multi-byte fill character
        }
        if (fill_end != end && is_align(*fill_end)) {
            it = std::next(fill_end);
        } else if (is_align(*it)) {
            ++it;
        }
        const bool nested = it != end && *it == '{';
        if (nested) {
            ++it;
        }
        while (it != end && *it >= '0' && *it <= '9') {
            ++it;
        }
        if (nested) {
            if (it == end || *it != '}') {
                _reject(_spec_error);
            }
            ++it;
        }
        if (it != end && *it != '}') {
            _reject(_spec_error);
        }
        return _underlying.parse(ctx);
    }

    template<typename FormatContext>
    auto format(idfxx::hex h, FormatContext& ctx) const {
        if (!_has_spec) {
            return idfxx::detail::write_hex(h, ctx.out());
        }
        return _underlying.format(idfxx::to_string(h), ctx);
    }

private:
    static constexpr const char* _spec_error =
        "idfxx::hex accepts only fill, align and width in its format spec";

    // Not constexpr: calling it while checking a format string at compile time is a compile
    // error.
    [[noreturn]] static void _reject(const char* message) {
#if __cpp_exceptions
        throw std::format_error(message);
#else
        (void)message;
        std::abort();
#endif
    }
};

} // namespace std
/// @endcond
#endif // CONFIG_IDFXX_STD_FORMAT

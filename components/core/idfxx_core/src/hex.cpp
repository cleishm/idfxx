// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/hex>

#include <iterator>
#include <string>

namespace idfxx {

namespace {

// Returns the value of a hex digit, or -1 if c is not a hex digit.
constexpr int hex_digit_value(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

} // namespace

std::string to_string(hex h) {
    std::string result;
    result.reserve(h.bytes().size() * (2 + h.options().separator.size()));
    detail::write_hex(h, std::back_inserter(result));
    return result;
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
byte_span parse_hex(std::string_view text, byte_span out, std::string_view separator) {
    return unwrap(try_parse_hex(text, out, separator));
}
#endif

result<byte_span> try_parse_hex(std::string_view text, byte_span out, std::string_view separator) {
    if (text.empty()) {
        return out.first(0);
    }
    // Each byte after the first follows a separator, so n bytes take n * stride - separator.size()
    // characters. The form of the whole text is checked before the size, so that badly formed
    // text always fails with invalid_arg. Bytes past the end of out are checked but not written.
    const std::size_t stride = 2 + separator.size();
    if ((text.size() + separator.size()) % stride != 0) {
        return error(errc::invalid_arg);
    }
    const std::size_t n = (text.size() + separator.size()) / stride;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t pos = i * stride;
        if (i > 0 && text.compare(pos - separator.size(), separator.size(), separator) != 0) {
            return error(errc::invalid_arg);
        }
        const int high = hex_digit_value(text[pos]);
        const int low = hex_digit_value(text[pos + 1]);
        if (high < 0 || low < 0) {
            return error(errc::invalid_arg);
        }
        if (i < out.size()) {
            out[i] = static_cast<std::byte>((high << 4) | low);
        }
    }
    if (n > out.size()) {
        return error(errc::invalid_size);
    }
    return out.first(n);
}

} // namespace idfxx

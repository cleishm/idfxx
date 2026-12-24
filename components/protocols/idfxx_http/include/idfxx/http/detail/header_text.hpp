// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/// @cond INTERNAL

// Internal-only header. Checks the text that the HTTP client and server put into the first line and
// the headers of a message.

#include <string_view>

namespace idfxx::http::detail {

// Returns whether text can be part of the first line of a message or of a header value. A line
// break would add lines to the message. A null character would truncate the C string that the
// driver receives.
[[nodiscard]] constexpr bool valid_line_text(std::string_view text) noexcept {
    return text.find_first_of(std::string_view{"\r\n\0", 3}) == std::string_view::npos;
}

// Returns whether name is a header name: a token (RFC 9110, section 5.6.2).
[[nodiscard]] constexpr bool valid_header_name(std::string_view name) noexcept {
    constexpr std::string_view token_chars = "0123456789"
                                             "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                             "abcdefghijklmnopqrstuvwxyz"
                                             "!#$%&'*+-.^_`|~";
    return !name.empty() && name.find_first_not_of(token_chars) == std::string_view::npos;
}

} // namespace idfxx::http::detail

/// @endcond

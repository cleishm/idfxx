// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Compile-time tests for the checks of the text in an HTTP message

#include "idfxx/http/detail/header_text.hpp"

#include <string_view>

using namespace idfxx::http::detail;
using namespace std::string_view_literals;

static_assert(valid_line_text(""sv));
static_assert(valid_line_text("text/plain; charset=utf-8"sv));
static_assert(valid_line_text("tab\t and \xC3\xA9"sv));
static_assert(!valid_line_text("a\rb"sv));
static_assert(!valid_line_text("a\nb"sv));
static_assert(!valid_line_text("a\0b"sv));
static_assert(!valid_line_text("a\r\n"sv));

static_assert(valid_header_name("X-Test_1"sv));
static_assert(valid_header_name("!#$%&'*+-.^_`|~"sv));
static_assert(!valid_header_name(""sv));
static_assert(!valid_header_name("X Test"sv));
static_assert(!valid_header_name("X-Test:"sv));
static_assert(!valid_header_name("X-Test\r\n"sv));
static_assert(!valid_header_name("X\0Test"sv));
static_assert(!valid_header_name("X-T\xC3\xA9st"sv));

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx hex formatting and parsing
// Uses ESP-IDF Unity test framework

#include "idfxx/hex.hpp"
#include "unity.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef CONFIG_IDFXX_STD_FORMAT
#include <format>
#endif

using namespace idfxx;

// =============================================================================
// Compile-time tests (static_assert)
// =============================================================================

static_assert(hex_options{}.separator.empty());
static_assert(hex_options{}.letter_case == hex_case::lower);

static_assert(std::is_same_v<decltype(try_parse_hex<4>("")), result<std::array<std::byte, 4>>>);
static_assert(
    std::is_same_v<decltype(try_parse_hex("", std::declval<byte_span>())), result<byte_span>>
);

namespace {

template<typename T>
void fails_with(errc expected, const result<T>& r) {
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(expected), r.error().value());
    TEST_ASSERT_TRUE(&r.error().category() == &idfxx::default_category());
}

const uint8_t* u8(const std::byte* p) {
    return reinterpret_cast<const uint8_t*>(p);
}

} // namespace

// =============================================================================
// to_string
// =============================================================================

TEST_CASE("hex of an empty buffer is empty", "[idfxx][core][hex]") {
    std::vector<uint8_t> empty;
    TEST_ASSERT_EQUAL_STRING("", to_string(hex(empty)).c_str());
    TEST_ASSERT_EQUAL_STRING("", to_string(hex(empty, {.separator = ":"})).c_str());
}

TEST_CASE("hex of a single byte", "[idfxx][core][hex]") {
    std::array<uint8_t, 1> one{0x5A};
    TEST_ASSERT_EQUAL_STRING("5a", to_string(hex(one)).c_str());
    // No separator appears with only one byte
    TEST_ASSERT_EQUAL_STRING("5a", to_string(hex(one, {.separator = ":"})).c_str());
}

TEST_CASE("hex defaults to lowercase with no separator", "[idfxx][core][hex]") {
    std::array<uint8_t, 4> bytes{0xDE, 0xAD, 0xBE, 0xEF};
    TEST_ASSERT_EQUAL_STRING("deadbeef", to_string(hex(bytes)).c_str());
}

TEST_CASE("hex upper case", "[idfxx][core][hex]") {
    std::array<uint8_t, 4> bytes{0xDE, 0xAD, 0xBE, 0xEF};
    TEST_ASSERT_EQUAL_STRING(
        "DEADBEEF",
        to_string(hex(bytes, {.letter_case = hex_case::upper})).c_str()
    );
    TEST_ASSERT_EQUAL_STRING(
        "deadbeef",
        to_string(hex(bytes, {.letter_case = hex_case::lower})).c_str()
    );
}

TEST_CASE("hex with a single-character separator", "[idfxx][core][hex]") {
    std::array<uint8_t, 6> mac{0xAA, 0xBB, 0xCC, 0x01, 0x02, 0x03};
    TEST_ASSERT_EQUAL_STRING(
        "AA:BB:CC:01:02:03",
        to_string(hex(mac, {.separator = ":", .letter_case = hex_case::upper})).c_str()
    );
    TEST_ASSERT_EQUAL_STRING("aa bb cc 01 02 03", to_string(hex(mac, {.separator = " "})).c_str());
}

TEST_CASE("hex with a multi-character separator", "[idfxx][core][hex]") {
    std::array<uint8_t, 3> bytes{0x01, 0x02, 0x03};
    TEST_ASSERT_EQUAL_STRING("01, 02, 03", to_string(hex(bytes, {.separator = ", "})).c_str());
    TEST_ASSERT_EQUAL_STRING("01::02::03", to_string(hex(bytes, {.separator = "::"})).c_str());
}

TEST_CASE("hex separator is neither leading nor trailing", "[idfxx][core][hex]") {
    std::array<uint8_t, 2> bytes{0x12, 0x34};
    auto s = to_string(hex(bytes, {.separator = "--"}));
    TEST_ASSERT_EQUAL_STRING("12--34", s.c_str());
    TEST_ASSERT_EQUAL(6, s.size());
}

TEST_CASE("hex accepts std::byte and uint8_t sources", "[idfxx][core][hex]") {
    std::array<std::byte, 3> as_byte{std::byte{0x0A}, std::byte{0xB0}, std::byte{0xFF}};
    std::array<uint8_t, 3> as_u8{0x0A, 0xB0, 0xFF};
    TEST_ASSERT_EQUAL_STRING("0ab0ff", to_string(hex(as_byte)).c_str());
    TEST_ASSERT_EQUAL_STRING("0ab0ff", to_string(hex(as_u8)).c_str());

    const std::vector<uint8_t> vec{0x01, 0x23};
    TEST_ASSERT_EQUAL_STRING("0123", to_string(hex(vec)).c_str());
}

TEST_CASE("hex pads and covers the byte range extremes", "[idfxx][core][hex]") {
    std::array<uint8_t, 4> bytes{0x00, 0xFF, 0x0F, 0xF0};
    TEST_ASSERT_EQUAL_STRING("00ff0ff0", to_string(hex(bytes)).c_str());
    TEST_ASSERT_EQUAL_STRING(
        "00:FF:0F:F0",
        to_string(hex(bytes, {.separator = ":", .letter_case = hex_case::upper})).c_str()
    );
}

TEST_CASE("hex accessors return construction arguments", "[idfxx][core][hex]") {
    std::array<uint8_t, 2> bytes{0x01, 0x02};
    hex h(bytes, {.separator = "-", .letter_case = hex_case::upper});
    TEST_ASSERT_EQUAL(2, h.bytes().size());
    TEST_ASSERT_TRUE(h.bytes().data() == reinterpret_cast<const std::byte*>(bytes.data()));
    TEST_ASSERT_EQUAL_STRING("-", std::string(h.options().separator).c_str());
    TEST_ASSERT_TRUE(h.options().letter_case == hex_case::upper);
}

// =============================================================================
// parse_hex
// =============================================================================

TEST_CASE("parse_hex reads lowercase, uppercase and mixed-case digits", "[idfxx][core][hex]") {
    const uint8_t expected[] = {0xDE, 0xAD, 0xBE, 0xEF};
    for (std::string_view text : {"deadbeef", "DEADBEEF", "DeAdbEeF"}) {
        std::array<std::byte, 4> buf{};
        auto r = try_parse_hex(text, buf);
        TEST_ASSERT_TRUE(r.has_value());
        TEST_ASSERT_EQUAL(4, r->size());
        TEST_ASSERT_TRUE(r->data() == buf.data());
        TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, u8(buf.data()), 4);
    }
}

TEST_CASE("parse_hex reads every digit value", "[idfxx][core][hex]") {
    const uint8_t expected[] = {
        0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF, 0xAB, 0xCD, 0xEF, 0x00, 0xFF
    };
    auto bytes = try_parse_hex<13>("0123456789abcdefABCDEF00ff");
    TEST_ASSERT_TRUE(bytes.has_value());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, u8(bytes->data()), 13);
}

TEST_CASE("parse_hex with a single-character separator", "[idfxx][core][hex]") {
    const uint8_t expected[] = {0xAA, 0xBB, 0xCC, 0x01, 0x02, 0x03};
    auto r = try_parse_hex<6>("AA:BB:CC:01:02:03", ":");
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, u8(r->data()), 6);

    // A single byte has no separator
    auto one = try_parse_hex<1>("5a", ":");
    TEST_ASSERT_TRUE(one.has_value());
    TEST_ASSERT_EQUAL_HEX8(0x5A, std::to_integer<uint8_t>((*one)[0]));
}

TEST_CASE("parse_hex with a multi-character separator", "[idfxx][core][hex]") {
    const uint8_t expected[] = {0x01, 0x02, 0x03};
    auto r = try_parse_hex<3>("01, 02, 03", ", ");
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, u8(r->data()), 3);

    fails_with(errc::invalid_arg, try_parse_hex<3>("01,02,03", ", "));
    fails_with(errc::invalid_arg, try_parse_hex<3>("01 ,02 ,03", ", "));
}

TEST_CASE("parse_hex round trips hex formatting", "[idfxx][core][hex]") {
    std::array<uint8_t, 8> bytes{0x00, 0x01, 0x7F, 0x80, 0xA5, 0x5A, 0xFE, 0xFF};

    auto plain = to_string(hex(bytes));
    auto r = try_parse_hex<8>(plain);
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(bytes.data(), u8(r->data()), 8);

    auto separated = to_string(hex(bytes, {.separator = " - ", .letter_case = hex_case::upper}));
    auto s = try_parse_hex<8>(separated, " - ");
    TEST_ASSERT_TRUE(s.has_value());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(bytes.data(), u8(s->data()), 8);
}

TEST_CASE("parse_hex of empty text", "[idfxx][core][hex]") {
    std::array<std::byte, 4> buf{};
    auto r = try_parse_hex("", buf);
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL(0, r->size());
    TEST_ASSERT_TRUE(try_parse_hex("", buf, ":").has_value());

    // An empty buffer holds the zero bytes of empty text
    std::vector<std::byte> empty;
    TEST_ASSERT_TRUE(try_parse_hex("", empty).has_value());

    fails_with(errc::invalid_size, try_parse_hex<1>(""));
    fails_with(errc::invalid_size, try_parse_hex<4>("", ":"));
}

TEST_CASE("parse_hex rejects an odd number of digits", "[idfxx][core][hex]") {
    std::array<std::byte, 4> buf{};
    fails_with(errc::invalid_arg, try_parse_hex("a", buf));
    fails_with(errc::invalid_arg, try_parse_hex("abc", buf));
    fails_with(errc::invalid_arg, try_parse_hex("ab:c", buf, ":"));
    fails_with(errc::invalid_arg, try_parse_hex("a:bc", buf, ":"));
    fails_with(errc::invalid_arg, try_parse_hex<2>("abc"));
}

TEST_CASE("parse_hex rejects characters that are not hex digits", "[idfxx][core][hex]") {
    std::array<std::byte, 4> buf{};
    fails_with(errc::invalid_arg, try_parse_hex("0g", buf));
    fails_with(errc::invalid_arg, try_parse_hex("g0", buf));
    fails_with(errc::invalid_arg, try_parse_hex("ab cd", buf));
    fails_with(errc::invalid_arg, try_parse_hex(" abcd", buf));
    fails_with(errc::invalid_arg, try_parse_hex("abcd ", buf));
    fails_with(errc::invalid_arg, try_parse_hex("0xab", buf));
    fails_with(errc::invalid_arg, try_parse_hex(std::string_view{"ab\0c", 4}, buf));
    fails_with(errc::invalid_arg, try_parse_hex<2>("0x12"));
}

TEST_CASE("parse_hex rejects a misplaced separator", "[idfxx][core][hex]") {
    std::array<std::byte, 4> buf{};
    // Leading
    fails_with(errc::invalid_arg, try_parse_hex(":aa:bb", buf, ":"));
    // Trailing
    fails_with(errc::invalid_arg, try_parse_hex("aa:bb:", buf, ":"));
    fails_with(errc::invalid_arg, try_parse_hex("aa,", buf, ", "));
    // Doubled
    fails_with(errc::invalid_arg, try_parse_hex("aa::bb", buf, ":"));
    // Missing
    fails_with(errc::invalid_arg, try_parse_hex("aabb", buf, ":"));
    fails_with(errc::invalid_arg, try_parse_hex("aa:bbcc", buf, ":"));
    // A different separator
    fails_with(errc::invalid_arg, try_parse_hex("aa-bb", buf, ":"));
    // A separator in text parsed without one
    fails_with(errc::invalid_arg, try_parse_hex("aa:bb", buf));
    // Only a separator
    fails_with(errc::invalid_arg, try_parse_hex(":", buf, ":"));
}

TEST_CASE("parse_hex rejects text longer than the buffer", "[idfxx][core][hex]") {
    std::array<std::byte, 2> buf{};
    fails_with(errc::invalid_size, try_parse_hex("aabbcc", buf));
    fails_with(errc::invalid_size, try_parse_hex("aa:bb:cc", buf, ":"));

    std::vector<std::byte> empty;
    fails_with(errc::invalid_size, try_parse_hex("aa", empty));
}

TEST_CASE("parse_hex checks the form before the size", "[idfxx][core][hex]") {
    std::array<std::byte, 2> buf{};
    // Too long and badly formed after the end of the buffer
    fails_with(errc::invalid_arg, try_parse_hex("aabbccg0", buf));
    fails_with(errc::invalid_arg, try_parse_hex("aa:bb:cc:", buf, ":"));
    fails_with(errc::invalid_arg, try_parse_hex("aabbc", buf));
    fails_with(errc::invalid_arg, try_parse_hex<2>("aabbccg0"));
    fails_with(errc::invalid_arg, try_parse_hex<4>("aabbc"));
}

TEST_CASE("parse_hex fills only the front of a larger buffer", "[idfxx][core][hex]") {
    std::array<std::byte, 8> buf;
    buf.fill(std::byte{0x55});
    auto r = try_parse_hex("01:02:03", buf, ":");
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL(3, r->size());
    TEST_ASSERT_TRUE(r->data() == buf.data());
    const uint8_t expected[] = {0x01, 0x02, 0x03, 0x55, 0x55, 0x55, 0x55, 0x55};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, u8(buf.data()), 8);
}

TEST_CASE("parse_hex fills a uint8_t buffer", "[idfxx][core][hex]") {
    std::array<uint8_t, 4> buf{};
    auto r = try_parse_hex("c0ffee", buf);
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL(3, r->size());
    TEST_ASSERT_TRUE(r->data() == reinterpret_cast<std::byte*>(buf.data()));
    const uint8_t expected[] = {0xC0, 0xFF, 0xEE, 0x00};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, buf.data(), 4);

    std::vector<uint8_t> vec(2);
    TEST_ASSERT_TRUE(try_parse_hex("1234", vec).has_value());
    TEST_ASSERT_EQUAL_HEX8(0x12, vec[0]);
    TEST_ASSERT_EQUAL_HEX8(0x34, vec[1]);
}

TEST_CASE("parse_hex<N> requires exactly N bytes", "[idfxx][core][hex]") {
    fails_with(errc::invalid_size, try_parse_hex<4>("aabbcc"));
    fails_with(errc::invalid_size, try_parse_hex<4>("aabbccddee"));
    fails_with(errc::invalid_size, try_parse_hex<4>("aa:bb:cc", ":"));
    fails_with(errc::invalid_size, try_parse_hex<2>("aa:bb:cc", ":"));
    TEST_ASSERT_TRUE(try_parse_hex<4>("aa:bb:cc:dd", ":").has_value());
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
TEST_CASE("parse_hex returns the bytes", "[idfxx][core][hex]") {
    std::array<std::byte, 8> buf{};
    byte_span bytes = parse_hex("01:02", buf, ":");
    TEST_ASSERT_EQUAL(2, bytes.size());
    TEST_ASSERT_TRUE(bytes.data() == buf.data());
    const uint8_t expected[] = {0x01, 0x02};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, u8(buf.data()), 2);

    std::array<std::byte, 3> arr = parse_hex<3>("C0FFEE");
    const uint8_t expected_arr[] = {0xC0, 0xFF, 0xEE};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected_arr, u8(arr.data()), 3);
}

TEST_CASE("parse_hex throws on error", "[idfxx][core][hex]") {
    auto throws = [](errc expected, auto&& parse) {
        bool threw = false;
        try {
            parse();
        } catch (const std::system_error& e) {
            threw = true;
            TEST_ASSERT_EQUAL(std::to_underlying(expected), e.code().value());
            TEST_ASSERT_TRUE(&e.code().category() == &idfxx::default_category());
        }
        TEST_ASSERT_TRUE(threw);
    };
    std::array<std::byte, 2> buf{};
    throws(errc::invalid_arg, [&] { std::ignore = parse_hex("0g", buf); });
    throws(errc::invalid_arg, [&] { std::ignore = parse_hex("aa:", buf, ":"); });
    throws(errc::invalid_size, [&] { std::ignore = parse_hex("aabbcc", buf); });
    throws(errc::invalid_arg, [] { std::ignore = parse_hex<2>("abc"); });
    throws(errc::invalid_size, [] { std::ignore = parse_hex<2>("aa"); });
    throws(errc::invalid_size, [] { std::ignore = parse_hex<2>(""); });
}
#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

// =============================================================================
// std::format
// =============================================================================

#ifdef CONFIG_IDFXX_STD_FORMAT

TEST_CASE("hex formats with std::format", "[idfxx][core][hex]") {
    std::array<uint8_t, 4> bytes{0xDE, 0xAD, 0xBE, 0xEF};
    TEST_ASSERT_EQUAL_STRING("deadbeef", std::format("{}", hex(bytes)).c_str());
    TEST_ASSERT_EQUAL_STRING(
        "DE AD BE EF",
        std::format("{}", hex(bytes, {.separator = " ", .letter_case = hex_case::upper})).c_str()
    );
    TEST_ASSERT_EQUAL_STRING("", std::format("{}", hex(std::vector<uint8_t>{})).c_str());
}

TEST_CASE("hex format honors fill/align/width spec", "[idfxx][core][hex]") {
    std::array<uint8_t, 4> bytes{0xDE, 0xAD, 0xBE, 0xEF};
    TEST_ASSERT_EQUAL_STRING("[    deadbeef]", std::format("[{:>12}]", hex(bytes)).c_str());
    TEST_ASSERT_EQUAL_STRING("[deadbeef    ]", std::format("[{:<12}]", hex(bytes)).c_str());
    TEST_ASSERT_EQUAL_STRING("[**deadbeef**]", std::format("[{:*^12}]", hex(bytes)).c_str());
    // Width smaller than the text does not truncate
    TEST_ASSERT_EQUAL_STRING("deadbeef", std::format("{:4}", hex(bytes)).c_str());
    // '.' and '?' are accepted as fill characters
    TEST_ASSERT_EQUAL_STRING("[..deadbeef..]", std::format("[{:.^12}]", hex(bytes)).c_str());
    TEST_ASSERT_EQUAL_STRING("[??deadbeef]", std::format("[{:?>10}]", hex(bytes)).c_str());
    // A multi-byte fill character
    TEST_ASSERT_EQUAL_STRING(
        "[\u00b7\u00b7deadbeef]", std::format("[{:\u00b7>10}]", hex(bytes)).c_str()
    );
    // Nested width argument
    auto h = hex(bytes);
    int width = 10;
    TEST_ASSERT_EQUAL_STRING(
        "[deadbeef  ]", std::vformat("[{:{}}]", std::make_format_args(h, width)).c_str()
    );
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
TEST_CASE("hex format rejects specs other than fill, align and width", "[idfxx][core][hex]") {
    std::array<uint8_t, 2> bytes{0xDE, 0xAD};
    auto h = hex(bytes);
    int width = 8;
    int precision = 3;
    auto rejects = [](std::string_view fmt, auto&&... args) {
        try {
            std::ignore = std::vformat(fmt, std::make_format_args(args...));
        } catch (const std::format_error&) {
            return true;
        }
        return false;
    };
    TEST_ASSERT_TRUE(rejects("{:.3}", h));
    TEST_ASSERT_TRUE(rejects("{:?}", h));
    TEST_ASSERT_TRUE(rejects("{:s}", h));
    TEST_ASSERT_TRUE(rejects("{:>8x}", h));
    TEST_ASSERT_TRUE(rejects("{:{}.{}}", h, width, precision));
}
#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

#endif // CONFIG_IDFXX_STD_FORMAT

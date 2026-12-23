// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx MAC address types
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "idfxx/mac.hpp"
#include "unity.h"

#include <esp_mac.h>
#include <type_traits>

using namespace idfxx;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

static_assert(std::is_enum_v<mac_type>);
static_assert(std::is_same_v<std::underlying_type_t<mac_type>, int>);

// mac_type values match ESP-IDF constants
static_assert(static_cast<int>(mac_type::wifi_sta) == ESP_MAC_WIFI_STA);
static_assert(static_cast<int>(mac_type::wifi_softap) == ESP_MAC_WIFI_SOFTAP);
static_assert(static_cast<int>(mac_type::bt) == ESP_MAC_BT);
static_assert(static_cast<int>(mac_type::ethernet) == ESP_MAC_ETH);
static_assert(static_cast<int>(mac_type::base) == ESP_MAC_BASE);
static_assert(static_cast<int>(mac_type::efuse_factory) == ESP_MAC_EFUSE_FACTORY);
static_assert(static_cast<int>(mac_type::efuse_custom) == ESP_MAC_EFUSE_CUSTOM);

// mac_address properties
static_assert(std::is_default_constructible_v<mac_address>);
static_assert(std::is_trivially_copyable_v<mac_address>);

// eui64_address properties
static_assert(std::is_default_constructible_v<eui64_address>);
static_assert(std::is_trivially_copyable_v<eui64_address>);
static_assert(sizeof(eui64_address) == 8);
static_assert(eui64_address{{1, 2, 3, 4, 5, 6, 7, 8}}[7] == 8);
static_assert(eui64_address{} != eui64_address{{0, 0, 0, 0, 0, 0, 0, 1}});

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

// mac_address construction

TEST_CASE("mac_address default is all zeros", "[idfxx][hw_support][mac]") {
    mac_address addr;
    for (int i = 0; i < 6; ++i) {
        TEST_ASSERT_EQUAL_UINT8(0, addr[i]);
    }
}

TEST_CASE("mac_address from array", "[idfxx][hw_support][mac]") {
    std::array<uint8_t, 6> bytes = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    mac_address addr(bytes);
    TEST_ASSERT_EQUAL_UINT8(0xAA, addr[0]);
    TEST_ASSERT_EQUAL_UINT8(0xFF, addr[5]);
}

TEST_CASE("mac_address from individual bytes", "[idfxx][hw_support][mac]") {
    mac_address addr(0x11, 0x22, 0x33, 0x44, 0x55, 0x66);
    TEST_ASSERT_EQUAL_UINT8(0x11, addr[0]);
    TEST_ASSERT_EQUAL_UINT8(0x66, addr[5]);
}

TEST_CASE("mac_address equality", "[idfxx][hw_support][mac]") {
    mac_address a(0x11, 0x22, 0x33, 0x44, 0x55, 0x66);
    mac_address b(0x11, 0x22, 0x33, 0x44, 0x55, 0x66);
    mac_address c(0x11, 0x22, 0x33, 0x44, 0x55, 0x67);
    TEST_ASSERT_TRUE(a == b);
    TEST_ASSERT_FALSE(a == c);
}

// to_string

TEST_CASE("to_string(mac_address) formats correctly", "[idfxx][hw_support][mac]") {
    mac_address addr(0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF);
    auto s = to_string(addr);
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", s.c_str());
}

TEST_CASE("to_string(mac_address) formats zeros", "[idfxx][hw_support][mac]") {
    mac_address addr;
    auto s = to_string(addr);
    TEST_ASSERT_EQUAL_STRING("00:00:00:00:00:00", s.c_str());
}

TEST_CASE("to_string(eui64_address) formats correctly", "[idfxx][hw_support][mac]") {
    eui64_address addr({0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0xDD, 0xEE, 0x0F});
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:FF:FE:DD:EE:0F", to_string(addr).c_str());
}

// MAC reading

TEST_CASE("try_base_mac_address returns valid MAC", "[idfxx][hw_support][mac]") {
    auto r = try_base_mac_address();
    TEST_ASSERT_TRUE(r.has_value());
}

TEST_CASE("try_default_mac returns valid MAC", "[idfxx][hw_support][mac]") {
    auto r = try_default_mac();
    TEST_ASSERT_TRUE(r.has_value());
}

TEST_CASE("try_default_mac returns the factory MAC", "[idfxx][hw_support][mac]") {
    auto mac = try_default_mac();
    auto factory = try_read_mac(mac_type::efuse_factory);
    TEST_ASSERT_TRUE(mac.has_value());
    TEST_ASSERT_TRUE(factory.has_value());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(factory->data(), mac->data(), 6);
}

TEST_CASE("try_custom_mac reports a missing custom MAC", "[idfxx][hw_support][mac]") {
    auto mac = try_custom_mac();
    auto read = try_read_mac(mac_type::efuse_custom);
    TEST_ASSERT_TRUE(mac == read);
    if (!mac) {
        TEST_ASSERT_TRUE(mac.error() == errc::invalid_mac);
    }
}

TEST_CASE("try_derive_local_mac changes only the first byte", "[idfxx][hw_support][mac]") {
    auto local = try_derive_local_mac(mac_address(0x60, 0x55, 0xF9, 0x00, 0x00, 0x01));
    TEST_ASSERT_TRUE(local == mac_address(0x62, 0x55, 0xF9, 0x00, 0x00, 0x01));
    auto again = try_derive_local_mac(*local);
    TEST_ASSERT_TRUE(again == mac_address(0x66, 0x55, 0xF9, 0x00, 0x00, 0x01));
}

TEST_CASE("the MAC functions reject a type without a MAC-48 address", "[idfxx][hw_support][mac]") {
    for (auto idf_type : {ESP_MAC_IEEE802154, ESP_MAC_EFUSE_EXT}) {
        const auto type = static_cast<mac_type>(idf_type);
#if SOC_IEEE802154_SUPPORTED
        const auto expected = errc::invalid_arg;
#else
        const auto expected = errc::not_supported;
#endif
        auto read = try_read_mac(type);
        TEST_ASSERT_FALSE(read.has_value());
        TEST_ASSERT_TRUE(read.error() == expected);
        auto set = try_set_interface_mac_address(mac_address{}, type);
        TEST_ASSERT_FALSE(set.has_value());
        TEST_ASSERT_TRUE(set.error() == expected);
    }
}

#if SOC_IEEE802154_SUPPORTED
TEST_CASE("ieee802154_address extends the base MAC, and can be set", "[idfxx][hw_support][mac]") {
    auto base = try_base_mac_address();
    auto original = try_ieee802154_address();
    TEST_ASSERT_TRUE(base.has_value());
    TEST_ASSERT_TRUE(original.has_value());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(base->data(), original->data(), 3);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(base->data() + 3, original->data() + 5, 3);

    const eui64_address other({0x02, 1, 2, 3, 4, 5, 6, 7});
    TEST_ASSERT_TRUE(try_set_ieee802154_address(other).has_value());
    TEST_ASSERT_TRUE(try_ieee802154_address() == other);
    TEST_ASSERT_TRUE(try_set_ieee802154_address(*original).has_value());
}
#endif

TEST_CASE("try_read_mac with base type succeeds", "[idfxx][hw_support][mac]") {
    auto r = try_read_mac(mac_type::base);
    TEST_ASSERT_TRUE(r.has_value());
}

#ifdef CONFIG_IDFXX_STD_FORMAT
static_assert(std::formattable<mac_address, char>);

TEST_CASE("mac_address formatter", "[idfxx][hw_support][mac]") {
    mac_address addr(0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF);
    auto s = std::format("{}", addr);
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", s.c_str());
}

static_assert(std::formattable<eui64_address, char>);

TEST_CASE("eui64_address formatter", "[idfxx][hw_support][mac]") {
    eui64_address addr({0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0xDD, 0xEE, 0x0F});
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:FF:FE:DD:EE:0F", std::format("{}", addr).c_str());
}
#endif // CONFIG_IDFXX_STD_FORMAT

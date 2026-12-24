// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx partition
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "idfxx/partition"
#include "unity.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <esp_flash.h>
#include <esp_partition.h>
#include <tuple>
#include <type_traits>
#include <utility>

using namespace idfxx;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// mmap_config defaults
static_assert(partition::mmap_config{}.memory == partition::mmap_memory::data);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
static_assert(partition::mmap_config{}.blocks_write == false);
#endif

// partition is not default constructible
static_assert(!std::is_default_constructible_v<partition>);

// partition is copyable (non-owning)
static_assert(std::is_copy_constructible_v<partition>);
static_assert(std::is_copy_assignable_v<partition>);

// partition is movable
static_assert(std::is_move_constructible_v<partition>);
static_assert(std::is_move_assignable_v<partition>);

// mmap_handle is default constructible
static_assert(std::is_default_constructible_v<partition::mmap_handle>);

// mmap_handle is move-only
static_assert(!std::is_copy_constructible_v<partition::mmap_handle>);
static_assert(!std::is_copy_assignable_v<partition::mmap_handle>);
static_assert(std::is_move_constructible_v<partition::mmap_handle>);
static_assert(std::is_move_assignable_v<partition::mmap_handle>);

// app_ota helper produces correct values
static_assert(app_ota(0) == partition::subtype::app_ota_0);
static_assert(app_ota(1) == partition::subtype::app_ota_1);
static_assert(app_ota(15) == partition::subtype::app_ota_15);
// The slot index is a uint8_t
static_assert(std::is_same_v<decltype(app_ota), enum partition::subtype(uint8_t)>);

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

TEST_CASE("partition find_all returns results", "[idfxx][partition]") {
    auto parts = partition::find_all();
    TEST_ASSERT_TRUE(parts.size() > 0);
}

TEST_CASE("partition find_all with type filter", "[idfxx][partition]") {
    auto app_parts = partition::find_all(partition::type::app);
    TEST_ASSERT_TRUE(app_parts.size() > 0);
    for (const auto& p : app_parts) {
        TEST_ASSERT_EQUAL(std::to_underlying(partition::type::app), std::to_underlying(p.type()));
    }
}

TEST_CASE("partition try_find ota_0 app", "[idfxx][partition]") {
    auto result = partition::try_find(partition::type::app, partition::subtype::app_ota_0);
    TEST_ASSERT_TRUE(result.has_value());

    auto& p = *result;
    TEST_ASSERT_NOT_NULL(p.idf_handle());
    TEST_ASSERT_EQUAL(std::to_underlying(partition::type::app), std::to_underlying(p.type()));
    TEST_ASSERT_EQUAL(std::to_underlying(partition::subtype::app_ota_0), std::to_underlying(p.subtype()));
    TEST_ASSERT_TRUE(p.size() > 0);
    TEST_ASSERT_TRUE(p.erase_size() > 0);
    TEST_ASSERT_FALSE(p.label().empty());
}

TEST_CASE("partition try_find nonexistent returns not_found", "[idfxx][partition]") {
    auto result = partition::try_find(partition::type::data, partition::subtype::any, "nonexistent_label_xyz");
    TEST_ASSERT_FALSE(result.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::not_found), result.error().value());
}

TEST_CASE("partition lookup with a label that is too long finds nothing", "[idfxx][partition]") {
    // A label of 16 characters, the maximum. The region before the partition table is not in any
    // partition. The test does not write to it.
    const esp_partition_t* external = nullptr;
    TEST_ASSERT_EQUAL(
        ESP_OK,
        esp_partition_register_external(
            esp_flash_default_chip,
            0x1000,
            0x1000,
            "sixteen_chars_ok",
            ESP_PARTITION_TYPE_DATA,
            ESP_PARTITION_SUBTYPE_DATA_UNDEFINED,
            &external
        )
    );
    auto exact = partition::try_find("sixteen_chars_ok");
    auto too_long = partition::try_find("sixteen_chars_ok_not");
    auto all_exact =
        partition::find_all(partition::type::data, partition::subtype::any, "sixteen_chars_ok");
    auto all_too_long =
        partition::find_all(partition::type::data, partition::subtype::any, "sixteen_chars_ok_not");
    TEST_ASSERT_EQUAL(ESP_OK, esp_partition_deregister_external(external));

    TEST_ASSERT_TRUE(exact.has_value());
    TEST_ASSERT_EQUAL(1, all_exact.size());
    TEST_ASSERT_FALSE(too_long.has_value());
    TEST_ASSERT_EQUAL(std::to_underlying(errc::not_found), too_long.error().value());
    TEST_ASSERT_TRUE(all_too_long.empty());
}

TEST_CASE("partition try_find by label", "[idfxx][partition]") {
    // The ota_0 app partition typically has a label
    auto all = partition::find_all(partition::type::app);
    TEST_ASSERT_TRUE(all.size() > 0);

    auto label = all[0].label();
    auto result = partition::try_find(label);
    TEST_ASSERT_TRUE(result.has_value());
    TEST_ASSERT_TRUE(result->label() == label);
}

TEST_CASE("partition copy semantics", "[idfxx][partition]") {
    auto result = partition::try_find(partition::type::app, partition::subtype::app_ota_0);
    TEST_ASSERT_TRUE(result.has_value());

    partition p1 = *result;
    partition p2 = p1;

    TEST_ASSERT_TRUE(p1 == p2);
    TEST_ASSERT_EQUAL(p1.idf_handle(), p2.idf_handle());
    TEST_ASSERT_TRUE(p1.label() == p2.label());
}

TEST_CASE("partition try_read on app partition", "[idfxx][partition]") {
    auto result = partition::try_find(partition::type::app, partition::subtype::app_ota_0);
    TEST_ASSERT_TRUE(result.has_value());

    // Read first 16 bytes
    uint8_t buf[16] = {};
    auto read_result = result->try_read(0, buf);
    TEST_ASSERT_TRUE(read_result.has_value());

    // At least some bytes should be non-zero (it's an app image)
    bool has_nonzero = false;
    for (auto b : buf) {
        if (b != 0) {
            has_nonzero = true;
            break;
        }
    }
    TEST_ASSERT_TRUE(has_nonzero);
}

TEST_CASE("partition try_read into std::byte buffer matches uint8_t read", "[idfxx][partition]") {
    auto result = partition::try_find(partition::type::app, partition::subtype::app_ota_0);
    TEST_ASSERT_TRUE(result.has_value());

    std::array<uint8_t, 16> expected{};
    TEST_ASSERT_TRUE(result->try_read(0, expected).has_value());

    std::array<std::byte, 16> buf{};
    TEST_ASSERT_TRUE(result->try_read(0, buf).has_value());
    TEST_ASSERT_EQUAL(0, std::memcmp(expected.data(), buf.data(), buf.size()));
}

TEST_CASE("partition try_read into pointer and length reads only that range", "[idfxx][partition]") {
    auto result = partition::try_find(partition::type::app, partition::subtype::app_ota_0);
    TEST_ASSERT_TRUE(result.has_value());

    std::array<uint8_t, 16> expected{};
    TEST_ASSERT_TRUE(result->try_read(0, expected).has_value());

    std::array<uint8_t, 16> buf{};
    buf.fill(0xA5);
    TEST_ASSERT_TRUE(result->try_read(4, {buf.data() + 4, 8}).has_value());
    for (size_t i = 0; i < buf.size(); ++i) {
        if (i >= 4 && i < 12) {
            TEST_ASSERT_EQUAL_HEX8(expected[i], buf[i]);
        } else {
            TEST_ASSERT_EQUAL_HEX8(0xA5, buf[i]);
        }
    }
}

TEST_CASE("partition try_read_raw on unencrypted partition matches try_read", "[idfxx][partition]") {
    auto result = partition::try_find(partition::type::data, partition::subtype::data_phy);
    TEST_ASSERT_TRUE(result.has_value());
    if (result->encrypted()) {
        TEST_IGNORE_MESSAGE("partition is encrypted");
    }

    std::array<std::byte, 32> expected{};
    TEST_ASSERT_TRUE(result->try_read(0, expected).has_value());

    std::array<std::byte, 32> raw{};
    TEST_ASSERT_TRUE(result->try_read_raw(0, raw).has_value());
    TEST_ASSERT_EQUAL(0, std::memcmp(expected.data(), raw.data(), raw.size()));
}

TEST_CASE("partition check_identity with same partition returns true", "[idfxx][partition][hw]") {
    auto result = partition::try_find(partition::type::app, partition::subtype::app_ota_0);
    TEST_ASSERT_TRUE(result.has_value());

    TEST_ASSERT_TRUE(result->check_identity(*result));
}

TEST_CASE("partition mmap_handle default is invalid", "[idfxx][partition]") {
    partition::mmap_handle handle;
    TEST_ASSERT_FALSE(static_cast<bool>(handle));
    TEST_ASSERT_NULL(handle.data());
    TEST_ASSERT_EQUAL(0, handle.size());
}

// The mmap tests map phy_init rather than ota_0. The running app executes from
// ota_0, and unmapping its first flash page also unmaps the app's own read-only data.

TEST_CASE("partition try_mmap with default config matches read", "[idfxx][partition]") {
    auto p = partition::try_find(partition::type::data, partition::subtype::data_phy);
    TEST_ASSERT_TRUE(p.has_value());

    constexpr size_t len = 256;
    uint8_t expected[len] = {};
    TEST_ASSERT_TRUE(p->try_read(0, expected).has_value());

    auto mapped = p->try_mmap(0, len);
    TEST_ASSERT_TRUE(mapped.has_value());
    TEST_ASSERT_TRUE(static_cast<bool>(*mapped));
    TEST_ASSERT_EQUAL(0, std::memcmp(expected, mapped->data(), len));
}

TEST_CASE("partition mmap_handle bytes covers the mapped region", "[idfxx][partition]") {
    auto p = partition::try_find(partition::type::data, partition::subtype::data_phy);
    TEST_ASSERT_TRUE(p.has_value());

    constexpr size_t len = 256;
    auto mapped = p->try_mmap(0, len);
    TEST_ASSERT_TRUE(mapped.has_value());
    auto bytes = mapped->bytes();
    TEST_ASSERT_EQUAL(mapped->size(), bytes.size());
    TEST_ASSERT_TRUE(bytes.data() == mapped->data());
}

TEST_CASE("partition try_mmap with designated memory", "[idfxx][partition]") {
    auto p = partition::try_find(partition::type::data, partition::subtype::data_phy);
    TEST_ASSERT_TRUE(p.has_value());

    constexpr size_t len = 256;
    uint8_t expected[len] = {};
    TEST_ASSERT_TRUE(p->try_read(0, expected).has_value());

    auto mapped = p->try_mmap(0, len, {.memory = partition::mmap_memory::data});
    TEST_ASSERT_TRUE(mapped.has_value());
    TEST_ASSERT_EQUAL(0, std::memcmp(expected, mapped->data(), len));
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
TEST_CASE("partition try_mmap with blocks_write matches read", "[idfxx][partition]") {
    auto p = partition::try_find(partition::type::data, partition::subtype::data_phy);
    TEST_ASSERT_TRUE(p.has_value());

    constexpr size_t len = 256;
    uint8_t expected[len] = {};
    TEST_ASSERT_TRUE(p->try_read(0, expected).has_value());

    auto mapped = p->try_mmap(0, len, {.blocks_write = true});
    TEST_ASSERT_TRUE(mapped.has_value());
    TEST_ASSERT_EQUAL(0, std::memcmp(expected, mapped->data(), len));
}
#endif

TEST_CASE("partition try_sha256 on ota_0 app", "[idfxx][partition][hw]") {
    auto result = partition::try_find(partition::type::app, partition::subtype::app_ota_0);
    TEST_ASSERT_TRUE(result.has_value());

    auto hash_result = result->try_sha256();
    TEST_ASSERT_TRUE(hash_result.has_value());

    // Hash should be non-zero for a valid app partition
    std::array<std::byte, 32>& hash = *hash_result;
    bool has_nonzero = false;
    for (auto b : hash) {
        if (b != std::byte{0}) {
            has_nonzero = true;
            break;
        }
    }
    TEST_ASSERT_TRUE(has_nonzero);
}

// =============================================================================
// Exception-based API tests
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS

TEST_CASE("partition find ota_0 app succeeds", "[idfxx][partition]") {
    auto p = partition::find(partition::type::app, partition::subtype::app_ota_0);
    TEST_ASSERT_EQUAL(std::to_underlying(partition::type::app), std::to_underlying(p.type()));
}

TEST_CASE("partition find by label succeeds", "[idfxx][partition]") {
    auto all = partition::find_all(partition::type::app);
    TEST_ASSERT_TRUE(all.size() > 0);

    auto p = partition::find(all[0].label());
    TEST_ASSERT_NOT_NULL(p.idf_handle());
}

TEST_CASE("partition find nonexistent throws", "[idfxx][partition]") {
    bool threw = false;
    try {
        std::ignore = partition::find(partition::type::data, partition::subtype::any, "nonexistent_xyz");
    } catch (const std::system_error& e) {
        threw = true;
        TEST_ASSERT_EQUAL(std::to_underlying(errc::not_found), e.code().value());
    }
    TEST_ASSERT_TRUE(threw);
}

TEST_CASE("partition read on ota_0 app", "[idfxx][partition]") {
    auto p = partition::find(partition::type::app, partition::subtype::app_ota_0);
    uint8_t buf[16] = {};
    p.read(0, buf);

    bool has_nonzero = false;
    for (auto b : buf) {
        if (b != 0) {
            has_nonzero = true;
            break;
        }
    }
    TEST_ASSERT_TRUE(has_nonzero);
}

TEST_CASE("partition mmap with default config and designated memory", "[idfxx][partition]") {
    auto p = partition::find(partition::type::data, partition::subtype::data_phy);

    constexpr size_t len = 256;
    uint8_t expected[len] = {};
    p.read(0, expected);

    auto a = p.mmap(0, len);
    TEST_ASSERT_EQUAL(0, std::memcmp(expected, a.data(), len));
    auto b = p.mmap(0, len, {.memory = partition::mmap_memory::data});
    TEST_ASSERT_EQUAL(0, std::memcmp(expected, b.data(), len));
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
TEST_CASE("partition mmap with blocks_write", "[idfxx][partition]") {
    auto p = partition::find(partition::type::data, partition::subtype::data_phy);

    constexpr size_t len = 256;
    uint8_t expected[len] = {};
    p.read(0, expected);

    auto mapped = p.mmap(0, len, {.blocks_write = true});
    TEST_ASSERT_EQUAL(0, std::memcmp(expected, mapped.data(), len));
}
#endif

// The deprecated memory-type overloads still work.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
TEST_CASE("partition deprecated mmap with memory overload", "[idfxx][partition]") {
    auto p = partition::find(partition::type::data, partition::subtype::data_phy);

    constexpr size_t len = 256;
    uint8_t expected[len] = {};
    p.read(0, expected);

    auto a = p.mmap(0, len, partition::mmap_memory::data);
    TEST_ASSERT_EQUAL(0, std::memcmp(expected, a.data(), len));
    auto b = p.try_mmap(0, len, partition::mmap_memory::data);
    TEST_ASSERT_TRUE(b.has_value());
    TEST_ASSERT_EQUAL(0, std::memcmp(expected, b->data(), len));
}
#pragma GCC diagnostic pop

#endif // CONFIG_COMPILER_CXX_EXCEPTIONS

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/hex>
#include <idfxx/mac>

#include <array>
#include <cstddef>
#include <cstdint>
#include <esp_mac.h>
#include <soc/soc_caps.h>
#include <utility>

// Verify mac_type values match ESP-IDF constants
static_assert(std::to_underlying(idfxx::mac_type::wifi_sta) == ESP_MAC_WIFI_STA);
static_assert(std::to_underlying(idfxx::mac_type::wifi_softap) == ESP_MAC_WIFI_SOFTAP);
static_assert(std::to_underlying(idfxx::mac_type::bt) == ESP_MAC_BT);
static_assert(std::to_underlying(idfxx::mac_type::ethernet) == ESP_MAC_ETH);
static_assert(std::to_underlying(idfxx::mac_type::base) == ESP_MAC_BASE);
static_assert(std::to_underlying(idfxx::mac_type::efuse_factory) == ESP_MAC_EFUSE_FACTORY);
static_assert(std::to_underlying(idfxx::mac_type::efuse_custom) == ESP_MAC_EFUSE_CUSTOM);

namespace idfxx {

namespace {

constexpr size_t mac48_size = 6;
constexpr size_t eui64_size = 8;

// True if ESP-IDF stores an address for the type that is not a MAC-48 address: the EUI-64 of the
// IEEE 802.15.4 interface or the 2-byte eFuse extension. ESP-IDF copies as many bytes as the type
// has, so such a type must not be used with a mac_address.
bool has_other_size(mac_type type) {
    const size_t size = esp_mac_addr_len_get(static_cast<esp_mac_type_t>(type));
    return size != 0 && size != mac48_size;
}

// Reads a MAC address with one of ESP-IDF's eFuse functions. On a chip with IEEE 802.15.4, they
// write an EUI-64, which is the MAC address with 2 bytes inserted after the third byte.
result<mac_address> read_efuse_mac(esp_err_t (*read)(uint8_t*)) {
    std::array<uint8_t, eui64_size> raw{};
    if (auto err = read(raw.data()); err != ESP_OK) {
        return error(err);
    }
#if SOC_IEEE802154_SUPPORTED
    return mac_address(raw[0], raw[1], raw[2], raw[5], raw[6], raw[7]);
#else
    return mac_address(raw[0], raw[1], raw[2], raw[3], raw[4], raw[5]);
#endif
}

} // namespace

std::string to_string(const mac_address& addr) {
    return to_string(hex(addr.bytes(), detail::mac_hex_options));
}

std::string to_string(const eui64_address& addr) {
    return to_string(hex(addr.bytes(), detail::mac_hex_options));
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
mac_address read_mac(mac_type type) {
    return unwrap(try_read_mac(type));
}

mac_address base_mac_address() {
    return unwrap(try_base_mac_address());
}

void set_base_mac_address(const mac_address& addr) {
    unwrap(try_set_base_mac_address(addr));
}

void set_interface_mac_address(const mac_address& addr, mac_type type) {
    unwrap(try_set_interface_mac_address(addr, type));
}

#if SOC_IEEE802154_SUPPORTED
eui64_address ieee802154_address() {
    return unwrap(try_ieee802154_address());
}

void set_ieee802154_address(const eui64_address& addr) {
    unwrap(try_set_ieee802154_address(addr));
}
#endif
#endif

result<mac_address> try_read_mac(mac_type type) {
    if (has_other_size(type)) {
        return error(errc::invalid_arg);
    }
    if (type == mac_type::efuse_custom) {
        // esp_read_mac() reports a custom MAC that is not programmed as an unsupported type.
        return try_custom_mac();
    }
    mac_address addr;
    auto err = esp_read_mac(addr.data(), static_cast<esp_mac_type_t>(type));
    if (err) {
        return error(err);
    }
    return addr;
}

result<mac_address> try_base_mac_address() {
    mac_address addr;
    auto err = esp_base_mac_addr_get(addr.data());
    if (err) {
        return error(err);
    }
    return addr;
}

result<void> try_set_base_mac_address(const mac_address& addr) {
    return wrap(esp_base_mac_addr_set(addr.data()));
}

result<void> try_set_interface_mac_address(const mac_address& addr, mac_type type) {
    if (has_other_size(type)) {
        return error(errc::invalid_arg);
    }
    return wrap(esp_iface_mac_addr_set(addr.data(), static_cast<esp_mac_type_t>(type)));
}

#if SOC_IEEE802154_SUPPORTED
result<eui64_address> try_ieee802154_address() {
    eui64_address addr;
    if (auto err = esp_read_mac(addr.data(), ESP_MAC_IEEE802154); err != ESP_OK) {
        return error(err);
    }
    return addr;
}

result<void> try_set_ieee802154_address(const eui64_address& addr) {
    return wrap(esp_iface_mac_addr_set(addr.data(), ESP_MAC_IEEE802154));
}
#endif

result<mac_address> try_default_mac() {
    return read_efuse_mac(&esp_efuse_mac_get_default);
}

result<mac_address> try_custom_mac() {
    auto mac = read_efuse_mac(&esp_efuse_mac_get_custom);
    if (!mac && mac.error() == errc::invalid_version) {
        // The ESP32 reports a custom MAC that is not programmed in this way.
        return error(errc::invalid_mac);
    }
    return mac;
}

result<mac_address> try_derive_local_mac(const mac_address& universal_mac) {
    mac_address local;
    auto err = esp_derive_local_mac(local.data(), universal_mac.data());
    if (err) {
        return error(err);
    }
    return local;
}

} // namespace idfxx

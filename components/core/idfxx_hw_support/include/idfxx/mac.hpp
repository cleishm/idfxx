// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/mac>
 * @file mac.hpp
 * @brief MAC address types and operations.
 *
 * @addtogroup idfxx_hw_support
 * @{
 * @defgroup idfxx_hw_support_mac MAC Addresses
 * @ingroup idfxx_hw_support
 * @brief MAC address value type, reading, and configuration.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/error>
#include <idfxx/hex>

#include <array>
#include <cstdint>
#include <esp_mac.h>
#include <soc/soc_caps.h>
#include <string>

namespace idfxx {

/**
 * @headerfile <idfxx/mac>
 * @brief Identifies which network interface a MAC address belongs to.
 */
enum class mac_type : int {
    /// Wi-Fi station interface.
    wifi_sta = 0,
    /// Wi-Fi soft-AP interface.
    wifi_softap = 1,
    /// Bluetooth interface.
    bt = 2,
    /// Ethernet interface.
    ethernet = 3,
#if SOC_IEEE802154_SUPPORTED || defined(__DOXYGEN__)
    /// IEEE 802.15.4 interface. Its address is not a MAC-48 address, so every function that takes a
    /// `mac_type` rejects this value.
    /// @deprecated Use `try_ieee802154_address()` and `try_set_ieee802154_address()`.
    ieee802154 [[deprecated("use try_ieee802154_address")]] = 4,
#endif
    /// Base MAC address.
    base = 5,
    /// Factory MAC stored in eFuse.
    efuse_factory = 6,
    /// Custom MAC stored in eFuse.
    efuse_custom = 7,
#if SOC_IEEE802154_SUPPORTED || defined(__DOXYGEN__)
    /// The 2 bytes in eFuse that extend a MAC address to an EUI-64. They are not a MAC-48 address,
    /// so every function that takes a `mac_type` rejects this value.
    /// @deprecated Use `try_ieee802154_address()`.
    efuse_ext [[deprecated("use try_ieee802154_address")]] = 8,
#endif
};

/**
 * @headerfile <idfxx/mac>
 * @brief A MAC-48 (6-byte) hardware address.
 *
 * Fixed-size value type for storing and comparing MAC addresses. With `CONFIG_IDFXX_STD_FORMAT`
 * enabled, `std::format` renders the same text as `idfxx::to_string` and accepts the standard
 * fill, alignment and width options (for example `{:>20}`).
 *
 * @code
 * auto mac = idfxx::base_mac_address();
 * auto s = idfxx::to_string(mac);          // "AA:BB:CC:DD:EE:FF"
 * auto t = std::format("[{:>19}]", mac);   // "[  AA:BB:CC:DD:EE:FF]"
 * @endcode
 */
class mac_address {
public:
    /**
     * @brief Constructs a zero-initialized MAC address (00:00:00:00:00:00).
     */
    constexpr mac_address() noexcept = default;

    /**
     * @brief Constructs a MAC address from a byte array.
     *
     * @param bytes The 6-byte MAC address.
     */
    constexpr explicit mac_address(std::array<uint8_t, 6> bytes) noexcept
        : _bytes(bytes) {}

    /**
     * @brief Constructs a MAC address from individual bytes.
     *
     * @param b0 First byte (most significant).
     * @param b1 Second byte.
     * @param b2 Third byte.
     * @param b3 Fourth byte.
     * @param b4 Fifth byte.
     * @param b5 Sixth byte (least significant).
     */
    constexpr mac_address(
        uint8_t b0,
        uint8_t b1,
        uint8_t b2,
        uint8_t b3,
        uint8_t b4,
        uint8_t b5
    ) noexcept
        : _bytes{b0, b1, b2, b3, b4, b5} {}

    /**
     * @brief Returns a reference to the underlying byte array.
     *
     * @return The 6-byte array.
     */
    [[nodiscard]] constexpr const std::array<uint8_t, 6>& bytes() const noexcept { return _bytes; }

    /**
     * @brief Returns a pointer to the raw byte data.
     *
     * @return Pointer to the first byte.
     */
    [[nodiscard]] constexpr const uint8_t* data() const noexcept { return _bytes.data(); }

    /**
     * @brief Returns a mutable pointer to the raw byte data.
     *
     * @return Pointer to the first byte.
     */
    [[nodiscard]] constexpr uint8_t* data() noexcept { return _bytes.data(); }

    /**
     * @brief Accesses a byte by index.
     *
     * @param i Byte index (0-5).
     * @return The byte at the given index.
     */
    [[nodiscard]] constexpr uint8_t operator[](std::size_t i) const noexcept { return _bytes[i]; }

    /**
     * @brief Equality comparison.
     *
     * @return True if both MAC addresses have the same bytes.
     */
    [[nodiscard]] constexpr bool operator==(const mac_address&) const noexcept = default;

private:
    std::array<uint8_t, 6> _bytes{};
};

/**
 * @headerfile <idfxx/mac>
 * @brief An EUI-64 (8-byte) hardware address.
 *
 * IEEE 802.15.4 interfaces use this type of address. With `CONFIG_IDFXX_STD_FORMAT` enabled,
 * `std::format` renders the same text as `idfxx::to_string` and accepts the standard fill,
 * alignment and width options (for example `{:>30}`).
 *
 * @code
 * auto addr = idfxx::ieee802154_address();
 * auto s = idfxx::to_string(addr);         // "AA:BB:CC:FF:FE:DD:EE:FF"
 * @endcode
 */
class eui64_address {
public:
    /**
     * @brief Constructs a zero-initialized address (00:00:00:00:00:00:00:00).
     */
    constexpr eui64_address() noexcept = default;

    /**
     * @brief Constructs an address from a byte array.
     *
     * @param bytes The 8-byte address, most significant byte first.
     */
    constexpr explicit eui64_address(std::array<uint8_t, 8> bytes) noexcept
        : _bytes(bytes) {}

    /**
     * @brief Returns a reference to the underlying byte array.
     *
     * @return The 8-byte array.
     */
    [[nodiscard]] constexpr const std::array<uint8_t, 8>& bytes() const noexcept { return _bytes; }

    /**
     * @brief Returns a pointer to the raw byte data.
     *
     * @return Pointer to the first byte.
     */
    [[nodiscard]] constexpr const uint8_t* data() const noexcept { return _bytes.data(); }

    /**
     * @brief Returns a mutable pointer to the raw byte data.
     *
     * @return Pointer to the first byte.
     */
    [[nodiscard]] constexpr uint8_t* data() noexcept { return _bytes.data(); }

    /**
     * @brief Accesses a byte by index.
     *
     * @param i Byte index (0-7).
     * @return The byte at the given index.
     */
    [[nodiscard]] constexpr uint8_t operator[](std::size_t i) const noexcept { return _bytes[i]; }

    /**
     * @brief Equality comparison.
     *
     * @return True if both addresses have the same bytes.
     */
    [[nodiscard]] constexpr bool operator==(const eui64_address&) const noexcept = default;

private:
    std::array<uint8_t, 8> _bytes{};
};

/**
 * @brief Returns a colon-separated string representation of a MAC address.
 *
 * @param addr The MAC address to convert.
 * @return A string in "AA:BB:CC:DD:EE:FF" format.
 */
[[nodiscard]] std::string to_string(const mac_address& addr);

/**
 * @brief Returns a colon-separated string representation of an EUI-64 address.
 *
 * @param addr The address to convert.
 * @return A string in "AA:BB:CC:DD:EE:FF:00:11" format.
 */
[[nodiscard]] std::string to_string(const eui64_address& addr);

/// @cond INTERNAL
namespace detail {
// How a hardware address renders as text, shared by to_string and the formatters.
inline constexpr hex_options mac_hex_options{.separator = ":", .letter_case = hex_case::upper};
} // namespace detail
/// @endcond

// =============================================================================
// MAC address reading
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @brief Reads the MAC address for a specific interface.
 *
 * @param type The interface type to read.
 *
 * @return The MAC address.
 *
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error on failure.
 */
[[nodiscard]] mac_address read_mac(mac_type type);

/**
 * @brief Returns the base MAC address.
 *
 * The base MAC address is used to derive per-interface MAC addresses.
 *
 * @return The base MAC address.
 *
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error on failure.
 */
[[nodiscard]] mac_address base_mac_address();
#endif

/**
 * @brief Reads the MAC address for a specific interface.
 *
 * @param type The interface type to read.
 *
 * @return The MAC address, or an error.
 * @retval idfxx::errc::invalid_arg if the type does not have a MAC-48 address.
 * @retval idfxx::errc::not_supported if the chip does not have the interface.
 * @retval idfxx::errc::invalid_mac if the type is `mac_type::efuse_custom` and no custom MAC has
 *         been programmed.
 */
[[nodiscard]] result<mac_address> try_read_mac(mac_type type);

/**
 * @brief Returns the base MAC address.
 *
 * The base MAC address is used to derive per-interface MAC addresses.
 *
 * @return The base MAC address, or an error.
 */
[[nodiscard]] result<mac_address> try_base_mac_address();

// =============================================================================
// MAC address configuration
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @brief Sets the base MAC address.
 *
 * The base MAC address is used to derive per-interface MAC addresses.
 * This overrides the factory-programmed address until the next reboot.
 *
 * Call this before any interface address is read and before any network interface is initialized.
 * The address of an interface is derived the first time that it is needed, and is then kept. A
 * later change of the base MAC address does not change it.
 *
 * @param addr The new base MAC address.
 *
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error on failure.
 */
void set_base_mac_address(const mac_address& addr);

/**
 * @brief Sets the MAC address for a specific interface.
 *
 * @param addr The MAC address to set.
 * @param type The interface type.
 *
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error on failure.
 */
void set_interface_mac_address(const mac_address& addr, mac_type type);
#endif

/**
 * @brief Sets the base MAC address.
 *
 * The base MAC address is used to derive per-interface MAC addresses.
 * This overrides the factory-programmed address until the next reboot.
 *
 * Call this before any interface address is read and before any network interface is initialized.
 * The address of an interface is derived the first time that it is needed, and is then kept. A
 * later change of the base MAC address does not change it.
 *
 * @param addr The new base MAC address.
 *
 * @return Success, or an error.
 * @retval idfxx::errc::invalid_arg if the address is a multicast address.
 */
[[nodiscard]] result<void> try_set_base_mac_address(const mac_address& addr);

/**
 * @brief Sets the MAC address for a specific interface.
 *
 * @param addr The MAC address to set.
 * @param type The interface type.
 *
 * @return Success, or an error.
 * @retval idfxx::errc::invalid_arg if the type does not have a MAC-48 address or is an eFuse type,
 *         or if the type is `mac_type::base` and the address is a multicast address.
 * @retval idfxx::errc::not_supported if the chip does not have the interface.
 */
[[nodiscard]] result<void> try_set_interface_mac_address(const mac_address& addr, mac_type type);

// =============================================================================
// IEEE 802.15.4 address
// =============================================================================

#if SOC_IEEE802154_SUPPORTED || defined(__DOXYGEN__)
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
/**
 * @brief Returns the address of the IEEE 802.15.4 interface.
 *
 * Unless another address was set, it is derived from the base MAC address the first time that it is
 * read.
 *
 * @return The EUI-64 address.
 *
 * @note Only available on chips with IEEE 802.15.4.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error on failure.
 */
[[nodiscard]] eui64_address ieee802154_address();

/**
 * @brief Sets the address of the IEEE 802.15.4 interface.
 *
 * Call this before the interface is initialized. The address is used until the next reboot.
 *
 * @param addr The new EUI-64 address.
 *
 * @note Only available on chips with IEEE 802.15.4.
 * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
 * @throws std::system_error on failure.
 */
void set_ieee802154_address(const eui64_address& addr);
#endif

/**
 * @brief Returns the address of the IEEE 802.15.4 interface.
 *
 * Unless another address was set, it is derived from the base MAC address the first time that it is
 * read.
 *
 * @return The EUI-64 address, or an error.
 *
 * @note Only available on chips with IEEE 802.15.4.
 */
[[nodiscard]] result<eui64_address> try_ieee802154_address();

/**
 * @brief Sets the address of the IEEE 802.15.4 interface.
 *
 * Call this before the interface is initialized. The address is used until the next reboot.
 *
 * @param addr The new EUI-64 address.
 *
 * @return Success, or an error.
 *
 * @note Only available on chips with IEEE 802.15.4.
 */
[[nodiscard]] result<void> try_set_ieee802154_address(const eui64_address& addr);
#endif

// =============================================================================
// eFuse MAC helpers
// =============================================================================

/**
 * @brief Returns the factory MAC address from eFuse.
 *
 * @return The factory MAC address, or an error.
 * @retval idfxx::errc::invalid_crc if the stored address is damaged. Only the ESP32 checks this.
 */
[[nodiscard]] result<mac_address> try_default_mac();

/**
 * @brief Returns the custom MAC address from eFuse.
 *
 * @return The custom MAC address, or an error.
 * @retval idfxx::errc::invalid_mac if no custom MAC has been programmed.
 * @retval idfxx::errc::invalid_crc if the stored address is damaged. Only the ESP32 checks this.
 */
[[nodiscard]] result<mac_address> try_custom_mac();

/**
 * @brief Derives a local MAC address from a universal MAC address.
 *
 * Sets the U/L bit (0x02) of the first byte, which marks the address as locally administered. If
 * the bit is already set, inverts bit 0x04 of the first byte instead, so that the result always
 * differs from the given address. The other bytes do not change.
 *
 * @param universal_mac The universal MAC address to derive from.
 *
 * @return The derived local MAC address, or an error.
 */
[[nodiscard]] result<mac_address> try_derive_local_mac(const mac_address& universal_mac);

} // namespace idfxx

/** @} */ // end of idfxx_hw_support_mac
/** @} */ // end of idfxx_hw_support

#ifdef CONFIG_IDFXX_STD_FORMAT
/** @cond INTERNAL */
#include <format>
namespace std {
// Composes std::formatter<idfxx::hex>, so the fill, align and width spec work.
template<>
struct formatter<idfxx::mac_address> {
    std::formatter<idfxx::hex> _underlying;

    constexpr auto parse(format_parse_context& ctx) { return _underlying.parse(ctx); }

    template<typename FormatContext>
    auto format(const idfxx::mac_address& addr, FormatContext& ctx) const {
        return _underlying.format(idfxx::hex(addr.bytes(), idfxx::detail::mac_hex_options), ctx);
    }
};

// Composes std::formatter<idfxx::hex>, so the fill, align and width spec work.
template<>
struct formatter<idfxx::eui64_address> {
    std::formatter<idfxx::hex> _underlying;

    constexpr auto parse(format_parse_context& ctx) { return _underlying.parse(ctx); }

    template<typename FormatContext>
    auto format(const idfxx::eui64_address& addr, FormatContext& ctx) const {
        return _underlying.format(idfxx::hex(addr.bytes(), idfxx::detail::mac_hex_options), ctx);
    }
};
} // namespace std
/** @endcond */
#endif // CONFIG_IDFXX_STD_FORMAT

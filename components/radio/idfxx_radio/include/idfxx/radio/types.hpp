// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/radio/types>
 * @file types.hpp
 * @brief Chip-agnostic LoRa modulation and packet types.
 * @ingroup idfxx_radio
 */

#include "sdkconfig.h"

#include <idfxx/required>

#include <chrono>
#include <cstdint>
#include <optional>
#include <quanta/decibel>
#include <quanta/frequency>
#include <string>
#include <utility>

/**
 * @headerfile <idfxx/radio/types>
 * @brief LoRa radio types and driver classes.
 */
namespace idfxx::radio {

/**
 * @headerfile <idfxx/radio/types>
 * @brief Top-level radio operating mode.
 *
 * Drivers expose the high-level mode that their chip is in. Chip-specific
 * sub-modes (e.g. SX126x's `stdby_rc` vs `stdby_xosc`) are internal to each
 * driver.
 */
enum class chip_mode : uint8_t {
    sleep, ///< Sleep / low-power state.
    stdby, ///< Standby (radio off, registers active).
    tx,    ///< Transmitting.
    rx,    ///< Receiving.
    cad,   ///< Channel-activity detection.
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief How far the reception of an arriving packet has progressed.
 *
 * @ref lora_transceiver::reception_state returns this value. A packet passes through the
 * stages in order: `preamble`, then `header`, then back to `none` when it ends. A packet with a
 * fixed-length header (@ref header_type::fixed) has no header stage, so it goes from `preamble`
 * to `none`.
 */
enum class reception : uint8_t {
    none,     ///< No packet is arriving.
    preamble, ///< The radio detected a preamble and no valid header yet.
    header,   ///< The radio received a valid header and the payload is arriving.
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief LoRa spreading factor.
 *
 * Values are the LoRa spec spreading-factor numbers. Each driver maps these
 * to its chip's register encoding.
 */
enum class spreading_factor : uint8_t {
    sf5 = 5,
    sf6 = 6,
    sf7 = 7,
    sf8 = 8,
    sf9 = 9,
    sf10 = 10,
    sf11 = 11,
    sf12 = 12,
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief LoRa channel bandwidth.
 *
 * Named by the bandwidth in kHz (with underscores for fractional values, so
 * `bw_7_8` is 7.8 kHz). Drivers translate these to chip-specific register
 * values.
 */
enum class bandwidth : uint8_t {
    bw_7_8,   ///< 7.8 kHz
    bw_10_4,  ///< 10.4 kHz
    bw_15_6,  ///< 15.6 kHz
    bw_20_8,  ///< 20.8 kHz
    bw_31_25, ///< 31.25 kHz
    bw_41_7,  ///< 41.7 kHz
    bw_62_5,  ///< 62.5 kHz
    bw_125,   ///< 125 kHz
    bw_250,   ///< 250 kHz
    bw_500,   ///< 500 kHz
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief LoRa forward-error-correction coding rate.
 *
 * The underlying value is the denominator of the 4/N rate (e.g.
 * `cr_4_8` = 8 = "4/8 coding rate").
 */
enum class coding_rate : uint8_t {
    cr_4_5 = 5, ///< 4/5
    cr_4_6 = 6, ///< 4/6
    cr_4_7 = 7, ///< 4/7
    cr_4_8 = 8, ///< 4/8
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief LoRa network selection.
 *
 * Selects the sync word that senders and receivers must share to receive each
 * other's packets.
 * Drivers map each value to their chip's native sync-word encoding.
 */
enum class lora_network : uint8_t {
    private_network, ///< Private / ad-hoc point-to-point links.
    public_network,  ///< Public LoRaWAN networks.
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief LoRa packet header mode.
 */
enum class header_type : uint8_t {
    variable, ///< Explicit (variable-length) header.
    fixed,    ///< Implicit (fixed-length) header.
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief Power-amplifier ramp-time bucket.
 *
 * Drivers map each value to the closest supported chip option.
 */
enum class ramp_time : uint8_t {
    us_10,   ///< ~10 µs ramp-up.
    us_40,   ///< ~40 µs ramp-up.
    us_200,  ///< ~200 µs ramp-up.
    us_800,  ///< ~800 µs ramp-up.
    us_3400, ///< ~3.4 ms ramp-up.
};

/// @cond INTERNAL
namespace detail {

/// Channel bandwidth in units of 1/6 Hz. Every LoRa bandwidth is 125 kHz
/// divided by 2^n or by 3·2^n, so this unit makes each exact value an
/// integer. For example, `bw_41_7` is 125/3 kHz, not 41.7 kHz.
[[nodiscard]] constexpr uint64_t channel_bandwidth_sixth_hz(bandwidth bw) noexcept {
    switch (bw) {
    case bandwidth::bw_7_8:
        return 46'875; // 125/16 kHz
    case bandwidth::bw_10_4:
        return 62'500; // 125/12 kHz
    case bandwidth::bw_15_6:
        return 93'750; // 125/8 kHz
    case bandwidth::bw_20_8:
        return 125'000; // 125/6 kHz
    case bandwidth::bw_31_25:
        return 187'500; // 125/4 kHz
    case bandwidth::bw_41_7:
        return 250'000; // 125/3 kHz
    case bandwidth::bw_62_5:
        return 375'000; // 125/2 kHz
    case bandwidth::bw_125:
        return 750'000;
    case bandwidth::bw_250:
        return 1'500'000;
    case bandwidth::bw_500:
        return 3'000'000;
    }
    return 750'000; // safe default = 125 kHz
}

} // namespace detail
/// @endcond

/**
 * @headerfile <idfxx/radio/types>
 * @brief LoRa modulation parameters.
 */
struct lora_modulation {
    /// Spreading factor.
    spreading_factor sf = spreading_factor::sf7;
    /// Channel bandwidth.
    bandwidth bw = bandwidth::bw_125;
    /// Forward-error-correction coding rate.
    coding_rate cr = coding_rate::cr_4_5;
    /// Low-data-rate optimization: `true` is on, `false` is off, and
    /// `std::nullopt` is automatic. The automatic setting is on when a symbol
    /// takes 16.38 ms or longer. For example, it is on for SF11 and SF12 at
    /// 125 kHz, and for SF12 at 250 kHz.
    ///
    /// Both ends of a link must use the same setting. Set an explicit value when
    /// the other end does not use the setting that the automatic one selects.
    /// @ref is_low_data_rate_optimized returns the setting in effect.
    std::optional<bool> low_data_rate_optimize = std::nullopt;

    /**
     * @brief Returns whether low-data-rate optimization is in effect.
     *
     * Returns the value of @ref low_data_rate_optimize when it has one.
     * Otherwise, it returns the automatic setting for the spreading factor and
     * the bandwidth.
     *
     * @return true if low-data-rate optimization is on.
     */
    [[nodiscard]] constexpr bool is_low_data_rate_optimized() const noexcept {
        // A symbol lasts 2^SF / BW. With the bandwidth in 1/6 Hz, the time in µs
        // is 2^SF · 6e6 / BW.
        constexpr uint64_t threshold_us = 16'380;
        return low_data_rate_optimize.value_or(
            (uint64_t{1} << std::to_underlying(sf)) * 6'000'000 >=
            threshold_us * detail::channel_bandwidth_sixth_hz(bw)
        );
    }

    /**
     * @brief Compares two modulation-parameter sets for equality.
     *
     * An automatic @ref low_data_rate_optimize is not equal to an explicit value,
     * even when both have the same effect.
     */
    [[nodiscard]] constexpr bool operator==(const lora_modulation&) const noexcept = default;
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief LoRa packet framing parameters.
 */
struct lora_packet_params {
    /// Preamble length in symbols. SF5 and SF6 need a preamble of at least 12
    /// symbols.
    uint16_t preamble_length = 8;
    /// Header mode (variable or fixed).
    header_type header = header_type::variable;
    /// Payload length for reception, in bytes. With a fixed-length header, it is
    /// the length of every packet that the radio receives. With a variable-length
    /// header, it is the longest payload that the receiver accepts. A transmitted
    /// packet has the length of its own payload.
    uint8_t payload_length = 0xFF;
    /// Enable CRC.
    bool crc_on = true;
    /// Invert I/Q (for downlink / gateway use).
    bool invert_iq = false;

    /**
     * @brief Compares two packet-framing-parameter sets for equality.
     */
    [[nodiscard]] constexpr bool operator==(const lora_packet_params&) const noexcept = default;
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief Complete LoRa link configuration.
 *
 * Bundles the settings that both ends of a link must agree on (frequency,
 * modulation, packet framing, and network) and this end's transmit power.
 * A single `lora_transceiver::configure` call applies them all.
 */
struct lora_link {
    idfxx::required<quanta::frequency::hertz> frequency; ///< RF carrier frequency.
    quanta::electro::dbm output_power{14};               ///< Transmit output power.
    ramp_time ramp = ramp_time::us_200;                  ///< Output-power ramp-up time.
    lora_modulation modulation{};                        ///< Modulation parameters.
    lora_packet_params packet_params{};                  ///< Packet framing parameters.
    lora_network network = lora_network::public_network; ///< Network (sync word) selection.

    /**
     * @brief Compares two link configurations for equality.
     */
    [[nodiscard]] constexpr bool operator==(const lora_link&) const noexcept = default;
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief Listen/sleep windows for duty-cycled receive.
 *
 * Describes one period of a duty-cycled receive: the radio listens for
 * @ref rx_period, sleeps for @ref sleep_period, and repeats until a packet
 * arrives or the mode is changed. Pass to `lora_transceiver::start_listening`, either
 * built directly or computed from the modulation with @ref rx_duty_cycle_for
 * (`<idfxx/radio/duty_cycle>`).
 */
struct rx_duty_cycle {
    std::chrono::microseconds rx_period;    ///< Time to listen in each cycle.
    std::chrono::microseconds sleep_period; ///< Time without reception in each cycle.

    /**
     * @brief Compares two listen/sleep window pairs for equality.
     */
    [[nodiscard]] constexpr bool operator==(const rx_duty_cycle&) const noexcept = default;
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief Information about a received packet.
 */
struct rx_info {
    /// Number of bytes received into the caller's buffer.
    uint8_t length = 0;
    /// Received-signal-strength indicator.
    quanta::electro::centi_dbm rssi{};
    /// Signal-to-noise ratio.
    quanta::electro::centidecibels snr{};
    /**
     * @brief Time at which the packet ended, as `std::chrono::steady_clock` reads it.
     *
     * The driver records the time when its interrupt handler runs for the interrupt that the
     * radio raises at the end of the packet. The time does not include the delays of the driver's
     * task or of the event loop. It is later than the end of the packet by the interrupt latency.
     * It is later by more when the handler is delayed, for example by a flash write or by a wake
     * from light sleep.
     *
     * The value is empty when the driver cannot tell when the packet ended. For example:
     * - The driver found the packet without an interrupt for its end.
     * - The packet arrived before the current boot (`std::chrono::steady_clock` restarts at
     *   every boot).
     */
    std::optional<std::chrono::steady_clock::time_point> received_at{};

    /**
     * @brief Compares two received-packet descriptions for equality.
     */
    [[nodiscard]] constexpr bool operator==(const rx_info&) const noexcept = default;
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief Result of a channel-activity-detection operation.
 */
struct cad_info {
    bool detected = false; ///< true if LoRa activity was detected on the channel.

    /**
     * @brief Compares two channel-scan results for equality.
     */
    [[nodiscard]] constexpr bool operator==(const cad_info&) const noexcept = default;
};

/**
 * @headerfile <idfxx/radio/types>
 * @brief Detailed status for the most recent packet.
 */
struct packet_status {
    quanta::electro::centi_dbm rssi{};    ///< RSSI of the received packet.
    quanta::electro::centidecibels snr{}; ///< Signal-to-noise ratio.

    /**
     * @brief Compares two packet-status records for equality.
     */
    [[nodiscard]] constexpr bool operator==(const packet_status&) const noexcept = default;
};

} // namespace idfxx::radio

namespace idfxx {

/**
 * @headerfile <idfxx/radio/types>
 * @brief Returns a string representation of a radio operating mode.
 *
 * @param m The chip mode to convert.
 * @return The enumerator name (e.g. "stdby"), or "unknown(N)" for unrecognized values.
 */
[[nodiscard]] inline std::string to_string(radio::chip_mode m) {
    switch (m) {
    case radio::chip_mode::sleep:
        return "sleep";
    case radio::chip_mode::stdby:
        return "stdby";
    case radio::chip_mode::tx:
        return "tx";
    case radio::chip_mode::rx:
        return "rx";
    case radio::chip_mode::cad:
        return "cad";
    default:
        return "unknown(" + std::to_string(std::to_underlying(m)) + ')';
    }
}

/**
 * @headerfile <idfxx/radio/types>
 * @brief Returns a string representation of a reception stage.
 *
 * @param r The reception stage to convert.
 * @return The enumerator name (e.g. "preamble"), or "unknown(N)" for unrecognized values.
 */
[[nodiscard]] inline std::string to_string(radio::reception r) {
    switch (r) {
    case radio::reception::none:
        return "none";
    case radio::reception::preamble:
        return "preamble";
    case radio::reception::header:
        return "header";
    default:
        return "unknown(" + std::to_string(std::to_underlying(r)) + ')';
    }
}

} // namespace idfxx

#ifdef CONFIG_IDFXX_STD_FORMAT
/** @cond INTERNAL */
#include <algorithm>
#include <format>
namespace std {
template<>
struct formatter<idfxx::radio::chip_mode> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::radio::chip_mode v, FormatContext& ctx) const {
        auto s = idfxx::to_string(v);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};

template<>
struct formatter<idfxx::radio::reception> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::radio::reception v, FormatContext& ctx) const {
        auto s = idfxx::to_string(v);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
} // namespace std
/** @endcond */
#endif // CONFIG_IDFXX_STD_FORMAT

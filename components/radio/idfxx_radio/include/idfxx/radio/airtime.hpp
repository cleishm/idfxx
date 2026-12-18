// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/radio/airtime>
 * @file airtime.hpp
 * @brief LoRa time-on-air (air-time) calculation.
 * @ingroup idfxx_radio
 *
 * A pure, side-effect-free helper that computes how long a LoRa packet of a
 * given length will occupy the channel for a set of modulation and framing
 * parameters. It needs no chip and performs no I/O, so it is `constexpr`. It
 * can size transmit timeouts, schedule duty cycles, or provide input to
 * listen-before-talk logic without accessing hardware.
 */

#include <idfxx/radio/types.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace idfxx::radio {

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

// Every size_t length gives the correct air time, with no overflow, because size_t has 32 bits.
// The longest packet takes about 3.6e15 µs: SIZE_MAX bytes at SF12, BW 7.8 kHz, CR 4/8 and
// low-data-rate optimization, with a CRC, an explicit header and a 65535-symbol preamble.
static_assert(SIZE_MAX <= UINT32_MAX, "the air-time arithmetic requires a 32-bit size_t");

/// Number of LoRa symbols that carry the payload. This is the `8 + ...` term of
/// the Semtech air-time equation. Inputs map to the standard symbols: PL = payload
/// bytes, IH = implicit (fixed) header, CRC = CRC enabled, DE = low-data-rate
/// optimization, CR = coding-rate index 1..4 (cr_4_5..cr_4_8).
///
/// Exact for SF7–SF12. SF5/SF6 reuse the SF7–SF12 coefficients and are
/// therefore approximate (see @ref time_on_air).
///
/// The arithmetic is in int64_t. For SIZE_MAX bytes the numerator is at most
/// about 3.4e10 and the result at most about 2.3e10 symbols.
[[nodiscard]] constexpr uint64_t payload_symbols(
    spreading_factor sf,
    coding_rate cr,
    header_type header,
    bool crc_on,
    bool low_data_rate_optimize,
    size_t payload_length
) noexcept {
    const int64_t sf_n = std::to_underlying(sf);
    const int64_t cr_n = static_cast<int64_t>(std::to_underlying(cr)) - 4; // 1..4
    const int64_t crc = crc_on ? 1 : 0;
    const int64_t ih = (header == header_type::fixed) ? 1 : 0; // implicit header
    const int64_t de = low_data_rate_optimize ? 1 : 0;
    const int64_t pl = static_cast<int64_t>(payload_length);

    // numerator = 8·PL − 4·SF + 28 + 16·CRC − 20·IH. Clamping it to zero here is
    // equivalent to the classic `max(ceil(...)·(CR+4), 0)`: a non-positive
    // numerator contributes no extra symbols beyond the fixed eight.
    int64_t numerator = 8 * pl - 4 * sf_n + 28 + 16 * crc - 20 * ih;
    if (numerator < 0) {
        numerator = 0;
    }
    // At least 12, because the spreading factor is at least 5.
    const int64_t denominator = 4 * (sf_n - 2 * de);
    // ceil of a non-negative ratio
    const int64_t ceil_term = (numerator + denominator - 1) / denominator;
    return static_cast<uint64_t>(8 + ceil_term * (cr_n + 4));
}

/// Symbols that every packet sends after its preamble and before its header,
/// times 4: the 2 symbols of sync word and the 2.25 symbols of start of frame.
inline constexpr uint64_t sync_and_sfd_symbols_x4 = 17;

/// Symbols of the header block, which carries a variable-length header.
inline constexpr uint64_t header_block_symbols = 8;

/// How symbols_duration() rounds to a whole microsecond.
enum class rounding { nearest, down, up };

/// Returns the time of `symbols_x4` / 4 symbols at the modulation `mod`. A
/// symbol lasts 2^SF / BW. With the bandwidth in 1/6 Hz, the time in µs is
/// `symbols_x4 · 2^SF · 6e6 / (4 · BW)`, which is exact integer arithmetic.
///
/// The product `symbols_x4 · 2^SF · 6e6` can exceed 64 bits, so the function
/// splits `2^SF · 6e6 / (4 · BW)` into a whole part and a remainder. The whole
/// part is at most 2^17 and the remainder is less than 1.2e7. For the longest
/// packet, `symbols_x4` is less than 2^37, so each product fits in 64 bits.
[[nodiscard]] constexpr std::chrono::microseconds
symbols_duration(const lora_modulation& mod, uint64_t symbols_x4, rounding r) noexcept {
    const uint64_t per_symbol_x4 = (uint64_t{1} << std::to_underlying(mod.sf)) * 6'000'000ull;
    const uint64_t denominator = 4ull * channel_bandwidth_sixth_hz(mod.bw);
    const uint64_t whole_us = symbols_x4 * (per_symbol_x4 / denominator);
    const uint64_t remainder = symbols_x4 * (per_symbol_x4 % denominator);
    uint64_t us = 0;
    switch (r) {
    case rounding::nearest:
        us = (remainder + denominator / 2) / denominator;
        break;
    case rounding::down:
        us = remainder / denominator;
        break;
    case rounding::up:
        us = (remainder + denominator - 1) / denominator;
        break;
    }
    return std::chrono::microseconds{static_cast<int64_t>(whole_us + us)};
}

/// Returns the longest time that a receiver reports a packet at
/// `reception::preamble`: from the start of the preamble to the end of the
/// header. A packet with a fixed-length header has no header stage, so the
/// time lasts to the end of the packet. Rounds up.
[[nodiscard]] constexpr std::chrono::microseconds
preamble_stage_time(const lora_modulation& mod, const lora_packet_params& pkt) noexcept {
    const uint64_t after_preamble = pkt.header == header_type::fixed
        ? payload_symbols(
              mod.sf, mod.cr, pkt.header, pkt.crc_on, mod.low_data_rate_optimize, pkt.payload_length
          )
        : header_block_symbols;
    return symbols_duration(
        mod, (pkt.preamble_length + after_preamble) * 4 + sync_and_sfd_symbols_x4, rounding::up
    );
}

} // namespace detail
/// @endcond

/**
 * @brief Computes the time-on-air of a LoRa packet.
 *
 * Returns how long the radio occupies the channel transmitting (or receiving)
 * a packet of @p payload_length bytes under the given modulation and framing,
 * using the classic Semtech air-time equation:
 *
 *     Ts        = 2^SF / BW
 *     nPayload  = 8 + max(ceil((8·PL − 4·SF + 28 + 16·CRC − 20·IH)
 *                              / (4·(SF − 2·DE))) · (CR + 4), 0)
 *     T         = (preamble_length + 4.25)·Ts + nPayload·Ts
 *
 * where DE is `mod.low_data_rate_optimize`, IH is set for a fixed
 * (implicit) header, CRC follows `pkt.crc_on`, and CR is the coding-rate
 * index. The result is rounded to the nearest microsecond. The computation is
 * exact integer arithmetic, so it is usable in `static_assert`.
 *
 * @param mod            Modulation parameters (spreading factor, bandwidth,
 *                       coding rate, low-data-rate optimization).
 * @param pkt            Packet framing (preamble length, header type, CRC).
 *                       `pkt.payload_length` is ignored. @p payload_length is
 *                       the byte count used.
 * @param payload_length Number of payload bytes that the packet carries. A length
 *                       above @ref lora_transceiver::max_payload_length gives the
 *                       air time that such a packet would take, although a
 *                       transceiver cannot send it.
 * @return The packet's time-on-air.
 *
 * @note The equation is exact for spreading factors SF7–SF12. SF5 and SF6 reuse
 *       the SF7–SF12 coefficients and so are approximate.
 *       TODO: add the SF5/SF6 special-case coefficients for exact short-range air-time.
 *
 * @code
 * using namespace std::chrono_literals;
 * idfxx::radio::lora_modulation mod{.sf = idfxx::radio::spreading_factor::sf9};
 * idfxx::radio::lora_packet_params pkt{};
 * auto airtime = idfxx::radio::time_on_air(mod, pkt, payload.size());
 * radio.transmit(payload, airtime + 200ms);
 * @endcode
 */
[[nodiscard]] constexpr std::chrono::microseconds time_on_air(
    const lora_modulation& mod,
    const lora_packet_params& pkt,
    size_t payload_length
) noexcept {
    const uint64_t n_payload = detail::payload_symbols(
        mod.sf, mod.cr, pkt.header, pkt.crc_on, mod.low_data_rate_optimize, payload_length
    );

    // Total symbol count scaled ×4 so the 4.25-symbol sync word and start of
    // frame stay integral.
    const uint64_t n_symbol_x4 = (static_cast<uint64_t>(pkt.preamble_length) + n_payload) * 4 +
        detail::sync_and_sfd_symbols_x4;
    return detail::symbols_duration(mod, n_symbol_x4, detail::rounding::nearest);
}

} // namespace idfxx::radio

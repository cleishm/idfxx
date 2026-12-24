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

// Every size_t length gives the correct air time, with no overflow, because size_t has 32 bits.
// The longest packet takes about 3.6e15 µs: SIZE_MAX bytes at SF12, BW 7.8 kHz, CR 4/8 and
// low-data-rate optimization, with a CRC, an explicit header and a 65535-symbol preamble.
static_assert(SIZE_MAX <= UINT32_MAX, "the air-time arithmetic requires a 32-bit size_t");

/// Whether `sf` is SF5 or SF6. Their packets have a different layout from those
/// of the other spreading factors.
[[nodiscard]] constexpr bool is_sf5_or_sf6(spreading_factor sf) noexcept {
    return sf <= spreading_factor::sf6;
}

/// Number of LoRa symbols that carry the payload. This is the `8 + ...` term of
/// the Semtech air-time equation. Inputs map to the standard symbols: PL = payload
/// bytes, IH = implicit (fixed) header, CRC = CRC enabled, DE = low-data-rate
/// optimization, CR = coding-rate index 1..4 (cr_4_5..cr_4_8).
///
/// SF5 and SF6 have a smaller constant term than the other spreading factors,
/// and low-data-rate optimization has no effect on them.
///
/// The arithmetic is in int64_t. For SIZE_MAX bytes the numerator is at most
/// about 3.4e10 and the result at most about 1.4e10 symbols.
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
    const bool short_sf = is_sf5_or_sf6(sf);
    const int64_t de = (low_data_rate_optimize && !short_sf) ? 1 : 0;
    const int64_t base = short_sf ? 20 : 28;
    const int64_t pl = static_cast<int64_t>(payload_length);

    // numerator = 8·PL − 4·SF + base + 16·CRC − 20·IH. Clamping it to zero here is
    // equivalent to the classic `max(ceil(...)·(CR+4), 0)`: a non-positive
    // numerator contributes no extra symbols beyond the fixed eight.
    int64_t numerator = 8 * pl - 4 * sf_n + base + 16 * crc - 20 * ih;
    if (numerator < 0) {
        numerator = 0;
    }
    // At least 20, for SF5 and for SF7 with low-data-rate optimization.
    const int64_t denominator = 4 * (sf_n - 2 * de);
    // ceil of a non-negative ratio
    const int64_t ceil_term = (numerator + denominator - 1) / denominator;
    return static_cast<uint64_t>(8 + ceil_term * (cr_n + 4));
}

/// Symbols that every packet sends after its preamble and before its header,
/// times 4. They are the sync word and the start of frame: 6.25 symbols for SF5
/// and SF6, and 4.25 symbols for the other spreading factors.
[[nodiscard]] constexpr uint64_t sync_and_sfd_symbols_x4(spreading_factor sf) noexcept {
    return is_sf5_or_sf6(sf) ? 25 : 17;
}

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
/// packet, `symbols_x4` is less than 2^36, so each product fits in 64 bits.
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
              mod.sf,
              mod.cr,
              pkt.header,
              pkt.crc_on,
              mod.is_low_data_rate_optimized(),
              pkt.payload_length
          )
        : header_block_symbols;
    return symbols_duration(
        mod,
        (pkt.preamble_length + after_preamble) * 4 + sync_and_sfd_symbols_x4(mod.sf),
        rounding::up
    );
}

} // namespace detail
/// @endcond

/**
 * @brief Computes the time-on-air of a LoRa packet.
 *
 * Returns how long the radio occupies the channel transmitting (or receiving)
 * a packet of @p payload_length bytes under the given modulation and framing,
 * using the Semtech air-time equation:
 *
 *     Ts        = 2^SF / BW
 *     nPayload  = 8 + max(ceil((8·PL − 4·SF + A + 16·CRC − 20·IH)
 *                              / (4·(SF − 2·DE))) · (CR + 4), 0)
 *     T         = (preamble_length + S)·Ts + nPayload·Ts
 *
 * The terms are:
 * - PL is @p payload_length.
 * - CRC is 1 when `pkt.crc_on` is set, and 0 otherwise.
 * - IH is 1 for a fixed (implicit) header, and 0 otherwise.
 * - DE is 1 when @ref lora_modulation::is_low_data_rate_optimized returns true,
 *   and 0 otherwise. For SF5 and SF6, DE is always 0.
 * - CR is the coding-rate index, from 1 (4/5) to 4 (4/8).
 * - A is 20 for SF5 and SF6, and 28 for SF7 to SF12.
 * - S is the number of symbols of the sync word and the start of frame. It is
 *   6.25 for SF5 and SF6, and 4.25 for SF7 to SF12.
 *
 * The result is rounded to the nearest microsecond. The computation is exact
 * integer arithmetic, so it is usable in `static_assert`.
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
        mod.sf, mod.cr, pkt.header, pkt.crc_on, mod.is_low_data_rate_optimized(), payload_length
    );

    // Total symbol count scaled ×4, so that the quarter symbol of the start of
    // frame stays integral.
    const uint64_t n_symbol_x4 = (static_cast<uint64_t>(pkt.preamble_length) + n_payload) * 4 +
        detail::sync_and_sfd_symbols_x4(mod.sf);
    return detail::symbols_duration(mod, n_symbol_x4, detail::rounding::nearest);
}

} // namespace idfxx::radio

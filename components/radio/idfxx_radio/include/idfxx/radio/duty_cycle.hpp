// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/radio/duty_cycle>
 * @file duty_cycle.hpp
 * @brief Duty-cycled receive window calculation.
 * @ingroup idfxx_radio
 *
 * A pure, side-effect-free helper that computes listen/sleep windows for
 * duty-cycled receive from the modulation parameters and the preamble length
 * that senders use. It needs no chip and performs no I/O, so it is `constexpr` and
 * the windows can be computed at compile time for a fixed link configuration.
 */

#include <idfxx/radio/airtime.hpp>
#include <idfxx/radio/types.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <utility>

namespace idfxx::radio {

/// Default shortest sleep window worth duty-cycling for. Below this, the radio
/// spends the window transitioning in and out of sleep instead of saving
/// power. Chips that restart an oscillator on each wake add that start-up
/// time (e.g. the TCXO delay on SX126x).
inline constexpr std::chrono::microseconds default_min_rx_sleep{1016};

/// @cond INTERNAL
namespace detail {

/// Preamble symbols that a radio must observe to detect a packet reliably. SF5
/// and SF6 have shorter symbols and need more of them (SX1261/2 DS §6.1.1).
[[nodiscard]] constexpr uint16_t default_min_symbols(spreading_factor sf) noexcept {
    return is_sf5_or_sf6(sf) ? 12 : 8;
}

} // namespace detail
/// @endcond

/**
 * @brief Computes duty-cycle receive windows that cannot miss a packet.
 *
 * Chooses listen/sleep windows such that, no matter how a sender's
 * transmission aligns with the cycle, the radio is awake for at least
 * @p min_symbols of the preamble and can detect the packet:
 *
 *     sleep = Tsym · (preamble − 2·min_symbols)
 *     rx    = (Tend − (sleep − 1 ms)) / 2
 *
 * where `Tsym = 2^SF / BW` is the symbol duration and `Tend` is the time from
 * the start of the preamble to the end of the header. A packet with a
 * fixed-length header has no header to detect, so `Tend` is then the end of the
 * packet, and the listen window is much longer.
 *
 * After an SX126x detects a preamble, it listens for `2·rx + sleep` more. The
 * listen window makes that time last until `Tend`. It is always longer than
 * @p min_symbols + 1 symbols. The sleep window is rounded down and the listen
 * window up, so rounding only ever increases the time spent listening.
 *
 * Returns `std::nullopt` when duty-cycling cannot work for the given
 * parameters. This happens when the preamble is too short to sleep inside
 * (`2·min_symbols ≥ preamble`), or when the resulting sleep window is
 * shorter than @p min_sleep. The caller should then use continuous receive.
 * `lora_transceiver::start_listening` does this when it is passed the result directly.
 *
 * @tparam Rep            Representation type of @p min_sleep.
 * @tparam Period         Period (tick unit) of @p min_sleep.
 * @param mod             Modulation parameters.
 * @param pkt             Packet parameters that senders on this link use.
 * @param min_symbols     Minimum preamble symbols that the radio must observe
 *                        to detect a packet. Must be at least 1. SF5 and SF6
 *                        need at least 12. Increase it for more margin. Listen
 *                        windows are then longer.
 * @param min_sleep       Shortest sleep window worth duty-cycling for, in any
 *                        duration unit (rounded up to whole microseconds).
 *                        Below this, the radio spends the window transitioning
 *                        in and out of sleep instead of saving power. Add the
 *                        oscillator start-up time (e.g. the TCXO delay on
 *                        SX126x) when the chip uses one. A radio can reject a
 *                        sleep window that is shorter than this.
 *                        `lora_transceiver::rx_duty_cycle_for` adds the time
 *                        that the radio needs.
 * @return The listen/sleep windows, or `std::nullopt` if duty-cycling cannot
 *         reliably detect packets and continuous receive should be used.
 *
 * @code
 * using namespace std::chrono_literals;
 * constexpr idfxx::radio::lora_modulation mod{.sf = idfxx::radio::spreading_factor::sf9};
 * constexpr idfxx::radio::lora_packet_params pkt{.preamble_length = 100};
 *
 * // Falls back to continuous receive automatically when nullopt.
 * radio.start_listening(idfxx::radio::rx_duty_cycle_for(mod, pkt));
 * @endcode
 */
template<
    typename Rep = std::chrono::microseconds::rep,
    typename Period = std::chrono::microseconds::period>
[[nodiscard]] constexpr std::optional<rx_duty_cycle> rx_duty_cycle_for(
    const lora_modulation& mod,
    const lora_packet_params& pkt,
    std::optional<uint16_t> min_symbols = std::nullopt,
    const std::chrono::duration<Rep, Period>& min_sleep = default_min_rx_sleep
) noexcept {
    const uint32_t symbols = min_symbols.value_or(detail::default_min_symbols(mod.sf));
    if (symbols == 0 || 2 * symbols >= pkt.preamble_length) {
        return std::nullopt;
    }

    // The sleep window rounds down (wake early) and the listen window rounds up
    // (listen longer).
    const auto sleep = detail::symbols_duration(
        mod, uint64_t{pkt.preamble_length} * 4 - uint64_t{symbols} * 8, detail::rounding::down
    );
    if (sleep < std::chrono::ceil<std::chrono::microseconds>(min_sleep)) {
        return std::nullopt;
    }

    constexpr std::chrono::milliseconds margin{1};
    const auto end = detail::preamble_stage_time(mod, pkt);
    const auto rx = (end - (sleep - margin) + std::chrono::microseconds{1}) / 2;
    return rx_duty_cycle{rx, sleep};
}

/**
 * @brief Computes duty-cycle receive windows for packets with a variable-length header.
 *
 * Equivalent to the overload that takes `lora_packet_params`, with
 * @p sender_preamble as the preamble length and the default header type. Use that
 * overload for packets with a fixed-length header, because they need longer
 * listen windows.
 *
 * @tparam Rep            Representation type of @p min_sleep.
 * @tparam Period         Period (tick unit) of @p min_sleep.
 * @param mod             Modulation parameters.
 * @param sender_preamble Preamble length, in symbols, that senders on this
 *                        link use (`lora_packet_params::preamble_length`).
 * @param min_symbols     Minimum preamble symbols that the radio must observe
 *                        to detect a packet. Must be at least 1. SF5 and SF6
 *                        need at least 12.
 * @param min_sleep       Shortest sleep window worth duty-cycling for, in any
 *                        duration unit (rounded up to whole microseconds).
 * @return The listen/sleep windows, or `std::nullopt` if duty-cycling cannot
 *         reliably detect packets and continuous receive should be used.
 */
template<
    typename Rep = std::chrono::microseconds::rep,
    typename Period = std::chrono::microseconds::period>
[[nodiscard]] constexpr std::optional<rx_duty_cycle> rx_duty_cycle_for(
    const lora_modulation& mod,
    uint16_t sender_preamble,
    std::optional<uint16_t> min_symbols = std::nullopt,
    const std::chrono::duration<Rep, Period>& min_sleep = default_min_rx_sleep
) noexcept {
    return rx_duty_cycle_for(
        mod, lora_packet_params{.preamble_length = sender_preamble}, min_symbols, min_sleep
    );
}

} // namespace idfxx::radio

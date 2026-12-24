// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

// Pure, side-effect-free SX126x register encoders. This header intentionally
// depends only on the public radio types. It uses no SPI, task, or chip
// state, so the encodings can be unit-tested in isolation (the test #includes this
// header by relative path). All register encodings are taken from the Semtech
// SX1261/2 datasheet (DS_SX1261-2_V2.2); section and table references below
// are to that revision.

#include <idfxx/error>
#include <idfxx/flags>
#include <idfxx/radio/airtime.hpp>
#include <idfxx/radio/sx126x.hpp>
#include <idfxx/radio/types.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <quanta/decibel>
#include <quanta/electro>
#include <span>
#include <utility>

namespace idfxx::radio::sx126x_internal {

// =============================================================================
// LoRa modulation register-byte encodings (SetModulationParams, DS §13.4.5)
// =============================================================================

/// Bandwidth byte values written to SetModulationParams (ModParam2; table 13-48).
[[nodiscard]] constexpr uint8_t bandwidth_byte(bandwidth bw) noexcept {
    switch (bw) {
    case bandwidth::bw_7_8:
        return 0x00;
    case bandwidth::bw_10_4:
        return 0x08;
    case bandwidth::bw_15_6:
        return 0x01;
    case bandwidth::bw_20_8:
        return 0x09;
    case bandwidth::bw_31_25:
        return 0x02;
    case bandwidth::bw_41_7:
        return 0x0A;
    case bandwidth::bw_62_5:
        return 0x03;
    case bandwidth::bw_125:
        return 0x04;
    case bandwidth::bw_250:
        return 0x05;
    case bandwidth::bw_500:
        return 0x06;
    }
    return 0x04; // safe default = 125 kHz
}

/// Spreading-factor byte values (ModParam1; table 13-47). The LoRa SF number
/// itself matches the chip's register encoding for the SX126x: 0x05–0x0C.
[[nodiscard]] constexpr uint8_t spreading_factor_byte(spreading_factor sf) noexcept {
    return static_cast<uint8_t>(sf);
}

/// Coding-rate byte values (ModParam3; table 13-49): 1..4 corresponds to
/// cr_4_5..cr_4_8.
[[nodiscard]] constexpr uint8_t coding_rate_byte(coding_rate cr) noexcept {
    return static_cast<uint8_t>(std::to_underlying(cr) - 4);
}

/// Ramp-time byte values for SetTxParams (table 13-41). Drivers round the
/// semantic ramp_time buckets to the closest supported value.
[[nodiscard]] constexpr uint8_t ramp_time_byte(ramp_time r) noexcept {
    switch (r) {
    case ramp_time::us_10:
        return 0x00;
    case ramp_time::us_40:
        return 0x02;
    case ramp_time::us_200:
        return 0x04;
    case ramp_time::us_800:
        return 0x05;
    case ramp_time::us_3400:
        return 0x07;
    }
    return 0x04;
}

// =============================================================================
// LoRa packet-parameter packing (SetPacketParams, DS §13.4.6, opcode 0x8C)
// =============================================================================

/// Packs LoRa packet framing into the six SetPacketParams bytes (tables
/// 13-66..13-70): preamble MSB/LSB, header type, payload length, CRC on, IQ
/// inverted.
[[nodiscard]] constexpr std::array<uint8_t, 6>
pack_packet_params(const lora_packet_params& p) noexcept {
    return {
        static_cast<uint8_t>(p.preamble_length >> 8),
        static_cast<uint8_t>(p.preamble_length),
        static_cast<uint8_t>(p.header == header_type::fixed ? 0x01 : 0x00),
        p.payload_length,
        static_cast<uint8_t>(p.crc_on ? 0x01 : 0x00),
        static_cast<uint8_t>(p.invert_iq ? 0x01 : 0x00),
    };
}

// =============================================================================
// Channel scan (SetCadParams, DS §13.4.7)
// =============================================================================

/// Detector minimum threshold (cadDetMin) of Semtech's driver.
inline constexpr uint8_t cad_det_min = 10;

/// Detector peak threshold (cadDetPeak) for a scan of `symbols` symbols. The
/// datasheet gives no values. These are the values of Semtech's driver
/// (ral_sx126x_get_lora_cad_det_peak in Lora-net/SWL2001). It has none for
/// bandwidths below 125 kHz, so those use the values for 125 kHz.
[[nodiscard]] constexpr uint8_t
cad_det_peak(const lora_modulation& mod, sx126x::cad_symbols symbols) noexcept {
    constexpr std::array<uint8_t, 8> bw_500{22, 23, 25, 26, 30, 31, 33, 35}; // SF5 to SF12
    constexpr std::array<uint8_t, 8> other{20, 21, 22, 24, 24, 25, 27, 27};
    const size_t row = std::to_underlying(mod.sf) - std::to_underlying(spreading_factor::sf5);
    uint8_t peak = (mod.bw == bandwidth::bw_500 ? bw_500 : other)[row];
    // A longer scan can use a lower threshold.
    switch (symbols) {
    case sx126x::cad_symbols::sym_1:
    case sx126x::cad_symbols::sym_2:
        break;
    case sx126x::cad_symbols::sym_4:
        peak -= 1;
        break;
    case sx126x::cad_symbols::sym_8:
    case sx126x::cad_symbols::sym_16:
        peak -= 2;
        break;
    }
    return peak;
}

// =============================================================================
// TCXO control (SetDIO3AsTCXOCtrl, DS §13.3.6, opcode 0x97)
// =============================================================================

/// Whether the chip can supply a TCXO with this voltage (table 13-35).
[[nodiscard]] constexpr bool tcxo_voltage_supported(quanta::electro::millivolts mv) noexcept {
    return mv.count() >= 1600 && mv.count() <= 3300;
}

/// SetDIO3AsTCXOCtrl voltage byte (table 13-35) for a TCXO supply voltage in
/// mV: the index of the highest supported voltage
/// (1.6/1.7/1.8/2.2/2.4/2.7/3.0/3.3 V) not above @p mv. Voltages below 1.6 V
/// clamp to the 1.6 V byte.
[[nodiscard]] constexpr uint8_t tcxo_voltage_byte(uint16_t mv) noexcept {
    constexpr std::array<uint16_t, 8> supported_mv{1600, 1700, 1800, 2200, 2400, 2700, 3000, 3300};
    uint8_t byte = 0;
    for (uint8_t i = 0; i < supported_mv.size(); ++i) {
        if (mv >= supported_mv[i]) {
            byte = i;
        }
    }
    return byte;
}

// =============================================================================
// LoRa sync word (register 0x0740, 16-bit, MSB first; DS §12 table 12-1)
// =============================================================================

/// Packs a 16-bit LoRa sync word into the two reg_lora_sync_word_msb bytes.
[[nodiscard]] constexpr std::array<uint8_t, 2> pack_sync_word(uint16_t sync_word) noexcept {
    return {
        static_cast<uint8_t>(sync_word >> 8),
        static_cast<uint8_t>(sync_word),
    };
}

// =============================================================================
// Packet-status decoding (GetPacketStatus §13.5.3 / GetRssiInst §13.5.4)
// =============================================================================

/// Decodes a GetPacketStatus / GetRssiInst RSSI byte (half-dBm steps: -raw/2 dBm).
[[nodiscard]] constexpr quanta::electro::centi_dbm decode_rssi_byte(uint8_t raw) noexcept {
    return quanta::electro::centi_dbm(-static_cast<int64_t>(raw) * 50);
}

/// Decodes the three GetPacketStatus response bytes (table 13-80: rssi_pkt,
/// snr_pkt, signal_rssi_pkt). The chip-specific signal_rssi_pkt byte is not
/// returned.
[[nodiscard]] constexpr packet_status decode_packet_status(std::span<const uint8_t, 3> r) noexcept {
    return {
        .rssi = decode_rssi_byte(r[0]),
        .snr = quanta::electro::centidecibels(static_cast<int8_t>(r[1]) * 25),
    };
}

// =============================================================================
// Duty-cycled receive (SetRxDutyCycle, DS §13.1.7, opcode 0x94, table 13-12)
// =============================================================================

/// Converts a duration to SetRxDutyCycle 15.625 µs steps, saturating at the
/// 24-bit field maximum (0xFFFFFF ≈ 262 s). steps = µs / 15.625 = µs · 64 / 1000
/// (the same step math as the DIO3 TCXO timeout). Non-positive durations yield 0.
[[nodiscard]] constexpr uint32_t duty_cycle_steps(std::chrono::microseconds d) noexcept {
    if (d.count() <= 0) {
        return 0;
    }
    const uint64_t steps = static_cast<uint64_t>(d.count()) * 64 / 1000;
    constexpr uint64_t max_steps = 0xFFFFFF;
    return static_cast<uint32_t>(steps > max_steps ? max_steps : steps);
}

/// Packs the six SetRxDutyCycle bytes: rxPeriod (MSB..LSB) then sleepPeriod
/// (MSB..LSB), each a 24-bit count of 15.625 µs steps.
[[nodiscard]] constexpr std::array<uint8_t, 6>
pack_rx_duty_cycle(std::chrono::microseconds rx, std::chrono::microseconds sleep) noexcept {
    const uint32_t rx_steps = duty_cycle_steps(rx);
    const uint32_t sleep_steps = duty_cycle_steps(sleep);
    return {
        static_cast<uint8_t>(rx_steps >> 16),
        static_cast<uint8_t>(rx_steps >> 8),
        static_cast<uint8_t>(rx_steps),
        static_cast<uint8_t>(sleep_steps >> 16),
        static_cast<uint8_t>(sleep_steps >> 8),
        static_cast<uint8_t>(sleep_steps),
    };
}

/// Time that the chip needs between its sleep and receive windows, without the
/// TCXO start-up (§13.1.7).
inline constexpr std::chrono::microseconds duty_cycle_transition{1000};

/// Returns the periods for SetRxDutyCycle that give the listen window `rx` and
/// `sleep` without reception. The chip adds duty_cycle_transition and the TCXO
/// start-up to its sleep period, so the sleep period is shorter by that time. It
/// is zero or negative if `sleep` is too short for the chip.
///
/// After the chip detects a preamble, it receives for 2 * rxPeriod + sleepPeriod,
/// which must cover the preamble and the header (§13.1.7). rx_duty_cycle_for()
/// allows for the transition time in its listen window, but not for the TCXO. Half of the
/// TCXO start-up is therefore added to the receive period.
[[nodiscard]] constexpr rx_duty_cycle duty_cycle_windows(
    std::chrono::microseconds rx,
    std::chrono::microseconds sleep,
    std::chrono::microseconds tcxo_startup
) noexcept {
    return {
        rx + (tcxo_startup + std::chrono::microseconds{1}) / 2,
        sleep - duty_cycle_transition - tcxo_startup
    };
}

/// Returns the shortest window without reception that the chip can have:
/// duty_cycle_windows() then gives a sleep period of one step of 15.625 µs.
[[nodiscard]] constexpr std::chrono::microseconds
duty_cycle_min_sleep(std::chrono::microseconds tcxo_startup) noexcept {
    constexpr std::chrono::microseconds step{16}; // rounded up
    return duty_cycle_transition + tcxo_startup + step;
}

/// Packs the four SetDIO3AsTCXOCtrl bytes (§13.3.6, table 13-34): the voltage
/// byte followed by the startup timeout as a 24-bit count of the same 15.625 µs
/// steps that SetRxDutyCycle uses (MSB..LSB).
[[nodiscard]] constexpr std::array<uint8_t, 4>
pack_tcxo_params(quanta::electro::millivolts voltage, std::chrono::microseconds startup) noexcept {
    const uint32_t timeout_steps = duty_cycle_steps(startup);
    return {
        tcxo_voltage_byte(static_cast<uint16_t>(voltage.count())),
        static_cast<uint8_t>(timeout_steps >> 16),
        static_cast<uint8_t>(timeout_steps >> 8),
        static_cast<uint8_t>(timeout_steps),
    };
}

// =============================================================================
// Frequency math (SetRfFrequency, DS §13.4.1, table 13-36)
// =============================================================================

/// SX126x XTAL frequency.
inline constexpr uint64_t xtal_hz = 32'000'000;
/// SetRfFrequency divisor (2^25).
inline constexpr uint64_t freq_divisor = 1ULL << 25;

/// Converts an RF frequency in Hz to the four-byte SetRfFrequency argument.
/// reg = round_down(hz * 2^25 / 32 MHz). E.g. 915 MHz -> 0x39300000.
[[nodiscard]] constexpr uint32_t freq_to_register(uint64_t hz) noexcept {
    return static_cast<uint32_t>((hz * freq_divisor) / xtal_hz);
}

// =============================================================================
// Image calibration band table (CalibrateImage, DS §9.2.1 / §13.1.13, table 9-2)
// =============================================================================

/// The two frequency-band bytes passed to CalibrateImage (opcode 0x98).
struct image_cal_band {
    uint8_t f1;
    uint8_t f2;

    [[nodiscard]] constexpr bool operator==(const image_cal_band&) const noexcept = default;
};

/// Returns the CalibrateImage band bytes for a carrier frequency. A frequency in
/// an ISM band of table 9-2 "Image Calibration Over the ISM Bands" uses the
/// bytes of that band. For any other frequency, the bytes are those that §9.2.1
/// gives for a band in steps of 4 MHz: the lower edge rounded down and the upper
/// edge rounded up. The band then reaches at least 4 MHz to each side of the
/// carrier.
[[nodiscard]] constexpr image_cal_band calibrate_image_bytes(uint64_t hz) noexcept {
    constexpr uint64_t mhz = 1'000'000;
    const auto within = [hz](uint64_t low, uint64_t high) {
        return hz >= low * mhz && hz <= high * mhz;
    };
    if (within(430, 440)) {
        return {0x6B, 0x6F};
    }
    if (within(470, 510)) {
        return {0x75, 0x81};
    }
    if (within(779, 787)) {
        return {0xC1, 0xC5};
    }
    if (within(863, 870)) {
        return {0xD7, 0xDB};
    }
    if (within(902, 928)) {
        return {0xE1, 0xE9};
    }
    const auto step = static_cast<uint8_t>(hz / (4 * mhz));
    return {static_cast<uint8_t>(step - 1), static_cast<uint8_t>(step + 2)};
}

// =============================================================================
// External RF switch
// =============================================================================

/// The levels of the external RF-switch pins (config rxen/txen) for one chip
/// mode, and whether the driver holds the pins at those levels.
struct rf_switch_state {
    bool rxen; ///< rxen is driven high.
    bool txen; ///< txen is driven high.
    bool hold; ///< The pins are held, so that they keep their levels through a deep sleep.
};

/// Returns the RF-switch pin state for `mode`. tx asserts txen. rx and cad
/// assert rxen. Every other mode drives both pins low (antenna parked). The
/// pins are held in every mode except tx. A chip that receives on its own
/// while the host is in deep sleep then keeps its RF path, and a parked switch
/// stays parked. A transmit is never held, so that a reset during a transmit
/// does not leave txen asserted.
[[nodiscard]] constexpr rf_switch_state rf_switch_for(chip_mode mode) noexcept {
    switch (mode) {
    case chip_mode::tx:
        return {.rxen = false, .txen = true, .hold = false};
    case chip_mode::rx:
    case chip_mode::cad:
        return {.rxen = true, .txen = false, .hold = true};
    default:
        return {.rxen = false, .txen = false, .hold = true};
    }
}

// =============================================================================
// IRQ masks and reception state (SetDioIrqParams, DS §13.3.1; IRQ register,
// §13.3.3, table 13-29)
// =============================================================================

using irq_flag = sx126x_irq_flag;

/// A set of IRQs, as the bits of the IRQ register.
using irq_flags = flags<irq_flag>;

/// Every bit of the IRQ register.
inline constexpr irq_flags all_irqs{uint16_t{0xFFFF}};

/// IRQs that end a packet: it was received, or it failed its header or
/// payload CRC, or the receive timed out.
inline constexpr irq_flags packet_end_irqs =
    irq_flag::rx_done | irq_flag::header_err | irq_flag::crc_err | irq_flag::timeout;

/// Returns the IRQ bits that a read of the reception state clears, when the
/// IRQs in `dio1_mask` raise DIO1. They are the bits that only the reception
/// state uses, and the bits that end a packet without rx_done. A bit that stays
/// set would hide or repeat the state of a later packet. The bits on DIO1
/// belong to the worker. crc_err belongs to rx_done, so the call leaves it set.
[[nodiscard]] constexpr irq_flags reception_clear_mask(irq_flags dio1_mask) noexcept {
    constexpr irq_flags irqs = irq_flag::preamble_detected | irq_flag::header_valid |
        irq_flag::header_err | irq_flag::timeout;
    return irqs - dio1_mask;
}

/// Returns the reception state after the IRQ bits in `irqs` are seen in
/// state `current`. The chip keeps a bit set until it is cleared, so one read
/// can hold the start and the end of a packet. When a read holds a bit that
/// ends a packet, the state is none, whatever start bits the read also holds.
///
/// The bits do not tell which packet a preamble belongs to. If one read holds
/// the end of a packet and the preamble of the next packet, the state misses
/// that preamble. The worker reads within a few ms of the DIO1 edge that ends
/// a packet, and the chip needs several symbols to detect a preamble. As a
/// result, this happens only when the next packet starts with no gap, or when
/// the IRQ that ends a packet is not on DIO1. A later read that holds the
/// valid header of the next packet moves the state to `header`.
///
/// A valid header moves the state to `header`. A preamble moves it to
/// `preamble`, but not back from `header`, because a packet with a valid
/// header is already past its preamble.
[[nodiscard]] constexpr reception next_reception(reception current, irq_flags irqs) noexcept {
    if (irqs.contains_any(packet_end_irqs)) {
        return reception::none;
    }
    if (irqs.contains(irq_flag::header_valid)) {
        return reception::header;
    }
    if (irqs.contains(irq_flag::preamble_detected) && current != reception::header) {
        return reception::preamble;
    }
    return current;
}

/// Symbols that the preamble window allows after the event that ends the
/// preamble stage, for the time that the chip takes to raise its IRQ.
inline constexpr uint32_t preamble_window_margin_symbols = 2;

/// Returns the longest time that a packet stays at the preamble stage after
/// the chip detects its preamble. The chip can detect a preamble at its first
/// symbols, so the window covers the whole preamble stage (see
/// detail::preamble_stage_time) and preamble_window_margin_symbols. The
/// preamble is `longest_preamble` symbols or the preamble length of `pkt`,
/// whichever is longer.
[[nodiscard]] constexpr std::chrono::microseconds preamble_window(
    const lora_modulation& mod,
    const lora_packet_params& pkt,
    uint16_t longest_preamble
) noexcept {
    lora_packet_params longest = pkt;
    longest.preamble_length = std::max(pkt.preamble_length, longest_preamble);
    return detail::preamble_stage_time(mod, longest) +
        detail::symbols_duration(
               mod, uint64_t{preamble_window_margin_symbols} * 4, detail::rounding::up
        );
}

/// The reception stage, and the time at which a preamble stage ends if no
/// header or packet end follows it.
struct reception_progress {
    reception stage = reception::none;
    std::chrono::steady_clock::time_point preamble_deadline{};
    /// Whether the last read found the preamble IRQ set and left it set. The
    /// next read that finds it set then sees the same detection.
    bool preamble_seen = false;

    [[nodiscard]] constexpr bool operator==(const reception_progress&) const noexcept = default;
};

/// Returns the reception progress after a read of the IRQ register at time
/// `now`. The read found the bits `irqs` set and then cleared the bits
/// `cleared`. The stage follows next_reception() with `irqs`.
///
/// The chip raises no IRQ when a detected preamble is noise, so the stage
/// could stay at `preamble` until the next packet ends. To prevent this, a
/// stage of `preamble` returns to `none` at its deadline. A new detection
/// starts the deadline again at `now` plus `window`. A preamble IRQ is a new
/// detection when the previous read cleared it or did not find it set. A
/// reset of the progress forgets the previous read, so the first read after it
/// counts a set preamble IRQ as new. The first read that finds a detection is
/// often later than the detection, so the deadline is never early.
///
/// The stage leaves `preamble` only by a read, because the chip does not
/// raise the header IRQ on DIO1. A read that holds the header IRQ moves the
/// stage to `header` before the deadline applies. Without a `window`, the
/// driver does not know the modulation, and the stage does not expire.
[[nodiscard]] constexpr reception_progress next_reception_progress(
    reception_progress current,
    irq_flags irqs,
    irq_flags cleared,
    std::chrono::steady_clock::time_point now,
    std::optional<std::chrono::microseconds> window
) noexcept {
    const bool preamble_set = irqs.contains(irq_flag::preamble_detected);
    reception_progress next{
        .stage = next_reception(current.stage, irqs),
        .preamble_deadline = current.preamble_deadline,
        .preamble_seen = preamble_set && !cleared.contains(irq_flag::preamble_detected),
    };
    if (next.stage != reception::preamble || !window) {
        return next;
    }
    if (preamble_set && !current.preamble_seen) {
        next.preamble_deadline = now + *window;
    } else if (now >= next.preamble_deadline) {
        next.stage = reception::none;
    }
    return next;
}

/// Value of a DIO1 edge time that holds no edge.
inline constexpr int64_t no_edge = -1;

/// Whether a DIO1 edge time is the time at which the packet in an IRQ read
/// ended.
///
/// - `edge_us` is the time of the latest DIO1 rising edge since the last
///   reset of the IRQs on DIO1, taken before the read, or `no_edge`. An IRQ
///   that the read holds raised it.
/// - `irqs` are the IRQs that the read holds.
/// - `dio1_mask` holds the IRQs that raise DIO1.
///
/// DIO1 rises when the first IRQ on DIO1 is set after a reset. If the read
/// holds no IRQ on DIO1 apart from rx_done (and crc_err, which the chip sets
/// with it), rx_done raised the edge. An earlier IRQ on DIO1, such as a
/// preamble, raises the edge itself, and rx_done then raises none.
[[nodiscard]] constexpr bool
edge_ends_packet(int64_t edge_us, irq_flags irqs, irq_flags dio1_mask) noexcept {
    return edge_us != no_edge && ((irqs & dio1_mask) - irq_flag::crc_err) == irq_flag::rx_done;
}

/// What a leave_pending listen has come to.
enum class pending_state {
    /// The chip listens, and it holds no packet.
    listening,
    /// The chip holds a packet.
    packet,
    /// The chip does not listen, and it holds no packet.
    ended,
};

/// The result of observe_pending().
struct pending_observation {
    pending_state state;
    /// All IRQs that the reads returned.
    irq_flags irqs;
};

/// Finds out whether a leave_pending listen goes on, holds a packet, or has
/// ended.
///
/// - `ask` returns a `result<bool>`: whether the chip receives.
/// - `read` returns a `result<std::optional<irq_flags>>`: the IRQs, which it
///   also clears, or no value if the chip is in a sleep window.
///
/// The chip goes on between these steps. The question therefore comes before the
/// read: if the chip has stopped at a packet, the read finds its rx_done. An error
/// IRQ can have ended the listen after the question, so ask again after each one.
/// The chip counts as listening only after an answer that no error IRQ follows. It
/// counts as stopped only after several passes, because one answer can be wrong.
///
/// The reads clear the IRQs, so the result keeps those of every pass. Once a read
/// has returned an error IRQ, a later failure ends the listen, because a repeated
/// call would not see that IRQ.
template<typename Ask, typename Read>
[[nodiscard]] result<pending_observation> observe_pending(Ask&& ask, Read&& read) {
    constexpr int passes = 3;
    constexpr irq_flags errors = irq_flag::header_err | irq_flag::crc_err;
    irq_flags all;
    for (int pass = 0; pass < passes; ++pass) {
        result<bool> receiving = ask();
        result<std::optional<irq_flags>> irqs =
            receiving ? read() : result<std::optional<irq_flags>>{error(receiving.error())};
        if (!irqs) {
            if (all.contains_any(errors)) {
                break;
            }
            return error(irqs.error());
        }
        if (!*irqs) {
            return pending_observation{pending_state::listening, all};
        }
        all |= **irqs;
        if (all.contains(irq_flag::rx_done)) {
            return pending_observation{pending_state::packet, all};
        }
        if (*receiving && !(*irqs)->contains_any(errors)) {
            return pending_observation{pending_state::listening, all};
        }
    }
    return pending_observation{pending_state::ended, all};
}

/// Shortest time on air of a packet of `length` bytes that the chip receives
/// with the spreading factor, bandwidth and low-data-rate optimization of
/// `mod`. The sender chooses the preamble length, and with an explicit header
/// also the coding rate and the CRC. The time therefore counts no preamble
/// symbols, coding rate 4/5, no CRC and an implicit header, which has the
/// fewest symbols.
[[nodiscard]] constexpr std::chrono::microseconds
min_time_on_air(lora_modulation mod, size_t length) noexcept {
    mod.cr = coding_rate::cr_4_5;
    return time_on_air(
        mod,
        lora_packet_params{.preamble_length = 0, .header = header_type::fixed, .crc_on = false},
        length
    );
}

/// Whether the packet that the driver read at `read_us` is the packet that
/// ended at the DIO1 edge at `edge_us`, when a packet of its length takes at
/// least `min_airtime` on air. A later packet starts after the edge, so it
/// cannot end before `edge_us + min_airtime`. Otherwise a packet that ended
/// while rx_done of the earlier packet was still set raised no edge, and the
/// read describes that later packet. All times are esp_timer microseconds.
[[nodiscard]] constexpr bool edge_is_latest_packet(
    int64_t edge_us,
    int64_t read_us,
    std::chrono::microseconds min_airtime
) noexcept {
    return read_us - edge_us < min_airtime.count();
}

/// Whether a status byte (GetStatus, §13.5.1, table 13-76) reports that the
/// chip is receiving. The chip mode is in bits 6:4, and 0x5 is RX.
[[nodiscard]] constexpr bool status_is_rx(uint8_t status) noexcept {
    return ((status >> 4) & 0x7) == 0x5;
}

/// Decodes the GetIrqStatus reply (§13.3.3): the 16-bit IRQ register (table
/// 13-29), MSB first.
[[nodiscard]] constexpr irq_flags decode_irq_status(const std::array<uint8_t, 2>& r) noexcept {
    return irq_flags{static_cast<uint16_t>((r[0] << 8) | r[1])};
}

/// Packs the eight SetDioIrqParams bytes (§13.3.1, table 13-25): IrqMask,
/// DIO1Mask, DIO2Mask and DIO3Mask, each MSB first. DIO2 and DIO3 raise no
/// IRQs. The chip raises DIO1 only for an IRQ that it also records
/// (§13.3.2.1), so IrqMask is `recorded` plus `dio1_mask`. DIO1Mask is
/// `dio1_mask`.
[[nodiscard]] constexpr std::array<uint8_t, 8>
pack_dio_irq_params(irq_flags recorded, irq_flags dio1_mask) noexcept {
    const uint16_t irq_bits = to_underlying(recorded | dio1_mask);
    const uint16_t dio1_bits = to_underlying(dio1_mask);
    return {
        static_cast<uint8_t>(irq_bits >> 8),
        static_cast<uint8_t>(irq_bits),
        static_cast<uint8_t>(dio1_bits >> 8),
        static_cast<uint8_t>(dio1_bits),
        0x00,
        0x00,
        0x00,
        0x00,
    };
}

} // namespace idfxx::radio::sx126x_internal

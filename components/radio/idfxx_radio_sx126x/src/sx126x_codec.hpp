// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

// Pure, side-effect-free SX126x register encoders. This header intentionally
// depends only on the chip-agnostic LoRa types. It uses no SPI, task, or chip
// state, so the encodings can be unit-tested in isolation (the test #includes this
// header by relative path). All register encodings are taken from the Semtech
// SX1261/2 datasheet (DS_SX1261-2_V2.2); section and table references below
// are to that revision.

#include <idfxx/radio/types.hpp>

#include <array>
#include <chrono>
#include <cstdint>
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
// TCXO control (SetDIO3AsTCXOCtrl, DS §13.3.6, opcode 0x97)
// =============================================================================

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

/// Returns the CalibrateImage band bytes for a carrier frequency. Table 9-2
/// "Image Calibration Over the ISM Bands" tabulates exact bytes per ISM band.
/// Frequencies outside a named band use the nearest documented band
/// (CalibrateImage only needs to bracket the carrier). Bytes are from table 9-2.
[[nodiscard]] constexpr image_cal_band calibrate_image_bytes(uint64_t hz) noexcept {
    const uint64_t mhz = hz / 1'000'000;
    if (mhz < 446) {
        return {0x6B, 0x6F}; // 430–440 MHz
    }
    if (mhz < 734) {
        return {0x75, 0x81}; // 470–510 MHz
    }
    if (mhz < 838) {
        return {0xC1, 0xC5}; // 779–787 MHz
    }
    if (mhz < 894) {
        return {0xD7, 0xDB}; // 863–870 MHz
    }
    return {0xE1, 0xE9}; // 902–928 MHz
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

} // namespace idfxx::radio::sx126x_internal

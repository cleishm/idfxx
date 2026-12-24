// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx_radio_sx126x
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "../src/sx126x_codec.hpp"
#include "../src/sx126x_internal.hpp"
#include "idfxx/radio/sx126x"
#include "test_cleanup.hpp"
#include "unity.h"

#include <idfxx/event>
#include <idfxx/gpio>
#include <idfxx/radio/events>
#include <idfxx/sched>
#include <idfxx/spi/master>
#include <idfxx/task>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <optional>
#include <soc/gpio_struct.h>
#include <system_error>
#include <type_traits>
#include <utility>

using namespace quanta::electro_literals;
using namespace idfxx::radio;
namespace codec = idfxx::radio::sx126x_internal;

// =============================================================================
// Compile-time tests (static_assert)
// =============================================================================

// sx126x is a concrete subclass of the abstract lora_transceiver base. This is also a
// regression guard. Every pure-virtual do_* hook on lora_transceiver, including the
// future-returning do_start_transmit, do_start_receive, and
// do_start_channel_scan, must be overridden with a matching signature. Otherwise
// sx126x would remain abstract and this would fail.
static_assert(std::is_base_of_v<lora_transceiver, sx126x>);
static_assert(!std::is_abstract_v<sx126x>);

// sx126x is move-only.
static_assert(!std::is_copy_constructible_v<sx126x>);
static_assert(!std::is_copy_assignable_v<sx126x>);
static_assert(std::is_move_constructible_v<sx126x>);
static_assert(std::is_move_assignable_v<sx126x>);

// config is not default-constructible (cs, busy and dio1 must be set).
static_assert(!std::is_default_constructible_v<sx126x::config>);

// cad_params and tcxo_config are default-constructible (every field has a default).
static_assert(std::is_default_constructible_v<sx126x::cad_params>);
static_assert(std::is_default_constructible_v<sx126x::tcxo_config>);

// dio1_mask carries the full IRQ bitfield type so any flag combination can be
// routed, and warm-start recovery exposes the adopted packet's rx_info.
static_assert(std::is_same_v<decltype(sx126x::config::dio1_mask), std::optional<idfxx::flags<sx126x::irq_flag>>>);
static_assert(std::is_same_v<decltype(&sx126x::try_adopt_pending), idfxx::result<std::optional<rx_info>> (sx126x::*)()>
);

// The leave_pending overload does not hide the inherited ones.
static_assert(std::is_same_v<
              decltype(std::declval<sx126x&>().try_start_listening(rx_duty_cycle{}, sx126x::leave_pending)),
              idfxx::result<void>>);
static_assert(std::is_same_v<decltype(std::declval<sx126x&>().try_start_listening()), idfxx::result<void>>);
static_assert(
    std::is_same_v<decltype(std::declval<sx126x&>().try_start_listening(rx_duty_cycle{})), idfxx::result<void>>
);

// Chip-presence verification is inherited from the chip-agnostic interface.
static_assert(std::is_same_v<decltype(std::declval<sx126x&>().try_probe()), idfxx::result<void>>);

// The low-level opcode methods take byte views, plus literal-byte overloads for command and
// register writes. Reads fill a caller's writable buffer.
static_assert(std::is_same_v<
              decltype(std::declval<sx126x&>().try_write_command(uint8_t{0x8F}, {0x00, 0x00})),
              idfxx::result<void>>);
static_assert(std::is_same_v<
              decltype(std::declval<sx126x&>().try_write_register(uint16_t{0x08AC}, {0x96})),
              idfxx::result<void>>);
static_assert(std::is_same_v<
              decltype(std::declval<sx126x&>()
                           .try_write_buffer(uint8_t{0}, std::declval<const std::array<std::byte, 4>&>())),
              idfxx::result<void>>);
static_assert(std::is_same_v<
              decltype(std::declval<sx126x&>()
                           .try_read_register(uint16_t{0x0740}, std::declval<std::array<uint8_t, 2>&>())),
              idfxx::result<void>>);
template<typename T>
concept command_readable = requires(sx126x& r, T&& t) { r.try_read_command(uint8_t{0x15}, std::forward<T>(t)); };
static_assert(command_readable<std::array<uint8_t, 3>&>);
static_assert(!command_readable<std::array<uint8_t, 3>>);
static_assert(!command_readable<const std::array<uint8_t, 3>&>);

// Single-register forms and the multi-byte forms do not conflict: a scalar selects the
// single-byte write, a braced list (even of one element) selects the literal-bytes write, and
// reads are distinguished by arity and template arguments.
static_assert(requires(sx126x& r) { r.try_write_register(uint16_t{0x08AC}, uint8_t{0x96}); });
static_assert(requires(sx126x& r) { r.try_write_register(0x08AC, 0x96); });
static_assert(requires(sx126x& r) { r.try_write_register(0x08AC, {0x96}); });
static_assert(requires(sx126x& r) { r.try_write_register(0x08AC, {0x34, 0x44}); });
static_assert(std::is_same_v<decltype(std::declval<sx126x&>().try_read_register(uint16_t{0x08AC})),
                             idfxx::result<uint8_t>>);
static_assert(std::is_same_v<decltype(std::declval<sx126x&>().try_read_register<2>(uint16_t{0x0740})),
                             idfxx::result<std::array<uint8_t, 2>>>);
static_assert(std::is_same_v<decltype(std::declval<sx126x&>().try_read_command<3>(uint8_t{0x14})),
                             idfxx::result<std::array<uint8_t, 3>>>);
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
static_assert(requires(sx126x& r) { r.write_register(0x08AC, 0x96); });
static_assert(requires(sx126x& r) { r.write_register(0x08AC, {0x96}); });
static_assert(requires(sx126x& r) { r.write_register(0x08AC, {0x34, 0x44}); });
static_assert(std::is_same_v<decltype(std::declval<sx126x&>().read_register(uint16_t{0x08AC})), uint8_t>);
static_assert(std::is_same_v<decltype(std::declval<sx126x&>().read_register<2>(uint16_t{0x0740})),
                             std::array<uint8_t, 2>>);
static_assert(std::is_same_v<
              decltype(std::declval<sx126x&>()
                           .read_register(uint16_t{0x0740}, std::declval<std::array<uint8_t, 2>&>())),
              void>);
static_assert(std::is_same_v<decltype(std::declval<sx126x&>().read_command<3>(uint8_t{0x14})),
                             std::array<uint8_t, 3>>);
#endif

// Fixed-size reads are bounded at compile time by what fits in one frame.
template<size_t N>
concept register_array_readable = requires(sx126x& r) { r.try_read_register<N>(uint16_t{0}); };
static_assert(!register_array_readable<0>);
static_assert(register_array_readable<256>);
static_assert(!register_array_readable<257>);
template<size_t N>
concept command_array_readable = requires(sx126x& r) { r.try_read_command<N>(uint8_t{0}); };
static_assert(!command_array_readable<0>);
static_assert(command_array_readable<259>);
static_assert(!command_array_readable<260>);

// irq_flag has the documented bit layout.
static_assert(std::to_underlying(sx126x::irq_flag::tx_done) == (1 << 0));
static_assert(std::to_underlying(sx126x::irq_flag::rx_done) == (1 << 1));
static_assert(std::to_underlying(sx126x::irq_flag::crc_err) == (1 << 6));
static_assert(std::to_underlying(sx126x::irq_flag::timeout) == (1 << 9));

// =============================================================================
// Pure register-encoder tests (src/sx126x_codec.hpp)
// =============================================================================

// Bandwidth bytes (DS table 13-48).
static_assert(codec::bandwidth_byte(bandwidth::bw_7_8) == 0x00);
static_assert(codec::bandwidth_byte(bandwidth::bw_125) == 0x04);
static_assert(codec::bandwidth_byte(bandwidth::bw_250) == 0x05);
static_assert(codec::bandwidth_byte(bandwidth::bw_500) == 0x06);

// Spreading factor (DS table 13-47): the chip encoding is the SF number itself.
static_assert(codec::spreading_factor_byte(spreading_factor::sf7) == 7);
static_assert(codec::spreading_factor_byte(spreading_factor::sf12) == 12);

// Coding rate (DS table 13-49): 1..4 for cr_4_5..cr_4_8.
static_assert(codec::coding_rate_byte(coding_rate::cr_4_5) == 1);
static_assert(codec::coding_rate_byte(coding_rate::cr_4_8) == 4);

// Ramp-time buckets (DS table 13-41).
static_assert(codec::ramp_time_byte(ramp_time::us_10) == 0x00);
static_assert(codec::ramp_time_byte(ramp_time::us_40) == 0x02);
static_assert(codec::ramp_time_byte(ramp_time::us_200) == 0x04);
static_assert(codec::ramp_time_byte(ramp_time::us_800) == 0x05); // 0x06 is 1700 µs
static_assert(codec::ramp_time_byte(ramp_time::us_3400) == 0x07);

// CAD symbol enum values are the cadSymbolNum register bytes (DS table 13-72).
static_assert(std::to_underlying(sx126x::cad_symbols::sym_1) == 0x00);
static_assert(std::to_underlying(sx126x::cad_symbols::sym_2) == 0x01);
static_assert(std::to_underlying(sx126x::cad_symbols::sym_4) == 0x02);
static_assert(std::to_underlying(sx126x::cad_symbols::sym_8) == 0x03);
static_assert(std::to_underlying(sx126x::cad_symbols::sym_16) == 0x04);

// SetRfFrequency register value: reg = hz * 2^25 / 32 MHz.
// 915 MHz -> 0x39300000 (915.2 MHz would be 0x39333000; this is exactly 915.0).
static_assert(codec::freq_to_register(915'000'000) == 0x39300000u);
static_assert(codec::freq_to_register(868'000'000) == 0x36400000u);
static_assert(codec::freq_to_register(433'000'000) == 0x1B100000u);

// SetPacketParams packing (DS §13.4.6): preamble MSB/LSB, header, payload len, CRC, IQ.
static_assert(
    codec::pack_packet_params(
        lora_packet_params{
            .preamble_length = 8,
            .header = header_type::variable,
            .payload_length = 16,
            .crc_on = true,
            .invert_iq = false,
        }
    ) == std::array<uint8_t, 6>{0x00, 0x08, 0x00, 16, 0x01, 0x00}
);
static_assert(
    codec::pack_packet_params(
        lora_packet_params{
            .preamble_length = 0x1234,
            .header = header_type::fixed,
            .payload_length = 255,
            .crc_on = false,
            .invert_iq = true,
        }
    ) == std::array<uint8_t, 6>{0x12, 0x34, 0x01, 255, 0x00, 0x01}
);

// CalibrateImage band table (DS §9.2.1, table 9-2).
static_assert(codec::calibrate_image_bytes(915'000'000).f1 == 0xE1);
static_assert(codec::calibrate_image_bytes(915'000'000).f2 == 0xE9);
static_assert(codec::calibrate_image_bytes(868'000'000).f1 == 0xD7);
static_assert(codec::calibrate_image_bytes(868'000'000).f2 == 0xDB);
static_assert(codec::calibrate_image_bytes(780'000'000).f1 == 0xC1);
static_assert(codec::calibrate_image_bytes(490'000'000).f1 == 0x75);
static_assert(codec::calibrate_image_bytes(434'000'000).f1 == 0x6B);

// SetDIO3AsTCXOCtrl voltage byte (DS §13.3.6, table 13-35): index of the
// highest supported voltage not above the supplied mV (0=1.6V … 7=3.3V); below
// 1.6 V clamps to 0.
static_assert(codec::tcxo_voltage_byte(1500) == 0);
static_assert(codec::tcxo_voltage_byte(1600) == 0);
static_assert(codec::tcxo_voltage_byte(1700) == 1);
static_assert(codec::tcxo_voltage_byte(1750) == 1);
static_assert(codec::tcxo_voltage_byte(1800) == 2);
static_assert(codec::tcxo_voltage_byte(2200) == 3);
static_assert(codec::tcxo_voltage_byte(2400) == 4);
static_assert(codec::tcxo_voltage_byte(2700) == 5);
static_assert(codec::tcxo_voltage_byte(3000) == 6);
static_assert(codec::tcxo_voltage_byte(3300) == 7);
static_assert(codec::tcxo_voltage_byte(5000) == 7);

// GetPacketStatus (§13.5.3) / GetRssiInst (§13.5.4) decoding: RSSI bytes are
// -raw/2 dBm, SNR bytes are a signed quarter-dB value.
static_assert(codec::decode_rssi_byte(160) == -80_dBm);
static_assert(codec::decode_rssi_byte(161) == quanta::electro::centi_dbm(-8050));
static_assert(codec::decode_rssi_byte(0) == 0_dBm);
static_assert(codec::decode_packet_status(std::array<uint8_t, 3>{160, 20, 180}).rssi == -80_dBm);
static_assert(codec::decode_packet_status(std::array<uint8_t, 3>{160, 20, 180}).snr == 5_dB);

// SetRxDutyCycle (§13.1.7) step conversion: one step = 15.625 µs (= µs · 64 / 1000).
static_assert(codec::duty_cycle_steps(std::chrono::microseconds{1000}) == 64);
static_assert(codec::duty_cycle_steps(std::chrono::microseconds{15625}) == 1000);
static_assert(codec::duty_cycle_steps(std::chrono::microseconds{0}) == 0);
static_assert(codec::duty_cycle_steps(std::chrono::microseconds{-5}) == 0);
// Saturates the 24-bit period field (0xFFFFFF steps ≈ 262 s).
static_assert(codec::duty_cycle_steps(std::chrono::microseconds{300'000'000}) == 0xFFFFFF);

// SetRxDutyCycle byte layout: rxPeriod (MSB..LSB) then sleepPeriod (MSB..LSB).
// rx = 1000 µs → 64 = 0x000040; sleep = 15625 µs → 1000 = 0x0003E8.
static_assert(
    codec::pack_rx_duty_cycle(std::chrono::microseconds{1000}, std::chrono::microseconds{15625}) ==
    std::array<uint8_t, 6>{0x00, 0x00, 0x40, 0x00, 0x03, 0xE8}
);

// Per-variant output-power limits (DS §13.4.4 SetTxParams, table 13-21).
static_assert(codec::power_limits_for(sx126x::chip_variant::sx1261).min_dbm == -17);
static_assert(codec::power_limits_for(sx126x::chip_variant::sx1261).max_dbm == 15);
static_assert(codec::power_limits_for(sx126x::chip_variant::sx1262).min_dbm == -9);
static_assert(codec::power_limits_for(sx126x::chip_variant::sx1262).max_dbm == 22);
static_assert(codec::power_limits_for(sx126x::chip_variant::sx1268).max_dbm == 22);

// SX1261 +15 dBm needs the high-duty-cycle PA row and a +14 SetTxParams byte
// (SetTxParams only accepts -17..+14 on the SX1261). +14 and below use the
// standard row and pass the dBm through.
static_assert(codec::tx_power_config_for(sx126x::chip_variant::sx1261, 15).pa.pa_duty_cycle == 0x06);
static_assert(codec::tx_power_config_for(sx126x::chip_variant::sx1261, 15).power_byte == 14);
static_assert(codec::tx_power_config_for(sx126x::chip_variant::sx1261, 14).pa.pa_duty_cycle == 0x04);
static_assert(codec::tx_power_config_for(sx126x::chip_variant::sx1261, 14).power_byte == 14);
static_assert(codec::tx_power_config_for(sx126x::chip_variant::sx1261, 14).pa.device_sel == 0x01);

// SX1262/SX1268 use the +22 dBm high-power row and trim via SetTxParams.
static_assert(codec::tx_power_config_for(sx126x::chip_variant::sx1262, 22).pa.hp_max == 0x07);
static_assert(codec::tx_power_config_for(sx126x::chip_variant::sx1262, 14).power_byte == 14);
static_assert(codec::tx_power_config_for(sx126x::chip_variant::sx1268, 22).pa.device_sel == 0x00);

// =============================================================================
// Runtime tests
// =============================================================================

TEST_CASE("sx126x config defaults", "[idfxx][radio][sx126x]") {
    sx126x::config cfg{.cs = idfxx::gpio_10, .busy = idfxx::gpio_4, .dio1 = idfxx::gpio_5};
    TEST_ASSERT_EQUAL(sx126x::chip_variant::sx1262, cfg.variant);
    TEST_ASSERT_TRUE(cfg.cs == idfxx::gpio_10);
    TEST_ASSERT_FALSE(cfg.nreset.is_connected());
    TEST_ASSERT_TRUE(cfg.dio2_as_rf_switch);
    TEST_ASSERT_FALSE(cfg.tcxo.has_value());
    TEST_ASSERT_EQUAL(sx126x::regulator::ldo, cfg.regulator);
    // Cold start with the driver's standard DIO1 routing unless overridden.
    TEST_ASSERT_FALSE(cfg.dio1_mask.has_value());
    TEST_ASSERT_FALSE(cfg.longest_preamble.has_value());
    TEST_ASSERT_FALSE(cfg.warm_start);
}

TEST_CASE("cad_params defaults match SX126x datasheet recommendations", "[idfxx][radio][sx126x]") {
    sx126x::cad_params p{};
    // Default is 2 symbols = CAD_ON_2_SYMB (0x01), the recommended value.
    TEST_ASSERT_TRUE(p.symbols == sx126x::cad_symbols::sym_2);
    TEST_ASSERT_EQUAL_HEX8(0x01, std::to_underlying(p.symbols));
    TEST_ASSERT_EQUAL(22, p.det_peak);
    TEST_ASSERT_EQUAL(10, p.det_min);
}

TEST_CASE("freq_to_register matches the datasheet formula", "[idfxx][radio][sx126x]") {
    TEST_ASSERT_EQUAL_HEX32(0x39300000u, codec::freq_to_register(915'000'000));
    TEST_ASSERT_EQUAL_HEX32(0x36400000u, codec::freq_to_register(868'000'000));
}

TEST_CASE("calibrate_image_bytes selects the correct band", "[idfxx][radio][sx126x]") {
    auto us915 = codec::calibrate_image_bytes(915'000'000);
    TEST_ASSERT_EQUAL_HEX8(0xE1, us915.f1);
    TEST_ASSERT_EQUAL_HEX8(0xE9, us915.f2);
    auto eu868 = codec::calibrate_image_bytes(868'000'000);
    TEST_ASSERT_EQUAL_HEX8(0xD7, eu868.f1);
    TEST_ASSERT_EQUAL_HEX8(0xDB, eu868.f2);
}

TEST_CASE("calibrate_image_bytes brackets other frequencies", "[idfxx][radio][sx126x]") {
    using band = codec::image_cal_band;
    // The band edges belong to the bands.
    TEST_ASSERT_TRUE(codec::calibrate_image_bytes(430'000'000) == (band{0x6B, 0x6F}));
    TEST_ASSERT_TRUE(codec::calibrate_image_bytes(928'000'000) == (band{0xE1, 0xE9}));
    // Steps of 4 MHz: 169 MHz is in step 42, and 700 MHz starts step 175.
    TEST_ASSERT_TRUE(codec::calibrate_image_bytes(169'000'000) == (band{41, 44}));
    TEST_ASSERT_TRUE(codec::calibrate_image_bytes(700'000'000) == (band{174, 177}));
    for (uint64_t mhz = 150; mhz <= 960; ++mhz) {
        const auto cal = codec::calibrate_image_bytes(mhz * 1'000'000);
        TEST_ASSERT_TRUE(cal.f1 * 4u <= mhz && mhz <= cal.f2 * 4u);
    }
}

TEST_CASE("frequency_supported follows the range of each variant", "[idfxx][radio][sx126x]") {
    using enum sx126x::chip_variant;
    for (auto v : {sx1261, sx1262}) {
        TEST_ASSERT_FALSE(codec::frequency_supported(v, 149'999'999));
        TEST_ASSERT_TRUE(codec::frequency_supported(v, 150'000'000));
        TEST_ASSERT_TRUE(codec::frequency_supported(v, 960'000'000));
        TEST_ASSERT_FALSE(codec::frequency_supported(v, 960'000'001));
    }
    TEST_ASSERT_FALSE(codec::frequency_supported(sx1268, 409'999'999));
    TEST_ASSERT_TRUE(codec::frequency_supported(sx1268, 410'000'000));
    TEST_ASSERT_TRUE(codec::frequency_supported(sx1268, 810'000'000));
    TEST_ASSERT_FALSE(codec::frequency_supported(sx1268, 868'000'000));
}

TEST_CASE("the SX1261 uses a high PA duty cycle only above 400 MHz", "[idfxx][radio][sx126x]") {
    TEST_ASSERT_FALSE(codec::allows_high_pa_duty(169'000'000));
    TEST_ASSERT_FALSE(codec::allows_high_pa_duty(400'000'000));
    TEST_ASSERT_TRUE(codec::allows_high_pa_duty(433'000'000));
    // The power for every frequency stays within the limit below 400 MHz.
    auto safe = codec::tx_power_config_for(
        sx126x::chip_variant::sx1261, codec::sx1261_max_dbm_any_frequency
    );
    TEST_ASSERT_LESS_OR_EQUAL_HEX8(0x04, safe.pa.pa_duty_cycle);
}

TEST_CASE("duty_cycle_windows allows for the time between the windows", "[idfxx][radio][sx126x]") {
    using std::chrono::microseconds;
    constexpr microseconds rx{4000};
    constexpr microseconds sleep{16000};
    auto crystal = codec::duty_cycle_windows(rx, sleep, microseconds{0});
    TEST_ASSERT_EQUAL_INT32(4000, static_cast<int32_t>(crystal.rx_period.count()));
    TEST_ASSERT_EQUAL_INT32(15000, static_cast<int32_t>(crystal.sleep_period.count()));

    auto tcxo = codec::duty_cycle_windows(rx, sleep, microseconds{5001});
    TEST_ASSERT_EQUAL_INT32(9999, static_cast<int32_t>(tcxo.sleep_period.count()));
    // The time that the chip receives after a preamble does not depend on the TCXO.
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(
        static_cast<int32_t>((2 * crystal.rx_period + crystal.sleep_period).count()),
        static_cast<int32_t>((2 * tcxo.rx_period + tcxo.sleep_period).count())
    );

    // The shortest sleep window of rx_duty_cycle_for() is not too short for the chip.
    auto shortest = codec::duty_cycle_windows(rx, default_min_rx_sleep, microseconds{0});
    TEST_ASSERT_EQUAL_UINT32(1, codec::duty_cycle_steps(shortest.sleep_period));
}

TEST_CASE("reception_clear_mask leaves the IRQs of the worker", "[idfxx][radio][sx126x]") {
    // Only rx_done is on DIO1, as in a leave_pending listen.
    const auto pending = codec::reception_clear_mask(codec::irq_bit_rx_done);
    TEST_ASSERT_BITS_HIGH(codec::irq_bit_header_err | codec::irq_bit_preamble_detected, pending);
    TEST_ASSERT_BITS_LOW(codec::irq_bit_rx_done | codec::irq_bit_crc_err, pending);
    // A header error on DIO1 belongs to the worker, which posts its event.
    const auto routed = codec::reception_clear_mask(codec::irq_bit_header_err);
    TEST_ASSERT_BITS_LOW(codec::irq_bit_header_err, routed);
}

TEST_CASE("duty_cycle_steps converts to 15.625 us steps", "[idfxx][radio][sx126x]") {
    TEST_ASSERT_EQUAL_UINT32(64, codec::duty_cycle_steps(std::chrono::microseconds{1000}));
    TEST_ASSERT_EQUAL_UINT32(1000, codec::duty_cycle_steps(std::chrono::microseconds{15625}));
    TEST_ASSERT_EQUAL_UINT32(0, codec::duty_cycle_steps(std::chrono::microseconds{0}));
    TEST_ASSERT_EQUAL_HEX32(0xFFFFFF, codec::duty_cycle_steps(std::chrono::microseconds{300'000'000}));
}

TEST_CASE("pack_rx_duty_cycle lays out rx then sleep, MSB first", "[idfxx][radio][sx126x]") {
    auto p = codec::pack_rx_duty_cycle(std::chrono::microseconds{1000}, std::chrono::microseconds{15625});
    const std::array<uint8_t, 6> expected{0x00, 0x00, 0x40, 0x00, 0x03, 0xE8};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected.data(), p.data(), expected.size());
}

TEST_CASE("rf_switch_for drives and holds the RF-switch pins for each mode", "[idfxx][radio][sx126x]") {
    constexpr auto tx = codec::rf_switch_for(chip_mode::tx);
    TEST_ASSERT_FALSE(tx.rxen);
    TEST_ASSERT_TRUE(tx.txen);
    TEST_ASSERT_FALSE(tx.hold);
    for (auto mode : {chip_mode::rx, chip_mode::cad}) {
        auto sw = codec::rf_switch_for(mode);
        TEST_ASSERT_TRUE(sw.rxen);
        TEST_ASSERT_FALSE(sw.txen);
        TEST_ASSERT_TRUE(sw.hold);
    }
    for (auto mode : {chip_mode::stdby, chip_mode::sleep}) {
        auto sw = codec::rf_switch_for(mode);
        TEST_ASSERT_FALSE(sw.rxen);
        TEST_ASSERT_FALSE(sw.txen);
        TEST_ASSERT_TRUE(sw.hold);
    }
}

TEST_CASE("next_reception follows a packet from preamble to its end", "[idfxx][radio][sx126x]") {
    constexpr uint16_t preamble = codec::irq_bit_preamble_detected;
    constexpr uint16_t header = codec::irq_bit_header_valid;
    constexpr std::array<uint16_t, 4> ends{
        codec::irq_bit_rx_done,
        codec::irq_bit_crc_err,
        codec::irq_bit_header_err,
        codec::irq_bit_timeout,
    };
    constexpr uint16_t rx_done = codec::irq_bit_rx_done;

    // No bits leave the state unchanged.
    for (auto r : {reception::none, reception::preamble, reception::header}) {
        TEST_ASSERT_TRUE(codec::next_reception(r, 0) == r);
    }
    // Bits that the state does not follow leave it unchanged.
    constexpr uint16_t tx_and_cad = std::to_underlying(sx126x::irq_flag::tx_done) |
                                    std::to_underlying(sx126x::irq_flag::cad_done) |
                                    std::to_underlying(sx126x::irq_flag::cad_detected);
    TEST_ASSERT_TRUE(
        codec::next_reception(reception::preamble, tx_and_cad) == reception::preamble
    );

    // Explicit header: none -> preamble -> header -> none.
    TEST_ASSERT_TRUE(codec::next_reception(reception::none, preamble) == reception::preamble);
    TEST_ASSERT_TRUE(codec::next_reception(reception::preamble, preamble) == reception::preamble);
    TEST_ASSERT_TRUE(codec::next_reception(reception::preamble, header) == reception::header);
    TEST_ASSERT_TRUE(codec::next_reception(reception::none, header) == reception::header);
    TEST_ASSERT_TRUE(
        codec::next_reception(reception::none, preamble | header) == reception::header
    );
    TEST_ASSERT_TRUE(codec::next_reception(reception::header, header) == reception::header);
    TEST_ASSERT_TRUE(codec::next_reception(reception::header, rx_done) == reception::none);

    // A preamble does not move the state back from header.
    TEST_ASSERT_TRUE(codec::next_reception(reception::header, preamble) == reception::header);

    // Fixed-length header: no header_valid, so preamble goes straight to none.
    TEST_ASSERT_TRUE(codec::next_reception(reception::preamble, rx_done) == reception::none);

    // Every packet end returns to none from every state, also when the same read holds the
    // start bits.
    for (auto end : ends) {
        for (auto r : {reception::none, reception::preamble, reception::header}) {
            TEST_ASSERT_TRUE(codec::next_reception(r, end) == reception::none);
            TEST_ASSERT_TRUE(codec::next_reception(r, end | preamble) == reception::none);
            TEST_ASSERT_TRUE(codec::next_reception(r, end | header) == reception::none);
            TEST_ASSERT_TRUE(codec::next_reception(r, end | preamble | header) == reception::none);
        }
    }
}

TEST_CASE("preamble_window covers the preamble and the header", "[idfxx][radio][sx126x]") {
    using std::chrono::microseconds;
    // SF7 at 125 kHz: 1024 us symbols. An 8-symbol preamble, 4.25 symbols of sync word and start
    // of frame, 8 header symbols and a 2-symbol margin are 22.25 symbols.
    constexpr lora_modulation sf7{};
    constexpr lora_packet_params variable{};
    static_assert(codec::preamble_window(sf7, variable, 0) == microseconds{22'784});
    TEST_ASSERT_TRUE(codec::preamble_window(sf7, variable, 0) == microseconds{22'784});

    // SF11 at 500 kHz: 4096 us symbols. A 400-symbol preamble gives 412.25 + 2 symbols.
    constexpr lora_modulation sf11{.sf = spreading_factor::sf11, .bw = bandwidth::bw_500};
    constexpr lora_packet_params long_preamble{.preamble_length = 400};
    TEST_ASSERT_TRUE(codec::preamble_window(sf11, long_preamble, 0) == microseconds{1'696'768});

    // 41.7 kHz is exactly 125/3 kHz: three times the 125 kHz window.
    constexpr lora_modulation sf7_41_7{.bw = bandwidth::bw_41_7};
    TEST_ASSERT_TRUE(codec::preamble_window(sf7_41_7, variable, 0) == microseconds{3 * 22'784});

    // The longer of the override and the packet params' preamble length applies.
    TEST_ASSERT_TRUE(codec::preamble_window(sf11, variable, 400) == microseconds{1'696'768});
    TEST_ASSERT_TRUE(codec::preamble_window(sf11, long_preamble, 8) == microseconds{1'696'768});

    // A fixed-length header has no header IRQ: the window covers the whole packet.
    constexpr lora_packet_params fixed{.header = header_type::fixed, .payload_length = 32};
    TEST_ASSERT_TRUE(
        codec::preamble_window(sf7, fixed, 0) == time_on_air(sf7, fixed, 32) + microseconds{2'048}
    );
    constexpr lora_packet_params fixed_long{
        .preamble_length = 400, .header = header_type::fixed, .payload_length = 32
    };
    TEST_ASSERT_TRUE(
        codec::preamble_window(sf11, fixed, 400) ==
        time_on_air(sf11, fixed_long, 32) + microseconds{8'192}
    );
}

TEST_CASE(
    "next_reception_progress expires a preamble that no header follows", "[idfxx][radio][sx126x]"
) {
    using std::chrono::microseconds;
    using progress = codec::reception_progress;
    constexpr uint16_t preamble = codec::irq_bit_preamble_detected;
    constexpr uint16_t header = codec::irq_bit_header_valid;
    constexpr uint16_t rx_done = codec::irq_bit_rx_done;
    constexpr std::optional<microseconds> window{microseconds{1'000}};
    // A time point `us` microseconds after the clock's epoch.
    constexpr auto at = [](int64_t us) {
        return std::chrono::steady_clock::time_point{microseconds{us}};
    };

    // A new preamble starts the deadline at the read.
    auto p = codec::next_reception_progress({}, preamble, 0, at(5'000), window);
    TEST_ASSERT_TRUE(p == (progress{reception::preamble, at(6'000), true}));

    // Reads that find the same uncleared IRQ keep the deadline, then the stage returns to none.
    p = codec::next_reception_progress(p, preamble, 0, at(5'999), window);
    TEST_ASSERT_TRUE(p == (progress{reception::preamble, at(6'000), true}));
    p = codec::next_reception_progress(p, preamble, 0, at(6'000), window);
    TEST_ASSERT_TRUE(p.stage == reception::none);
    // The same IRQ does not bring the stage back.
    p = codec::next_reception_progress(p, preamble, 0, at(7'000), window);
    TEST_ASSERT_TRUE(p.stage == reception::none);

    // An IRQ that the previous read cleared and that is set again is a new detection, and it
    // starts the deadline again.
    p = codec::next_reception_progress({}, preamble, preamble, at(0), window);
    TEST_ASSERT_TRUE(p == (progress{reception::preamble, at(1'000), false}));
    p = codec::next_reception_progress(p, 0, 0, at(500), window);
    TEST_ASSERT_TRUE(p == (progress{reception::preamble, at(1'000), false}));
    p = codec::next_reception_progress(p, preamble, preamble, at(900), window);
    TEST_ASSERT_TRUE(p == (progress{reception::preamble, at(1'900), false}));

    // A header that a read finds after the deadline wins over the expiry, and the header stage
    // does not expire.
    p = codec::next_reception_progress({}, preamble, preamble, at(0), window);
    p = codec::next_reception_progress(p, header, header, at(5'000), window);
    TEST_ASSERT_TRUE(p.stage == reception::header);
    p = codec::next_reception_progress(p, 0, 0, at(9'000), window);
    TEST_ASSERT_TRUE(p.stage == reception::header);
    p = codec::next_reception_progress(p, rx_done, rx_done, at(9'500), window);
    TEST_ASSERT_TRUE(p.stage == reception::none);

    // Without a window, the driver does not know the modulation, and the stage does not expire.
    p = codec::next_reception_progress({}, preamble, preamble, at(0), std::nullopt);
    p = codec::next_reception_progress(p, 0, 0, at(60'000'000), std::nullopt);
    TEST_ASSERT_TRUE(p.stage == reception::preamble);
}

TEST_CASE("status_is_rx reads the chip mode from a status byte", "[idfxx][radio][sx126x]") {
    // Chip mode in bits 6:4 (table 13-76). The command status in bits 3:1 does not count.
    TEST_ASSERT_TRUE(codec::status_is_rx(0x50));
    TEST_ASSERT_TRUE(codec::status_is_rx(0x54));
    TEST_ASSERT_TRUE(codec::status_is_rx(0xD2));
    TEST_ASSERT_FALSE(codec::status_is_rx(0x20)); // STBY_RC
    TEST_ASSERT_FALSE(codec::status_is_rx(0x30)); // STBY_XOSC
    TEST_ASSERT_FALSE(codec::status_is_rx(0x60)); // TX
    TEST_ASSERT_FALSE(codec::status_is_rx(0x00));
    TEST_ASSERT_FALSE(codec::status_is_rx(0xFF));
}

TEST_CASE("decode_irq_status reads the IRQ register, MSB first", "[idfxx][radio][sx126x]") {
    TEST_ASSERT_EQUAL_HEX16(0x0243, codec::decode_irq_status({0x02, 0x43}));
}

TEST_CASE("edge_ends_packet takes an edge only for rx_done alone on DIO1", "[idfxx][radio][sx126x]") {
    constexpr uint16_t rx_done = codec::irq_bit_rx_done;
    constexpr uint16_t crc_err = codec::irq_bit_crc_err;
    constexpr uint16_t preamble = codec::irq_bit_preamble_detected;
    constexpr uint16_t header = codec::irq_bit_header_valid;
    constexpr uint16_t on_dio1 = rx_done | crc_err | preamble | header | codec::irq_bit_timeout;

    // rx_done alone raised the edge.
    TEST_ASSERT_TRUE(codec::edge_ends_packet(200, rx_done, on_dio1));
    // crc_err comes with rx_done and does not change which IRQ raised the edge.
    TEST_ASSERT_TRUE(codec::edge_ends_packet(200, rx_done | crc_err, on_dio1));
    // IRQs that are not on DIO1 raise no edge.
    TEST_ASSERT_TRUE(codec::edge_ends_packet(200, rx_done | preamble | header, rx_done));

    // No edge since the last reset of the IRQs on DIO1.
    TEST_ASSERT_FALSE(codec::edge_ends_packet(codec::no_edge, rx_done, on_dio1));
    // An earlier IRQ on DIO1 in the same read raised the edge.
    TEST_ASSERT_FALSE(codec::edge_ends_packet(200, rx_done | preamble, on_dio1));
    TEST_ASSERT_FALSE(codec::edge_ends_packet(200, rx_done | header, on_dio1));
    // rx_done is not on DIO1, so it raised no edge.
    TEST_ASSERT_FALSE(codec::edge_ends_packet(200, rx_done, preamble | header));
    // The read holds no rx_done.
    TEST_ASSERT_FALSE(codec::edge_ends_packet(200, preamble, on_dio1));
    TEST_ASSERT_FALSE(codec::edge_ends_packet(200, 0, on_dio1));
}

TEST_CASE(
    "edge_is_latest_packet rejects an edge that a later packet could follow",
    "[idfxx][radio][sx126x]"
) {
    using namespace std::chrono_literals;
    // A later packet ends no sooner than its shortest time on air after the edge.
    TEST_ASSERT_TRUE(codec::edge_is_latest_packet(1000, 1000, 10ms));
    TEST_ASSERT_TRUE(codec::edge_is_latest_packet(1000, 10999, 10ms));
    TEST_ASSERT_FALSE(codec::edge_is_latest_packet(1000, 11000, 10ms));
    TEST_ASSERT_FALSE(codec::edge_is_latest_packet(1000, 50000, 10ms));
}

TEST_CASE(
    "min_time_on_air takes no preamble, CR 4/5, no CRC and an implicit header",
    "[idfxx][radio][sx126x]"
) {
    using namespace idfxx::radio;
    const lora_modulation mod{
        .sf = spreading_factor::sf9, .bw = bandwidth::bw_125, .cr = coding_rate::cr_4_8
    };
    const lora_packet_params shortest{
        .preamble_length = 0, .header = header_type::fixed, .crc_on = false
    };
    lora_modulation cr45 = mod;
    cr45.cr = coding_rate::cr_4_5;
    for (size_t length : {size_t{0}, size_t{1}, size_t{20}, size_t{255}}) {
        const auto bound = codec::min_time_on_air(mod, length);
        TEST_ASSERT_TRUE(bound == time_on_air(cr45, shortest, length));
        // Any packet of the same length that the chip can receive takes at least as long.
        const lora_packet_params typical{.preamble_length = 6};
        TEST_ASSERT_TRUE(bound <= time_on_air(mod, typical, length));
        TEST_ASSERT_TRUE(bound <= time_on_air(mod, shortest, length));
    }
}

TEST_CASE(
    "pack_dio_irq_params lays out the IRQ and DIO1 masks, MSB first", "[idfxx][radio][sx126x]"
) {
    auto p = codec::pack_dio_irq_params(0x0257, 0x0243);
    const std::array<uint8_t, 8> expected{0x02, 0x57, 0x02, 0x43, 0x00, 0x00, 0x00, 0x00};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected.data(), p.data(), expected.size());
}

TEST_CASE(
    "the chip records every IRQ that the driver handles, whatever the DIO1 mask",
    "[idfxx][radio][sx126x]"
) {
    constexpr uint16_t preamble = codec::irq_bit_preamble_detected;
    constexpr uint16_t header = codec::irq_bit_header_valid;
    auto irq_mask = [](const std::array<uint8_t, 8>& p) {
        return static_cast<uint16_t>((p[0] << 8) | p[1]);
    };
    auto dio1_mask = [](const std::array<uint8_t, 8>& p) {
        return static_cast<uint16_t>((p[2] << 8) | p[3]);
    };

    // The recorded IRQs are the DIO1 default plus header_valid.
    TEST_ASSERT_EQUAL_HEX16(codec::default_irq_mask | header, codec::recorded_irq_mask);

    // Default DIO1 mask: the chip records the default plus header_valid, and DIO1 rises for the
    // default only.
    auto def = codec::pack_dio_irq_params(codec::recorded_irq_mask, codec::default_irq_mask);
    TEST_ASSERT_EQUAL_HEX16(codec::recorded_irq_mask, irq_mask(def));
    TEST_ASSERT_EQUAL_HEX16(codec::default_irq_mask, dio1_mask(def));

    // Wake-on-radio: preamble_detected off DIO1 is still recorded.
    constexpr uint16_t wake_on_radio = codec::default_irq_mask & ~preamble;
    auto wor = codec::pack_dio_irq_params(codec::recorded_irq_mask, wake_on_radio);
    TEST_ASSERT_EQUAL_HEX16(codec::recorded_irq_mask, irq_mask(wor));
    TEST_ASSERT_EQUAL_HEX16(wake_on_radio, dio1_mask(wor));
    TEST_ASSERT_EQUAL_HEX16(0, dio1_mask(wor) & preamble);

    // A DIO1 mask with an IRQ that the driver does not handle: the chip records it too, so that
    // DIO1 rises for it.
    constexpr uint16_t with_timeout = codec::default_irq_mask | codec::irq_bit_timeout;
    auto tmo = codec::pack_dio_irq_params(codec::recorded_irq_mask, with_timeout);
    TEST_ASSERT_EQUAL_HEX16(codec::recorded_irq_mask | codec::irq_bit_timeout, irq_mask(tmo));
    TEST_ASSERT_EQUAL_HEX16(with_timeout, dio1_mask(tmo));
}

// =============================================================================
// Hardware-dependent tests: chip presence with nothing attached
//
// Use the pins the SPI hardware tests already treat as unpopulated. BUSY is
// pulled low to model the absent-chip case in which the line reads "ready".
// Without the presence check, bring-up can succeed in this case even though no
// chip is attached. The driver only sets the pin's direction, so the pull
// persists. GPIO 4/5 are free inputs on the test board.
// =============================================================================

namespace {

// A failed assertion longjmps out of the test, and destructors do not run. The bus and the radio
// are held here instead, and release_held() runs after every test, so that a failed test does not
// leave SPI2 claimed or the GPIO ISR service installed for the tests after it.
std::optional<idfxx::spi::master_bus>& held_bus() {
    static std::optional<idfxx::spi::master_bus> bus;
    return bus;
}

std::optional<idfxx::result<sx126x>>& held_radio() {
    static std::optional<idfxx::result<sx126x>> radio;
    return radio;
}

// Whether the running test installed the GPIO ISR service.
bool& isr_service_installed() {
    static bool installed = false;
    return installed;
}

// The event loop that the radio under test posts to.
std::optional<idfxx::user_event_loop>& held_loop() {
    static std::optional<idfxx::user_event_loop> loop;
    return loop;
}

void release_held() {
    held_radio().reset();
    held_loop().reset();
    held_bus().reset();
    // A driver that leaves the chip alone holds CS when it is destroyed.
    idfxx::gpio cs = idfxx::gpio_10;
    cs.try_hold_disable();
    if (isr_service_installed()) {
        isr_service_installed() = false;
        idfxx::gpio::uninstall_isr_service();
    }
}

// Returns a bus on SPI2 with no device attached. It stays held until the test ends.
idfxx::spi::master_bus& make_unpopulated_bus() {
    idfxx::test::run_after_each_test(&release_held);

    idfxx::spi::bus_config cfg{};
    cfg.mosi = idfxx::gpio_11;
    cfg.miso = idfxx::gpio_13;
    cfg.sclk = idfxx::gpio_12;
    auto r = idfxx::spi::master_bus::make(idfxx::spi::host_device::spi2, idfxx::spi::dma_chan::ch_auto, cfg);
    TEST_ASSERT_TRUE(r.has_value());
    return held_bus().emplace(std::move(*r));
}

sx126x::config no_chip_config() {
    idfxx::gpio busy = idfxx::gpio_4;
    TEST_ASSERT_TRUE(busy.try_set_pull_mode(idfxx::gpio::pull_mode::pulldown).has_value());
    // DIO1 is pulled low too, so that no edge starts the worker and completes an operation.
    idfxx::gpio dio1 = idfxx::gpio_5;
    TEST_ASSERT_TRUE(dio1.try_set_pull_mode(idfxx::gpio::pull_mode::pulldown).has_value());
    return {
        .cs = idfxx::gpio_10,
        .busy = busy,
        .dio1 = dio1,
        .nreset = idfxx::gpio::nc(),
    };
}

// The driver installs a DIO1 ISR, which needs the GPIO ISR service. The guard installs the service
// if it is not installed yet. release_held() uninstalls it after the test, after the radio is
// destroyed.
struct isr_service_guard {
    isr_service_guard() {
        idfxx::test::run_after_each_test(&release_held);
        if (idfxx::gpio::try_install_isr_service().has_value()) {
            isr_service_installed() = true;
        }
    }
};

// Returns a warm-started radio on a bus with no chip attached. It stays held until the test ends.
// For a test that needs other configuration, or the bus, construct the radio in the test.
idfxx::result<sx126x>& make_warm_radio() {
    isr_service_guard isr;
    auto& bus = make_unpopulated_bus();
    auto cfg = no_chip_config();
    cfg.warm_start = true;
    auto& radio = held_radio().emplace(sx126x::make(bus, cfg));
    TEST_ASSERT_TRUE(radio.has_value());
    return radio;
}

} // namespace

TEST_CASE("sx126x::make with no chip attached reports not_found", "[idfxx][radio][sx126x][hw]") {
    isr_service_guard isr;
    auto& bus = make_unpopulated_bus();
    auto& radio = held_radio().emplace(sx126x::make(bus, no_chip_config()));
    TEST_ASSERT_FALSE(radio.has_value());
    TEST_ASSERT_TRUE(radio.error() == idfxx::errc::not_found);
}

TEST_CASE("sx126x::try_probe with no chip attached reports not_found", "[idfxx][radio][sx126x][hw]") {
    // A warm start issues no SPI traffic, so construction succeeds without a
    // chip. The explicit probe then reports that the chip is missing.
    auto& radio = make_warm_radio();
    auto probed = radio->try_probe();
    TEST_ASSERT_FALSE(probed.has_value());
    TEST_ASSERT_TRUE(probed.error() == idfxx::errc::not_found);
}

TEST_CASE("sx126x escape hatch rejects frames longer than one transfer", "[idfxx][radio][sx126x][hw]") {
    // A warm start issues no SPI traffic, and oversized frames are rejected
    // before any transfer, so no chip is needed.
    auto& radio = make_warm_radio();

    std::array<std::byte, 300> big{};
    auto wc = radio->try_write_command(0x8F, big);
    TEST_ASSERT_FALSE(wc.has_value());
    TEST_ASSERT_TRUE(wc.error() == idfxx::errc::invalid_arg);
    auto rc = radio->try_read_command(0x15, big);
    TEST_ASSERT_FALSE(rc.has_value());
    TEST_ASSERT_TRUE(rc.error() == idfxx::errc::invalid_arg);
    auto wr = radio->try_write_register(0x0740, big);
    TEST_ASSERT_FALSE(wr.has_value());
    TEST_ASSERT_TRUE(wr.error() == idfxx::errc::invalid_arg);
    auto rr = radio->try_read_register(0x0740, big);
    TEST_ASSERT_FALSE(rr.has_value());
    TEST_ASSERT_TRUE(rr.error() == idfxx::errc::invalid_arg);
    auto wb = radio->try_write_buffer(0, big);
    TEST_ASSERT_FALSE(wb.has_value());
    TEST_ASSERT_TRUE(wb.error() == idfxx::errc::invalid_arg);
    auto rb = radio->try_read_buffer(0, big);
    TEST_ASSERT_FALSE(rb.has_value());
    TEST_ASSERT_TRUE(rb.error() == idfxx::errc::invalid_arg);
}

TEST_CASE("sx126x reports no reception when it is not receiving", "[idfxx][radio][sx126x][hw]") {
    // A warm-started driver does not know whether the chip is listening, so it reports none
    // without SPI traffic until it starts a receive. No chip is needed.
    auto& radio = make_warm_radio();

    auto r = radio->try_reception_state();
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_TRUE(*r == reception::none);
}

TEST_CASE(
    "sx126x starts a listen only from standby or another listen", "[idfxx][radio][sx126x][hw]"
) {
    // The commands clock their frames onto the unpopulated bus, and BUSY reads low, so no chip is
    // needed.
    auto& radio = make_warm_radio();

    // A single-shot receive owns the radio until it ends.
    std::array<std::byte, 16> buf{};
    auto rx = radio->try_start_receive(buf);
    TEST_ASSERT_TRUE(rx.has_value());
    auto during_rx = radio->try_start_listening();
    TEST_ASSERT_FALSE(during_rx.has_value());
    TEST_ASSERT_TRUE(during_rx.error() == idfxx::errc::invalid_state);

    // From standby, and again while listening.
    TEST_ASSERT_TRUE(radio->try_standby().has_value());
    TEST_ASSERT_TRUE(radio->try_start_listening().has_value());
    TEST_ASSERT_TRUE(radio->current_mode() == idfxx::radio::chip_mode::rx);
    TEST_ASSERT_TRUE(radio->try_start_listening().has_value());
    TEST_ASSERT_TRUE(radio->current_mode() == idfxx::radio::chip_mode::rx);
    TEST_ASSERT_TRUE(radio->try_standby().has_value());
}

TEST_CASE(
    "sx126x completes a canceled operation with operation_canceled", "[idfxx][radio][sx126x][hw]"
) {
    // The commands clock their frames onto the unpopulated bus, and BUSY reads low, so no chip is
    // needed. No packet arrives, so only a cancel completes a receive.
    auto& radio = make_warm_radio();
    std::array<std::byte, 16> buf{};

    // Standby cancels the receive.
    auto by_standby = radio->try_start_receive(buf);
    TEST_ASSERT_TRUE(by_standby.has_value());
    TEST_ASSERT_TRUE(radio->try_standby().has_value());
    auto standby_result = by_standby->try_wait_for(std::chrono::milliseconds{0});
    TEST_ASSERT_FALSE(standby_result.has_value());
    TEST_ASSERT_TRUE(standby_result.error() == std::errc::operation_canceled);

    // A blocking receive that times out cancels its operation, and reports the timeout.
    auto timed = radio->try_receive(buf, std::chrono::milliseconds{20});
    TEST_ASSERT_FALSE(timed.has_value());
    TEST_ASSERT_TRUE(timed.error() == idfxx::errc::timeout);

    // Sleep cancels the receive.
    auto by_sleep = radio->try_start_receive(buf);
    TEST_ASSERT_TRUE(by_sleep.has_value());
    TEST_ASSERT_TRUE(radio->try_sleep().has_value());
    auto sleep_result = by_sleep->try_wait_for(std::chrono::milliseconds{0});
    TEST_ASSERT_FALSE(sleep_result.has_value());
    TEST_ASSERT_TRUE(sleep_result.error() == std::errc::operation_canceled);
    TEST_ASSERT_TRUE(radio->current_mode() == idfxx::radio::chip_mode::sleep);

    // A radio that sleeps can be put to sleep again, in either mode.
    TEST_ASSERT_TRUE(radio->try_sleep().has_value());
    TEST_ASSERT_TRUE(radio->try_sleep(sx126x::sleep_mode::cold).has_value());
    TEST_ASSERT_TRUE(radio->current_mode() == idfxx::radio::chip_mode::sleep);
    TEST_ASSERT_TRUE(radio->try_standby().has_value());

    // Sleep cancels a transmit.
    auto transmit = radio->try_start_transmit(buf);
    TEST_ASSERT_TRUE(transmit.has_value());
    TEST_ASSERT_TRUE(radio->try_sleep().has_value());
    auto transmit_result = transmit->try_wait_for(std::chrono::milliseconds{0});
    TEST_ASSERT_FALSE(transmit_result.has_value());
    TEST_ASSERT_TRUE(transmit_result.error() == std::errc::operation_canceled);
    TEST_ASSERT_TRUE(radio->try_standby().has_value());

    // Destroying the driver cancels the receive. The future outlives the driver.
    auto by_teardown = radio->try_start_receive(buf);
    TEST_ASSERT_TRUE(by_teardown.has_value());
    held_radio().reset();
    auto teardown_result = by_teardown->try_wait_for(std::chrono::milliseconds{0});
    TEST_ASSERT_FALSE(teardown_result.has_value());
    TEST_ASSERT_TRUE(teardown_result.error() == std::errc::operation_canceled);
}

TEST_CASE("sx126x buffer access is limited to the 256-byte data buffer", "[idfxx][radio][sx126x][hw]") {
    // A warm start issues no SPI traffic, and oversized accesses are rejected
    // before any transfer, so no chip is needed. The accepted full-buffer
    // accesses below clock their frames onto the unpopulated bus.
    auto& radio = make_warm_radio();

    // 257 bytes still fit one frame, but not the chip's data buffer.
    std::array<std::byte, 257> over{};
    auto wb = radio->try_write_buffer(0, over);
    TEST_ASSERT_FALSE(wb.has_value());
    TEST_ASSERT_TRUE(wb.error() == idfxx::errc::invalid_arg);
    auto rb = radio->try_read_buffer(0, over);
    TEST_ASSERT_FALSE(rb.has_value());
    TEST_ASSERT_TRUE(rb.error() == idfxx::errc::invalid_arg);

    // The full buffer is accepted, from any offset.
    std::array<std::byte, 256> full{};
    auto wf = radio->try_write_buffer(0x80, full);
    TEST_ASSERT_FALSE(!wf.has_value() && wf.error() == idfxx::errc::invalid_arg);
    auto rf = radio->try_read_buffer(0x80, full);
    TEST_ASSERT_FALSE(!rf.has_value() && rf.error() == idfxx::errc::invalid_arg);
}

namespace {

// No other test drives these pins. GPIO 6 is an RTC pad on esp32s3 and a digital pad on esp32c3.
// On esp32s3, txen is GPIO 44, a digital pad, because digital pads use a different hold path.
constexpr idfxx::gpio test_rxen = idfxx::gpio_6;
#if CONFIG_IDF_TARGET_ESP32S3
constexpr idfxx::gpio test_txen = idfxx::gpio_44;
#else
constexpr idfxx::gpio test_txen = idfxx::gpio_7;
#endif

void release_test_rf_pins() {
    for (idfxx::gpio pin : {test_rxen, test_txen}) {
        pin.try_hold_disable();
        pin.try_set_direction(idfxx::gpio::mode::disable);
    }
}

} // namespace

TEST_CASE("sx126x holds the RF-switch pins and releases them when destroyed", "[idfxx][radio][sx126x][hw]") {
    isr_service_guard isr;
    idfxx::test::run_after_each_test(&release_test_rf_pins);
    auto& bus = make_unpopulated_bus();
    const std::array<idfxx::gpio, 2> pins{test_rxen, test_txen};
    for (auto pin : pins) {
        pin.set_level(idfxx::gpio::level::low);
    }
    // A warm start issues no SPI traffic, so construction succeeds without a chip.
    auto cfg = no_chip_config();
    cfg.warm_start = true;
    cfg.rxen = test_rxen;
    cfg.txen = test_txen;
    auto& radio = held_radio().emplace(sx126x::make(bus, cfg));
    TEST_ASSERT_TRUE(radio.has_value());
    // The driver now controls the chip, so the destructor releases the pins.
    TEST_ASSERT_TRUE(radio->try_standby().has_value());

    // A held pad keeps its configuration and its level. Its input stays disabled, so the pin
    // reads low although its output is now set high.
    for (auto pin : pins) {
        TEST_ASSERT_TRUE(pin.try_set_direction(idfxx::gpio::mode::input_output).has_value());
        pin.set_level(idfxx::gpio::level::high);
        TEST_ASSERT_TRUE(pin.get_level() == idfxx::gpio::level::low);
    }

    // The destructor releases the pins, so that the input-output mode set above takes effect.
    held_radio().reset();
    for (auto pin : pins) {
        TEST_ASSERT_TRUE(pin.get_level() == idfxx::gpio::level::low);
        pin.set_level(idfxx::gpio::level::high);
        TEST_ASSERT_TRUE(pin.get_level() == idfxx::gpio::level::high);
    }
}

namespace {

constexpr rx_duty_cycle test_cycle{std::chrono::milliseconds{10}, std::chrono::milliseconds{50}};

// With no chip attached, a pull-up on MISO makes every read return ones: each IRQ is set, and a
// received packet fails its CRC check. With the pull-down, no IRQ is set.
void set_miso_pull(idfxx::gpio::pull_mode mode) {
    idfxx::gpio miso = idfxx::gpio_13;
    TEST_ASSERT_TRUE(miso.try_set_pull_mode(mode).has_value());
}

// Raises DIO1 with every IRQ set, as if a packet had arrived.
void raise_dio1() {
    set_miso_pull(idfxx::gpio::pull_mode::pullup);
    idfxx::gpio dio1 = idfxx::gpio_5;
    TEST_ASSERT_TRUE(dio1.try_set_pull_mode(idfxx::gpio::pull_mode::pullup).has_value());
}

void lower_dio1() {
    set_miso_pull(idfxx::gpio::pull_mode::pulldown);
    idfxx::gpio dio1 = idfxx::gpio_5;
    TEST_ASSERT_TRUE(dio1.try_set_pull_mode(idfxx::gpio::pull_mode::pulldown).has_value());
}

// Longer than the worker's 1 s poll.
constexpr auto past_poll = std::chrono::milliseconds{1300};

} // namespace

TEST_CASE("sx126x leaves a packet pending in the chip on request", "[idfxx][radio][sx126x][hw]") {
    auto& radio = make_warm_radio();
    lower_dio1();

    // Without the tag, the worker handles the packet and parks the driver in standby.
    TEST_ASSERT_TRUE(radio->try_start_listening(test_cycle).has_value());
    raise_dio1();
    idfxx::delay(past_poll);
    TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::stdby);

    // With the tag, neither the DIO1 edge nor the poll makes the worker handle it.
    lower_dio1();
    TEST_ASSERT_TRUE(radio->try_start_listening(test_cycle, sx126x::leave_pending).has_value());
    TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::rx);
    // Nothing is pending, so the listen goes on.
    auto none = radio->try_adopt_pending();
    TEST_ASSERT_TRUE(none.has_value());
    TEST_ASSERT_FALSE(none->has_value());
    // The level interrupt must not run the ISR without end while the packet is pending.
    raise_dio1();
    idfxx::delay(past_poll);
    TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::rx);

    // The packet is still there to adopt. Its CRC check fails, and the listen has ended.
    auto adopted = radio->try_adopt_pending();
    TEST_ASSERT_FALSE(adopted.has_value());
    TEST_ASSERT_TRUE(adopted.error() == idfxx::errc::invalid_crc);
    TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::stdby);
    lower_dio1();
}

TEST_CASE("sx126x starts a listen while the event queue is full", "[idfxx][radio][sx126x][hw]") {
    isr_service_guard isr;
    auto& bus = make_unpopulated_bus();
    auto loop = idfxx::user_event_loop::make(1);
    TEST_ASSERT_TRUE(loop.has_value());
    held_loop().emplace(std::move(*loop));
    static int errors;
    errors = 0;
    auto listener = held_loop()->try_listener_add(crc_error, [](auto&&...) { ++errors; });
    TEST_ASSERT_TRUE(listener.has_value());
    static int preambles;
    preambles = 0;
    auto preamble_listener =
        held_loop()->try_listener_add(preamble_detected, [](auto&&...) { ++preambles; });
    TEST_ASSERT_TRUE(preamble_listener.has_value());

    auto cfg = no_chip_config();
    cfg.warm_start = true;
    cfg.loop = &*held_loop();
    auto& radio = held_radio().emplace(sx126x::make(bus, cfg));
    TEST_ASSERT_TRUE(radio.has_value());
    TEST_ASSERT_TRUE(held_loop()->try_post(tx_done).has_value());

    // The start handles IRQs that are already set. This task also runs the event loop, so the start
    // must not wait for space in the queue.
    set_miso_pull(idfxx::gpio::pull_mode::pullup);
    auto started = radio->try_start_listening(test_cycle, sx126x::leave_pending);
    set_miso_pull(idfxx::gpio::pull_mode::pulldown);
    TEST_ASSERT_TRUE(started.has_value());

    // The event arrives once the queue has space.
    for (int i = 0; i < 20 && errors == 0; ++i) {
        TEST_ASSERT_TRUE(held_loop()->try_run(std::chrono::milliseconds{50}).has_value());
    }
    TEST_ASSERT_EQUAL_INT(1, errors);
    // Take the events that are left. A preamble event would be among them.
    for (int i = 0; i < 5; ++i) {
        TEST_ASSERT_TRUE(held_loop()->try_run(std::chrono::milliseconds{20}).has_value());
    }
    // The preamble IRQ is from before the start, when only rx_done raised DIO1.
    TEST_ASSERT_EQUAL_INT(0, preambles);
}

TEST_CASE("sx126x adopts no packet while it services the chip", "[idfxx][radio][sx126x][hw]") {
    auto& radio = make_warm_radio();
    lower_dio1();
    std::array<std::byte, 16> buf{};
    auto transmit = radio->try_start_transmit(buf);
    TEST_ASSERT_TRUE(transmit.has_value());

    // Every IRQ is set, but the IRQs belong to the transmit.
    set_miso_pull(idfxx::gpio::pull_mode::pullup);
    auto none = radio->try_adopt_pending();
    TEST_ASSERT_TRUE(none.has_value());
    TEST_ASSERT_FALSE(none->has_value());

    // The worker completes the transmit.
    raise_dio1();
    auto sent = transmit->try_wait_for(past_poll);
    lower_dio1();
    TEST_ASSERT_TRUE(sent.has_value());
}

TEST_CASE(
    "sx126x finishes the start of a transmit before a standby",
    "[idfxx][radio][sx126x][hw]"
) {
    isr_service_guard isr;
    auto& bus = make_unpopulated_bus();
    auto cfg = no_chip_config();
    cfg.warm_start = true;
    cfg.busy_timeout = std::chrono::milliseconds{500};
    auto& radio = held_radio().emplace(sx126x::make(bus, cfg));
    TEST_ASSERT_TRUE(radio.has_value());
    lower_dio1();
    // The driver controls the chip from here on, so the transmit needs no other commands first.
    TEST_ASSERT_TRUE(radio->try_standby().has_value());

    // Count the SPI frames: each one starts with a falling edge on CS.
    static std::atomic<int> frames;
    frames = 0;
    idfxx::gpio cs = idfxx::gpio_10;
    TEST_ASSERT_EQUAL(ESP_OK, gpio_input_enable(static_cast<gpio_num_t>(cs.num())));
    cs.set_intr_type(idfxx::gpio::intr_type::negedge);
    auto handler = cs.try_isr_handler_add([](void*) { frames.fetch_add(1); }, nullptr);
    TEST_ASSERT_TRUE(handler.has_value());
    idfxx::gpio::unique_isr_handle counter{*handler};

    // BUSY is high, so the first command of the transmit waits.
    idfxx::gpio busy = idfxx::gpio_4;
    TEST_ASSERT_TRUE(busy.try_set_pull_mode(idfxx::gpio::pull_mode::pullup).has_value());
    static std::atomic<int> at_standby;
    at_standby = -1;
    // The priority is higher than that of this task, so that the standby takes the first chance to
    // run between two commands of the transmit.
    auto stopper = idfxx::task::make(
        {
            .name = "stopper",
            .priority = 10,
            .core_affinity = static_cast<idfxx::core_id>(xPortGetCoreID()),
        },
        [&radio](idfxx::task::self&) {
            idfxx::delay(std::chrono::milliseconds{50});
            idfxx::gpio busy = idfxx::gpio_4;
            busy.try_set_pull_mode(idfxx::gpio::pull_mode::pulldown);
            if (radio->try_standby()) {
                at_standby = frames.load();
            }
        }
    );
    std::array<std::byte, 16> buf{};
    auto transmit = radio->try_start_transmit(buf);
    const bool joined =
        stopper.has_value() && stopper->try_join(std::chrono::seconds{2}).has_value();
    const int total = frames;
    TEST_ASSERT_TRUE(joined);

    // The standby came last, and it canceled the transmit.
    TEST_ASSERT_TRUE(transmit.has_value());
    TEST_ASSERT_GREATER_THAN_INT(0, at_standby.load());
    TEST_ASSERT_EQUAL_INT(at_standby.load(), total);
    TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::stdby);
    auto sent = transmit->try_wait_for(std::chrono::milliseconds{0});
    TEST_ASSERT_FALSE(sent.has_value());
    TEST_ASSERT_TRUE(sent.error() == std::errc::operation_canceled);
}

TEST_CASE("sx126x reports standby after a command wakes the chip", "[idfxx][radio][sx126x][hw]") {
    auto& radio = make_warm_radio();
    constexpr quanta::frequency::hertz carrier{868'000'000};
    for (auto mode : {sx126x::sleep_mode::warm, sx126x::sleep_mode::cold}) {
        TEST_ASSERT_TRUE(radio->try_sleep(mode).has_value());
        TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::sleep);
        TEST_ASSERT_TRUE(radio->try_set_frequency(carrier).has_value());
        TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::stdby);
        TEST_ASSERT_TRUE(radio->try_sleep(mode).has_value());
        TEST_ASSERT_TRUE(radio->try_irq_status().has_value());
        TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::stdby);
    }
}

TEST_CASE("sx1261 rejects +15 dBm at a low frequency", "[idfxx][radio][sx126x][hw]") {
    isr_service_guard isr;
    auto& bus = make_unpopulated_bus();
    auto cfg = no_chip_config();
    cfg.warm_start = true;
    cfg.variant = sx126x::chip_variant::sx1261;
    auto& radio = held_radio().emplace(sx126x::make(bus, cfg));
    TEST_ASSERT_TRUE(radio.has_value());

    // The frequency of a warm-started chip is unknown.
    auto unknown = radio->try_set_output_power(15_dBm);
    TEST_ASSERT_FALSE(unknown.has_value());
    TEST_ASSERT_TRUE(unknown.error() == idfxx::errc::invalid_arg);
    TEST_ASSERT_TRUE(radio->try_set_frequency(quanta::frequency::hertz{868'000'000}).has_value());
    TEST_ASSERT_TRUE(radio->try_set_output_power(15_dBm).has_value());
    TEST_ASSERT_TRUE(radio->try_set_frequency(quanta::frequency::hertz{169'000'000}).has_value());
    auto high = radio->try_set_output_power(15_dBm);
    TEST_ASSERT_FALSE(high.has_value());
    TEST_ASSERT_TRUE(high.error() == idfxx::errc::invalid_arg);
    TEST_ASSERT_TRUE(radio->try_set_output_power(14_dBm).has_value());

    auto outside = radio->try_set_frequency(quanta::frequency::hertz{915'000});
    TEST_ASSERT_FALSE(outside.has_value());
    TEST_ASSERT_TRUE(outside.error() == idfxx::errc::invalid_arg);
}

TEST_CASE("sx126x can be destroyed while the event queue is full", "[idfxx][radio][sx126x][hw]") {
    isr_service_guard isr;
    auto& bus = make_unpopulated_bus();
    auto loop = idfxx::user_event_loop::make(1);
    TEST_ASSERT_TRUE(loop.has_value());
    held_loop().emplace(std::move(*loop));
    auto cfg = no_chip_config();
    cfg.warm_start = true;
    cfg.loop = &*held_loop();
    auto& radio = held_radio().emplace(sx126x::make(bus, cfg));
    TEST_ASSERT_TRUE(radio.has_value());
    lower_dio1();
    TEST_ASSERT_TRUE(held_loop()->try_post(tx_done).has_value());

    // The worker has an event to post, and this task is the one that would empty the queue.
    TEST_ASSERT_TRUE(radio->try_start_listening(test_cycle).has_value());
    raise_dio1();
    idfxx::delay(std::chrono::milliseconds{200});
    TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::stdby);
    lower_dio1();
    held_radio().reset();
}

TEST_CASE("sx126x does not wake a sleeping chip when destroyed", "[idfxx][radio][sx126x][hw]") {
    auto& radio = make_warm_radio();
    TEST_ASSERT_TRUE(radio->try_sleep(sx126x::sleep_mode::cold).has_value());

    // BUSY is high in a chip that sleeps. A command would wait for the BUSY timeout of 100 ms.
    idfxx::gpio busy = idfxx::gpio_4;
    TEST_ASSERT_TRUE(busy.try_set_pull_mode(idfxx::gpio::pull_mode::pullup).has_value());
    const auto start = std::chrono::steady_clock::now();
    held_radio().reset();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_ASSERT_TRUE(elapsed < std::chrono::milliseconds{50});
}

TEST_CASE("sx126x keeps the pull that is set on DIO1", "[idfxx][radio][sx126x][hw]") {
    isr_service_guard isr;
    auto& bus = make_unpopulated_bus();
    auto cfg = no_chip_config();
    cfg.warm_start = true;
    idfxx::gpio dio1 = idfxx::gpio_5;
    TEST_ASSERT_TRUE(dio1.try_set_pull_mode(idfxx::gpio::pull_mode::pullup).has_value());
    auto& radio = held_radio().emplace(sx126x::make(bus, cfg));
    TEST_ASSERT_TRUE(radio.has_value());
    TEST_ASSERT_TRUE(dio1.get_level() == idfxx::gpio::level::high);
    lower_dio1();
}

TEST_CASE("sx126x with IRQs that never clear can be destroyed", "[idfxx][radio][sx126x][hw]") {
    auto& radio = make_warm_radio();

    // A warm-started driver leaves the chip alone until the application uses it.
    TEST_ASSERT_TRUE(radio->try_standby().has_value());

    // Every read reports each IRQ, as when the chip has lost its power. The worker must leave time
    // for this task, and must stop when the driver is destroyed.
    raise_dio1();
    idfxx::delay(std::chrono::milliseconds{100});
    held_radio().reset();
    lower_dio1();
}

TEST_CASE("sx126x services the chip again after a leave_pending listen", "[idfxx][radio][sx126x][hw]") {
    auto& radio = make_warm_radio();

    // After standby.
    lower_dio1();
    TEST_ASSERT_TRUE(radio->try_start_listening(test_cycle, sx126x::leave_pending).has_value());
    TEST_ASSERT_TRUE(radio->try_standby().has_value());
    TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::stdby);
    TEST_ASSERT_TRUE(radio->try_start_listening(test_cycle).has_value());
    raise_dio1();
    idfxx::delay(past_poll);
    TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::stdby);

    // After a listen without the tag replaces it.
    lower_dio1();
    TEST_ASSERT_TRUE(radio->try_start_listening(test_cycle, sx126x::leave_pending).has_value());
    TEST_ASSERT_TRUE(radio->try_start_listening(test_cycle).has_value());
    raise_dio1();
    idfxx::delay(past_poll);
    TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::stdby);
    lower_dio1();
}

TEST_CASE("sx126x keeps a GPIO wake on DIO1 armed", "[idfxx][radio][sx126x][hw]") {
    auto& radio = make_warm_radio();
    lower_dio1();
    idfxx::gpio dio1 = idfxx::gpio_5;
    // A GPIO wake uses the interrupt type of the pin, and wakes the host only on a level.
    auto wakes_on_high = [&] { return GPIO.pin[dio1.num()].int_type == GPIO_INTR_HIGH_LEVEL; };

    TEST_ASSERT_TRUE(dio1.try_wakeup_enable(idfxx::gpio::intr_type::high_level).has_value());
    const bool leave_pending =
        radio->try_start_listening(test_cycle, sx126x::leave_pending).has_value() && wakes_on_high();
    const bool standby = radio->try_standby().has_value() && wakes_on_high();
    const bool listening = radio->try_start_listening(test_cycle).has_value() && wakes_on_high();
    TEST_ASSERT_TRUE(dio1.try_wakeup_disable().has_value());
    TEST_ASSERT_TRUE(leave_pending);
    TEST_ASSERT_TRUE(standby);
    TEST_ASSERT_TRUE(listening);
}

TEST_CASE("sx126x starts and stops while a GPIO wake is armed and DIO1 is high", "[idfxx][radio][sx126x][hw]") {
    isr_service_guard isr;
    auto& bus = make_unpopulated_bus();
    auto cfg = no_chip_config();
    cfg.warm_start = true;
    raise_dio1();
    idfxx::gpio dio1 = idfxx::gpio_5;
    TEST_ASSERT_TRUE(dio1.try_wakeup_enable(idfxx::gpio::intr_type::high_level).has_value());

    // The level interrupt must not run without end before the driver has its handler in place, or
    // after it has removed it.
    auto& radio = held_radio().emplace(sx126x::make(bus, cfg));
    const bool started = radio.has_value();
    // The packet that raised DIO1 is still pending. Its CRC check fails.
    std::error_code pending;
    if (started) {
        if (auto r = radio->try_adopt_pending(); !r) {
            pending = r.error();
        }
    }
    held_radio().reset();
    TEST_ASSERT_TRUE(dio1.try_wakeup_disable().has_value());
    lower_dio1();
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_TRUE(pending == idfxx::errc::invalid_crc);
}

TEST_CASE("sx126x handles each packet at its DIO1 interrupt", "[idfxx][radio][sx126x][hw]") {
    auto& radio = make_warm_radio();
    lower_dio1();
    TEST_ASSERT_TRUE(radio->try_standby().has_value());

    // The ISR disables the interrupt, so the worker must enable it again for the second packet.
    for (int i = 0; i < 2; ++i) {
        TEST_ASSERT_TRUE(radio->try_start_listening(test_cycle).has_value());
        raise_dio1();
        // Shorter than the worker's 1 s poll, so only the interrupt can end the listen in time.
        idfxx::delay(std::chrono::milliseconds{200});
        TEST_ASSERT_TRUE(radio->current_mode() == chip_mode::stdby);
        lower_dio1();
        idfxx::delay(std::chrono::milliseconds{100});
    }
}

TEST_CASE("sx126x keeps its output pins driven in light sleep", "[idfxx][radio][sx126x][hw]") {
    make_warm_radio();
    gpio_io_config_t cs{};
    TEST_ASSERT_EQUAL(ESP_OK, gpio_get_io_config(GPIO_NUM_10, &cs));
    TEST_ASSERT_FALSE(cs.slp_sel);
}

TEST_CASE("sx126x rejects a duty-cycle window of no length", "[idfxx][radio][sx126x][hw]") {
    auto& radio = make_warm_radio();

    // The chip counts windows in steps of 15.625 us, so 15 us would be a window of no length.
    constexpr std::chrono::microseconds too_short{15};
    constexpr std::chrono::milliseconds valid{10};
    for (auto cycle : {rx_duty_cycle{too_short, valid}, rx_duty_cycle{valid, too_short}}) {
        auto r = radio->try_start_listening(cycle);
        TEST_ASSERT_FALSE(r.has_value());
        TEST_ASSERT_TRUE(r.error() == idfxx::errc::invalid_arg);
    }
}

TEST_CASE("sx126x rejects a leave_pending listen that cannot start", "[idfxx][radio][sx126x][hw]") {
    auto& radio = make_warm_radio();
    lower_dio1();

    // The chip counts windows in steps of 15.625 us, so 15 us would be a window of no length.
    const std::array<rx_duty_cycle, 4> invalid{
        rx_duty_cycle{std::chrono::microseconds{15}, std::chrono::milliseconds{50}},
        rx_duty_cycle{std::chrono::milliseconds{10}, std::chrono::microseconds{15}},
        rx_duty_cycle{std::chrono::microseconds{0}, std::chrono::milliseconds{50}},
        rx_duty_cycle{std::chrono::milliseconds{10}, std::chrono::microseconds{0}},
    };
    for (auto cycle : invalid) {
        auto r = radio->try_start_listening(cycle, sx126x::leave_pending);
        TEST_ASSERT_FALSE(r.has_value());
        TEST_ASSERT_TRUE(r.error() == idfxx::errc::invalid_arg);
    }

    // A single-shot receive owns the radio, and the refused call does not end it.
    std::array<std::byte, 16> buf{};
    auto rx = radio->try_start_receive(buf);
    TEST_ASSERT_TRUE(rx.has_value());
    auto during_rx = radio->try_start_listening(test_cycle, sx126x::leave_pending);
    TEST_ASSERT_FALSE(during_rx.has_value());
    TEST_ASSERT_TRUE(during_rx.error() == idfxx::errc::invalid_state);
    TEST_ASSERT_FALSE(rx->done());
    TEST_ASSERT_TRUE(radio->try_standby().has_value());
}

TEST_CASE("sx126x keeps the RF path when destroyed in a leave_pending listen", "[idfxx][radio][sx126x][hw]") {
    isr_service_guard isr;
    idfxx::test::run_after_each_test(&release_test_rf_pins);
    auto& bus = make_unpopulated_bus();
    auto cfg = no_chip_config();
    cfg.warm_start = true;
    cfg.rxen = test_rxen;
    cfg.txen = test_txen;
    auto& radio = held_radio().emplace(sx126x::make(bus, cfg));
    TEST_ASSERT_TRUE(radio.has_value());
    lower_dio1();
    // Enable the input of rxen, so that the test can read its level. The hold keeps the pad
    // configuration, so release it first. The driver holds the pin again when the listen starts.
    idfxx::gpio rxen = test_rxen;
    rxen.try_hold_disable();
    TEST_ASSERT_TRUE(rxen.try_set_direction(idfxx::gpio::mode::input_output).has_value());

    TEST_ASSERT_TRUE(radio->try_start_listening(test_cycle, sx126x::leave_pending).has_value());
    TEST_ASSERT_TRUE(rxen.get_level() == idfxx::gpio::level::high);
    // Take CS from the SPI driver at the level that it idles at, with its input enabled.
    idfxx::gpio cs = idfxx::gpio_10;
    cs.set_level(idfxx::gpio::level::high);
    TEST_ASSERT_TRUE(cs.try_set_direction(idfxx::gpio::mode::input_output).has_value());
    held_radio().reset();

    // The pins are held, so a new output level does not reach the pads.
    for (idfxx::gpio pin : {rxen, cs}) {
        pin.set_level(idfxx::gpio::level::low);
        TEST_ASSERT_TRUE(pin.get_level() == idfxx::gpio::level::high);
    }

    // A new driver releases CS.
    auto& next = held_radio().emplace(sx126x::make(bus, cfg));
    TEST_ASSERT_TRUE(next.has_value());
    TEST_ASSERT_TRUE(cs.try_set_direction(idfxx::gpio::mode::input_output).has_value());
    cs.set_level(idfxx::gpio::level::low);
    TEST_ASSERT_TRUE(cs.get_level() == idfxx::gpio::level::low);
}

TEST_CASE("sx126x leaves the chip alone after a warm start", "[idfxx][radio][sx126x][hw]") {
    isr_service_guard isr;
    auto& bus = make_unpopulated_bus();
    auto loop = idfxx::user_event_loop::make();
    TEST_ASSERT_TRUE(loop.has_value());
    held_loop().emplace(std::move(*loop));
    static int errors;
    errors = 0;
    auto listener = held_loop()->try_listener_add(crc_error, [](auto&&...) { ++errors; });
    TEST_ASSERT_TRUE(listener.has_value());

    auto cfg = no_chip_config();
    cfg.warm_start = true;
    cfg.loop = &*held_loop();
    auto& radio = held_radio().emplace(sx126x::make(bus, cfg));
    TEST_ASSERT_TRUE(radio.has_value());

    // The poll does not take the packet, so no event is posted for it.
    raise_dio1();
    idfxx::delay(past_poll);
    TEST_ASSERT_TRUE(held_loop()->try_run(std::chrono::milliseconds{0}).has_value());
    TEST_ASSERT_EQUAL_INT(0, errors);

    // The packet is there to adopt. Its CRC check fails.
    auto adopted = radio->try_adopt_pending();
    lower_dio1();
    TEST_ASSERT_FALSE(adopted.has_value());
    TEST_ASSERT_TRUE(adopted.error() == idfxx::errc::invalid_crc);
}

TEST_CASE("sx126x services the chip when an operation follows a warm start", "[idfxx][radio][sx126x][hw]") {
    auto& radio = make_warm_radio();
    lower_dio1();

    // The worker completes the receive. The packet fails its CRC check.
    std::array<std::byte, 16> buf{};
    auto rx = radio->try_start_receive(buf);
    TEST_ASSERT_TRUE(rx.has_value());
    raise_dio1();
    auto received = rx->try_wait_for(past_poll);
    lower_dio1();
    TEST_ASSERT_FALSE(received.has_value());
    TEST_ASSERT_TRUE(received.error() == idfxx::errc::invalid_crc);
}

TEST_CASE("sx126x puts a chip that it woke to sleep when destroyed", "[idfxx][radio][sx126x][hw]") {
    isr_service_guard isr;
    idfxx::test::run_after_each_test(&release_test_rf_pins);
    auto& bus = make_unpopulated_bus();
    // The level that a previous driver held.
    idfxx::gpio rxen = test_rxen;
    rxen.set_level(idfxx::gpio::level::low);
    TEST_ASSERT_TRUE(rxen.try_set_direction(idfxx::gpio::mode::input_output).has_value());
    TEST_ASSERT_TRUE(rxen.try_hold_enable().has_value());

    auto cfg = no_chip_config();
    cfg.warm_start = true;
    cfg.rxen = test_rxen;
    cfg.txen = test_txen;
    auto& radio = held_radio().emplace(sx126x::make(bus, cfg));
    TEST_ASSERT_TRUE(radio.has_value());
    lower_dio1();

    // BUSY is high in a chip that sleeps, so the driver sends a frame to wake it.
    idfxx::gpio busy = idfxx::gpio_4;
    TEST_ASSERT_TRUE(busy.try_set_pull_mode(idfxx::gpio::pull_mode::pullup).has_value());
    TEST_ASSERT_FALSE(radio->try_probe().has_value());
    // The chip is now awake, and its status does not report a receive.
    TEST_ASSERT_TRUE(busy.try_set_pull_mode(idfxx::gpio::pull_mode::pulldown).has_value());
    held_radio().reset();

    // The destructor put the chip to sleep, so it released the pins.
    TEST_ASSERT_TRUE(rxen.try_set_direction(idfxx::gpio::mode::input_output).has_value());
    rxen.set_level(idfxx::gpio::level::high);
    TEST_ASSERT_TRUE(rxen.get_level() == idfxx::gpio::level::high);
}

TEST_CASE("sx126x keeps the RF path when destroyed after a warm start", "[idfxx][radio][sx126x][hw]") {
    isr_service_guard isr;
    idfxx::test::run_after_each_test(&release_test_rf_pins);
    auto& bus = make_unpopulated_bus();
    // The level that a previous driver held for a listen.
    idfxx::gpio rxen = test_rxen;
    rxen.set_level(idfxx::gpio::level::high);
    TEST_ASSERT_TRUE(rxen.try_set_direction(idfxx::gpio::mode::input_output).has_value());
    TEST_ASSERT_TRUE(rxen.try_hold_enable().has_value());

    auto cfg = no_chip_config();
    cfg.warm_start = true;
    cfg.rxen = test_rxen;
    cfg.txen = test_txen;
    auto& radio = held_radio().emplace(sx126x::make(bus, cfg));
    TEST_ASSERT_TRUE(radio.has_value());
    lower_dio1();
    auto none = radio->try_adopt_pending();
    TEST_ASSERT_TRUE(none.has_value());
    TEST_ASSERT_FALSE(none->has_value());
    held_radio().reset();

    rxen.set_level(idfxx::gpio::level::low);
    TEST_ASSERT_TRUE(rxen.get_level() == idfxx::gpio::level::high);
}

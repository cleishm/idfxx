// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx_radio
// Uses ESP-IDF Unity test framework with compile-time static_asserts

#include "idfxx/future"
#include "idfxx/radio/airtime"
#include "idfxx/radio/duty_cycle"
#include "idfxx/radio/events"
#include "idfxx/radio/lora_transceiver"
#include "idfxx/radio/types"
#include "unity.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

using namespace idfxx::radio;

// =============================================================================
// Compile-time tests (static_assert)
// These verify correctness at compile time. If this file compiles, they pass.
// =============================================================================

// The lora_transceiver base is abstract. It contains no concrete chip details.
static_assert(std::is_abstract_v<lora_transceiver>);

// The base is non-copyable so concrete drivers inherit that property.
static_assert(!std::is_copy_constructible_v<lora_transceiver>);
static_assert(!std::is_copy_assignable_v<lora_transceiver>);

// Spreading factor uses LoRa-spec values. Drivers map them to chip-specific
// register encodings internally, but the public values are the LoRa spec
// SF numbers themselves.
static_assert(std::to_underlying(spreading_factor::sf5) == 5);
static_assert(std::to_underlying(spreading_factor::sf7) == 7);
static_assert(std::to_underlying(spreading_factor::sf12) == 12);

// Coding-rate underlying value = denominator of the 4/N rate.
static_assert(std::to_underlying(coding_rate::cr_4_5) == 5);
static_assert(std::to_underlying(coding_rate::cr_4_8) == 8);

// Default-constructible value types.
static_assert(std::is_default_constructible_v<lora_modulation>);
static_assert(std::is_default_constructible_v<lora_packet_params>);
static_assert(std::is_default_constructible_v<rx_info>);
static_assert(std::is_default_constructible_v<cad_info>);
static_assert(std::is_default_constructible_v<packet_status>);

// lora_link has no default carrier frequency.
static_assert(!std::is_default_constructible_v<lora_link>);
static_assert(lora_link{.frequency = quanta::frequency::hertz{915'000'000}}.frequency->count() == 915'000'000);
static_assert(lora_link{.frequency = quanta::frequency::hertz{915'000'000}}.output_power.count() == 14);

// Trivially copyable so they can be passed through the event loop.
static_assert(std::is_trivially_copyable_v<rx_info>);
static_assert(std::is_trivially_copyable_v<cad_info>);
static_assert(std::is_trivially_copyable_v<packet_status>);

// A received packet has no receive time until a driver sets one.
static_assert(!rx_info{}.received_at.has_value());

// Bandwidth enum has all the LoRa spec values.
static_assert(static_cast<int>(bandwidth::bw_500) > static_cast<int>(bandwidth::bw_125));

// One-shot async data-path operations return futures. Packet streams
// (continuous / duty-cycled receive) stay event-based and return void.
static_assert(std::is_same_v<
              decltype(std::declval<lora_transceiver&>().try_start_transmit(std::declval<idfxx::byte_view>())),
              idfxx::result<idfxx::future<void>>>);
static_assert(std::is_same_v<
              decltype(std::declval<lora_transceiver&>().try_start_receive(std::declval<idfxx::byte_span>())),
              idfxx::result<idfxx::future<rx_info>>>);
static_assert(std::is_same_v<
              decltype(std::declval<lora_transceiver&>().try_start_channel_scan()),
              idfxx::result<idfxx::future<cad_info>>>);
static_assert(std::is_same_v<decltype(std::declval<lora_transceiver&>().try_start_listening()), idfxx::result<void>>);
static_assert(
    std::is_same_v<decltype(std::declval<lora_transceiver&>().try_start_listening(rx_duty_cycle{})), idfxx::result<void>>
);

// Blocking forms compose over the futures and keep their signatures.
static_assert(std::is_same_v<
              decltype(std::declval<lora_transceiver&>()
                           .try_transmit(std::declval<idfxx::byte_view>(), std::chrono::milliseconds{1})),
              idfxx::result<void>>);
static_assert(std::is_same_v<
              decltype(std::declval<lora_transceiver&>()
                           .try_receive(std::declval<idfxx::byte_span>(), std::chrono::milliseconds{1})),
              idfxx::result<rx_info>>);
static_assert(std::is_same_v<decltype(std::declval<lora_transceiver&>().try_scan_channel()), idfxx::result<cad_info>>);

// Payloads are byte views: any contiguous range of std::byte or uint8_t is accepted. Char ranges
// (text) are not. Receive buffers must be writable lvalues, so received bytes cannot be lost in
// a temporary.
template<typename T>
concept transmittable = requires(lora_transceiver& r, T&& t) { r.try_start_transmit(std::forward<T>(t)); };
template<typename T>
concept receivable = requires(lora_transceiver& r, T&& t) { r.try_start_receive(std::forward<T>(t)); };
static_assert(transmittable<const std::array<std::byte, 4>&>);
static_assert(transmittable<const std::array<uint8_t, 4>&>);
static_assert(transmittable<std::span<const uint8_t>>);
static_assert(!transmittable<const std::array<char, 4>&>);
static_assert(receivable<std::array<std::byte, 4>&>);
static_assert(receivable<std::array<uint8_t, 4>&>);
static_assert(!receivable<std::array<uint8_t, 4>>);
static_assert(!receivable<const std::array<uint8_t, 4>&>);
static_assert(!receivable<std::array<char, 4>&>);

// Chip-presence verification is part of the chip-agnostic interface.
static_assert(std::is_same_v<decltype(std::declval<lora_transceiver&>().try_probe()), idfxx::result<void>>);

// The payload-length limit is a size_t, the type of the payload sizes that it is compared with.
static_assert(std::is_same_v<decltype(lora_transceiver::max_payload_length), const size_t>);
static_assert(lora_transceiver::max_payload_length == 255);

// =============================================================================
// Time-on-air (airtime.hpp)
//
// Reference air-times in microseconds from the Semtech LoRa equation. Each uses
// an 8-symbol preamble, coding rate 4/5, explicit header and CRC on (the type
// defaults) unless noted. The result is exact integer math, so it is checked at
// compile time.
// =============================================================================

// SF7 / BW125, 16-byte payload — the baseline case.
static_assert(time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {}, 16).count() == 51456);

// Empty payload — still carries the 8 fixed payload symbols plus preamble.
static_assert(time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {}, 0).count() == 25856);

// BW500 is exactly 4× faster than BW125 (symbol count is independent of bandwidth).
static_assert(time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_500}, {}, 16).count() == 12864);
static_assert(
    time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_500}, {}, 16).count() * 4 ==
    time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {}, 16).count()
);

// Each bandwidth uses its exact value: 125 kHz divided by 2^n or by 3·2^n.
static_assert(time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_41_7}, {}, 16).count() == 3 * 51456);
static_assert(time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_20_8}, {}, 16).count() == 6 * 51456);
static_assert(time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_10_4}, {}, 16).count() == 12 * 51456);
static_assert(
    time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_7_8, .low_data_rate_optimize = false}, {}, 16)
        .count() == 16 * 51456
);

// SF9 / BW125, 11-byte payload — the ping_pong example's configuration.
static_assert(time_on_air({.sf = spreading_factor::sf9, .bw = bandwidth::bw_125}, {}, 11).count() == 144384);

// SF12 / BW125 takes nearly a second even for a 1-byte payload.
static_assert(time_on_air({.sf = spreading_factor::sf12, .bw = bandwidth::bw_125}, {}, 1).count() == 827392);

// Implicit (fixed) header drops 20 from the symbol-count numerator, shortening
// the packet relative to the explicit-header baseline (51456 µs).
static_assert(
    time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {.header = header_type::fixed}, 16).count() ==
    46336
);

// Low-data-rate optimization adds redundancy, lengthening the packet.
static_assert(
    time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125, .low_data_rate_optimize = true}, {}, 16)
        .count() == 61696
);

// The longest payload, 255 bytes.
static_assert(time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {}, 255).count() == 399616);
static_assert(
    time_on_air({.sf = spreading_factor::sf12, .bw = bandwidth::bw_125, .low_data_rate_optimize = true}, {}, 255)
        .count() == 9019392
);

// A length above max_payload_length gives the air time that the equation gives for it.
static_assert(time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {}, 1000).count() == 1490176);

// The longest size_t length gives the air time that the equation gives for it, with no overflow.
static_assert(
    time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {}, SIZE_MAX) >
    time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {}, 1000)
);
static_assert(
    time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {}, SIZE_MAX).count() == 6282923612416
);
// The longest air time: the slowest modulation, the longest preamble and the longest size_t length.
static_assert(
    time_on_air(
        {.sf = spreading_factor::sf12,
         .bw = bandwidth::bw_7_8,
         .cr = coding_rate::cr_4_8,
         .low_data_rate_optimize = true},
        {.preamble_length = 65535},
        SIZE_MAX
    )
        .count() == 3602914066694144
);

// SF5 and SF6 have 6.25 symbols of sync word and start of frame, and a smaller constant term. The
// references are worked out from sx126x_get_lora_time_on_air_numerator in Semtech's SX126x driver,
// for 32 bytes, a 12-symbol preamble and coding rate 4/5. For example, SF5 with a variable-length
// header and a CRC has ceil((256 + 16 - 20 + 20) / 20) = 14 code blocks, which is 14 * 5 + 12 + 12
// + 2 = 96 symbols, plus a quarter symbol: 96.25 * 256 us = 24640 us. The references are the same
// with low-data-rate optimization on and off.
constexpr bool matches_short_sf_reference(spreading_factor sf, header_type header, bool crc_on, int64_t reference_us) {
    for (std::optional<bool> ldro : {std::optional<bool>{}, std::optional<bool>{false}, std::optional<bool>{true}}) {
        const lora_modulation mod{.sf = sf, .bw = bandwidth::bw_125, .low_data_rate_optimize = ldro};
        const lora_packet_params pkt{
            .preamble_length = 12, .header = header, .payload_length = 32, .crc_on = crc_on
        };
        if (time_on_air(mod, pkt, 32).count() != reference_us) {
            return false;
        }
    }
    return true;
}
static_assert(matches_short_sf_reference(spreading_factor::sf5, header_type::variable, true, 24640));
static_assert(matches_short_sf_reference(spreading_factor::sf5, header_type::variable, false, 23360));
static_assert(matches_short_sf_reference(spreading_factor::sf5, header_type::fixed, true, 23360));
static_assert(matches_short_sf_reference(spreading_factor::sf5, header_type::fixed, false, 22080));
static_assert(matches_short_sf_reference(spreading_factor::sf6, header_type::variable, true, 44160));
static_assert(matches_short_sf_reference(spreading_factor::sf6, header_type::variable, false, 41600));
static_assert(matches_short_sf_reference(spreading_factor::sf6, header_type::fixed, true, 41600));
static_assert(matches_short_sf_reference(spreading_factor::sf6, header_type::fixed, false, 39040));

// The shortest packet: the numerator is negative, so only the 8 fixed payload symbols remain.
static_assert(
    time_on_air({.sf = spreading_factor::sf6}, {.preamble_length = 12, .header = header_type::fixed, .crc_on = false}, 0)
        .count() == 13440
);
// The longest payload at the highest coding rate.
static_assert(
    time_on_air({.sf = spreading_factor::sf5, .cr = coding_rate::cr_4_8}, {.preamble_length = 12}, 255).count() ==
    217664
);
static_assert(
    time_on_air({.sf = spreading_factor::sf6, .cr = coding_rate::cr_4_8}, {.preamble_length = 12}, 255).count() ==
    365696
);

// The preamble stage has the same symbols: preamble, sync word, start of frame and the 8 symbols of
// the header. SF5 and SF6 take 12 + 6.25 + 8 = 26.25 symbols, and SF7 takes 12 + 4.25 + 8 = 24.25.
static_assert(detail::preamble_stage_time({.sf = spreading_factor::sf5}, {.preamble_length = 12}).count() == 6720);
static_assert(detail::preamble_stage_time({.sf = spreading_factor::sf6}, {.preamble_length = 12}).count() == 13440);
static_assert(detail::preamble_stage_time({.sf = spreading_factor::sf7}, {.preamble_length = 12}).count() == 24832);
// With a fixed-length header, the stage lasts to the end of the packet.
static_assert(
    detail::preamble_stage_time(
        {.sf = spreading_factor::sf5}, {.preamble_length = 12, .header = header_type::fixed, .payload_length = 32}
    )
        .count() == 23360
);

// =============================================================================
// Low-data-rate optimization
// =============================================================================

// The lowest spreading factor whose symbol takes 16.38 ms or longer at each bandwidth. The symbol
// time is 2^SF / BW. A value of 13 means that no spreading factor does.
struct ldro_threshold {
    bandwidth bw;
    int lowest_sf;
};
constexpr std::array<ldro_threshold, 10> ldro_thresholds{{
    {bandwidth::bw_7_8, 7},    // 2^7 / 7.8125 kHz = 16.384 ms
    {bandwidth::bw_10_4, 8},   // 2^8 / 10.417 kHz = 24.576 ms
    {bandwidth::bw_15_6, 8},   // 2^8 / 15.625 kHz = 16.384 ms
    {bandwidth::bw_20_8, 9},   // 2^9 / 20.833 kHz = 24.576 ms
    {bandwidth::bw_31_25, 9},  // 2^9 / 31.25 kHz = 16.384 ms
    {bandwidth::bw_41_7, 10},  // 2^10 / 41.667 kHz = 24.576 ms
    {bandwidth::bw_62_5, 10},  // 2^10 / 62.5 kHz = 16.384 ms
    {bandwidth::bw_125, 11},   // 2^11 / 125 kHz = 16.384 ms
    {bandwidth::bw_250, 12},   // 2^12 / 250 kHz = 16.384 ms
    {bandwidth::bw_500, 13},   // 2^12 / 500 kHz = 8.192 ms
}};

constexpr bool automatic_ldro_matches_thresholds() {
    for (const auto& [bw, lowest_sf] : ldro_thresholds) {
        for (int sf = 5; sf <= 12; ++sf) {
            const lora_modulation mod{.sf = static_cast<spreading_factor>(sf), .bw = bw};
            if (mod.is_low_data_rate_optimized() != (sf >= lowest_sf)) {
                return false;
            }
        }
    }
    return true;
}
static_assert(automatic_ldro_matches_thresholds());

// An explicit value takes effect at every modulation.
constexpr bool explicit_ldro_takes_effect() {
    for (const auto& [bw, lowest_sf] : ldro_thresholds) {
        for (int sf = 5; sf <= 12; ++sf) {
            for (bool on : {false, true}) {
                const lora_modulation mod{
                    .sf = static_cast<spreading_factor>(sf), .bw = bw, .low_data_rate_optimize = on
                };
                if (mod.is_low_data_rate_optimized() != on) {
                    return false;
                }
            }
        }
    }
    return true;
}
static_assert(explicit_ldro_takes_effect());

// The air time uses the setting in effect. The automatic setting is on at SF12 / BW125.
static_assert(time_on_air({.sf = spreading_factor::sf12}, {}, 255).count() == 9019392);
static_assert(
    time_on_air({.sf = spreading_factor::sf12, .low_data_rate_optimize = false}, {}, 255) <
    time_on_air({.sf = spreading_factor::sf12}, {}, 255)
);

// =============================================================================
// Duty-cycle windows (duty_cycle.hpp)
//
// sleep = Tsym·(preamble − 2·min_symbols), rx = (Tsym·(preamble + 12.25) −
// (sleep − 1ms))/2. The 12.25 symbols are the sync word,
// the start of frame and the header. SF5 and SF6 have 14.25 symbols. Exact integer math, checked at compile time.
// =============================================================================

// Trivially copyable value type, like the other result/config structs.
static_assert(std::is_trivially_copyable_v<rx_duty_cycle>);

// SF9/BW125 (Tsym = 4096 µs), 100-symbol preamble, default min_symbols = 8:
// sleep = 84 symbols. The time to the end of the header sets the listen window.
static_assert(
    rx_duty_cycle_for({.sf = spreading_factor::sf9, .bw = bandwidth::bw_125}, 100)->sleep_period.count() == 344064
);
static_assert(
    rx_duty_cycle_for({.sf = spreading_factor::sf9, .bw = bandwidth::bw_125}, 100)->rx_period.count() == 58356
);

// SF7/BW250 (Tsym = 512 µs < 1 ms margin).
static_assert(
    rx_duty_cycle_for({.sf = spreading_factor::sf7, .bw = bandwidth::bw_250}, 100)->sleep_period.count() == 43008
);
static_assert(
    rx_duty_cycle_for({.sf = spreading_factor::sf7, .bw = bandwidth::bw_250}, 100)->rx_period.count() == 7732
);

// SF5/BW125 (Tsym = 256 µs): the time to the end of the header has 2 more symbols than at SF7. sleep
// = 76 symbols and rx = (114.25 symbols − (sleep − 1 ms)) / 2.
static_assert(rx_duty_cycle_for({.sf = spreading_factor::sf5}, 100, 12)->sleep_period.count() == 19456);
static_assert(rx_duty_cycle_for({.sf = spreading_factor::sf5}, 100, 12)->rx_period.count() == 5396);

// Preamble too short to sleep inside (2·min_symbols ≥ preamble) → continuous.
static_assert(!rx_duty_cycle_for({.sf = spreading_factor::sf9, .bw = bandwidth::bw_125}, 16).has_value());

// min_symbols must be at least 1.
static_assert(!rx_duty_cycle_for({.sf = spreading_factor::sf9, .bw = bandwidth::bw_125}, 100, 0).has_value());

// Sleep window below min_sleep → continuous. SF7/BW500: Tsym = 256 µs. A
// 20-symbol preamble leaves a 4-symbol (1024 µs) sleep. This is just above the
// default 1016 µs floor, but below a floor that includes a TCXO delay.
static_assert(rx_duty_cycle_for({.sf = spreading_factor::sf7, .bw = bandwidth::bw_500}, 20).has_value());
static_assert(!rx_duty_cycle_for({.sf = spreading_factor::sf7, .bw = bandwidth::bw_500}, 19).has_value());
static_assert(
    !rx_duty_cycle_for({.sf = spreading_factor::sf7, .bw = bandwidth::bw_500}, 20, 8, std::chrono::microseconds{2000})
         .has_value()
);

// min_sleep takes any duration unit, rounded up to whole microseconds: the
// same link's 1024 µs sleep window meets a 1024000 ns floor but not 1024001.
constexpr lora_modulation sf7_bw500{.sf = spreading_factor::sf7, .bw = bandwidth::bw_500};
static_assert(rx_duty_cycle_for(sf7_bw500, 20, 8, std::chrono::nanoseconds{1'024'000}).has_value());
static_assert(!rx_duty_cycle_for(sf7_bw500, 20, 8, std::chrono::nanoseconds{1'024'001}).has_value());
static_assert(!rx_duty_cycle_for(sf7_bw500, 20, 8, std::chrono::milliseconds{2}).has_value());
static_assert(!rx_duty_cycle_for(sf7_bw500, 20, 8, std::chrono::duration<double, std::milli>{1.5}).has_value());

// =============================================================================
// Runtime tests (Unity TEST_CASE)
// =============================================================================

TEST_CASE("lora_modulation defaults", "[idfxx][radio]") {
    lora_modulation mod{};
    TEST_ASSERT_EQUAL(spreading_factor::sf7, mod.sf);
    TEST_ASSERT_EQUAL(bandwidth::bw_125, mod.bw);
    TEST_ASSERT_EQUAL(coding_rate::cr_4_5, mod.cr);
    TEST_ASSERT_FALSE(mod.low_data_rate_optimize.has_value());
    TEST_ASSERT_FALSE(mod.is_low_data_rate_optimized());
}

TEST_CASE("lora_packet_params defaults", "[idfxx][radio]") {
    lora_packet_params params{};
    TEST_ASSERT_EQUAL(8, params.preamble_length);
    TEST_ASSERT_EQUAL(header_type::variable, params.header);
    TEST_ASSERT_TRUE(params.crc_on);
    TEST_ASSERT_FALSE(params.invert_iq);
}

TEST_CASE("time_on_air matches Semtech reference air-times", "[idfxx][radio]") {
    // Modulation temporaries are passed inline. The static_asserts above verify
    // the same references at compile time. (CR4-5, explicit header, CRC on.)
    // Compared as 32-bit values: every reference air-time is far below
    // INT32_MAX µs, and Unity's 64-bit support is not enabled in every test
    // configuration.
    auto airtime_us = [](const lora_modulation& mod, const lora_packet_params& pkt, size_t len) {
        return static_cast<int32_t>(time_on_air(mod, pkt, len).count());
    };

    // Baseline SF7/BW125, 16-byte payload.
    TEST_ASSERT_EQUAL_INT32(51456, airtime_us({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {}, 16));
    // Empty payload still carries the 8 fixed payload symbols.
    TEST_ASSERT_EQUAL_INT32(25856, airtime_us({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {}, 0));

    // Higher spreading factor → exponentially longer air-time.
    TEST_ASSERT_EQUAL_INT32(827392, airtime_us({.sf = spreading_factor::sf12, .bw = bandwidth::bw_125}, {}, 1));

    // The example's SF9/BW125 config with an 11-byte payload.
    TEST_ASSERT_EQUAL_INT32(144384, airtime_us({.sf = spreading_factor::sf9, .bw = bandwidth::bw_125}, {}, 11));

    // The longest payload, 255 bytes.
    TEST_ASSERT_EQUAL_INT32(399616, airtime_us({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {}, 255));
    TEST_ASSERT_EQUAL_INT32(
        9019392,
        airtime_us({.sf = spreading_factor::sf12, .bw = bandwidth::bw_125, .low_data_rate_optimize = true}, {}, 255)
    );

    // A length above max_payload_length gives the air time that the equation gives for it.
    TEST_ASSERT_EQUAL_INT32(1490176, airtime_us({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {}, 1000));

    // The longest size_t length gives a positive air time with no overflow.
    const lora_modulation sf7{.sf = spreading_factor::sf7, .bw = bandwidth::bw_125};
    const auto longest = time_on_air(sf7, {}, SIZE_MAX);
    TEST_ASSERT_TRUE(longest > std::chrono::microseconds{0});
    TEST_ASSERT_TRUE(longest > time_on_air(sf7, {}, 1000));

    // Wider bandwidth shortens air-time proportionally (BW500 = 4 × BW125).
    TEST_ASSERT_INT32_WITHIN(2, 51456, airtime_us({.sf = spreading_factor::sf7, .bw = bandwidth::bw_500}, {}, 16) * 4);

    // Implicit header shortens, LDRO lengthens, relative to the 51456 µs baseline.
    TEST_ASSERT_LESS_THAN_INT32(
        51456, airtime_us({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, {.header = header_type::fixed}, 16)
    );
    TEST_ASSERT_GREATER_THAN_INT32(
        51456,
        airtime_us({.sf = spreading_factor::sf7, .bw = bandwidth::bw_125, .low_data_rate_optimize = true}, {}, 16)
    );
}

TEST_CASE("rx_duty_cycle_for matches reference windows", "[idfxx][radio]") {
    // SF9/BW125, 100-symbol preamble: sleep 84 symbols (the static_asserts above
    // verify the same references at compile time).
    auto cycle = rx_duty_cycle_for({.sf = spreading_factor::sf9, .bw = bandwidth::bw_125}, 100);
    TEST_ASSERT_TRUE(cycle.has_value());
    TEST_ASSERT_EQUAL_INT32(344064, static_cast<int32_t>(cycle->sleep_period.count()));
    TEST_ASSERT_EQUAL_INT32(58356, static_cast<int32_t>(cycle->rx_period.count()));

    // Short preambles cannot be duty-cycled. The caller then uses continuous
    // receive.
    TEST_ASSERT_FALSE(rx_duty_cycle_for({.sf = spreading_factor::sf9, .bw = bandwidth::bw_125}, 16).has_value());
}

TEST_CASE("rx_duty_cycle_for listens until the end of the header", "[idfxx][radio]") {
    using enum spreading_factor;
    for (auto sf : {sf5, sf7, sf9, sf12}) {
        for (auto bw : {bandwidth::bw_7_8, bandwidth::bw_125, bandwidth::bw_500}) {
            for (uint16_t preamble : {uint16_t{32}, uint16_t{100}, uint16_t{1000}}) {
                const lora_modulation mod{.sf = sf, .bw = bw};
                auto cycle = rx_duty_cycle_for(mod, preamble);
                if (!cycle) {
                    continue;
                }
                // The chip listens for 2 * rx + sleep after it detects a preamble, less the 1 ms
                // that it needs between the windows.
                const auto listens =
                    2 * cycle->rx_period + cycle->sleep_period - std::chrono::milliseconds{1};
                TEST_ASSERT_TRUE(
                    listens >= detail::preamble_stage_time(mod, {.preamble_length = preamble})
                );
            }
        }
    }
}

TEST_CASE("rx_duty_cycle_for listens until the end of a fixed-length packet", "[idfxx][radio]") {
    const lora_modulation mod{.sf = spreading_factor::sf9, .bw = bandwidth::bw_125};
    const lora_packet_params fixed{
        .preamble_length = 100, .header = header_type::fixed, .payload_length = 50
    };
    auto cycle = rx_duty_cycle_for(mod, fixed);
    TEST_ASSERT_TRUE(cycle.has_value());
    const auto listens = 2 * cycle->rx_period + cycle->sleep_period - std::chrono::milliseconds{1};
    TEST_ASSERT_TRUE(listens >= time_on_air(mod, fixed, 50));

    // A variable-length header gives the windows of the preamble overload.
    TEST_ASSERT_TRUE(
        rx_duty_cycle_for(mod, lora_packet_params{.preamble_length = 100}) == rx_duty_cycle_for(mod, 100)
    );
}

// =============================================================================
// to_string / formatter tests
// =============================================================================

TEST_CASE("chip_mode to_string and formatter", "[idfxx][radio]") {
    TEST_ASSERT_EQUAL_STRING("sleep", idfxx::to_string(chip_mode::sleep).c_str());
    TEST_ASSERT_EQUAL_STRING("stdby", idfxx::to_string(chip_mode::stdby).c_str());
    TEST_ASSERT_EQUAL_STRING("cad", idfxx::to_string(chip_mode::cad).c_str());
    TEST_ASSERT_EQUAL_STRING("unknown(99)", idfxx::to_string(static_cast<chip_mode>(99)).c_str());
#ifdef CONFIG_IDFXX_STD_FORMAT
    auto s = std::format("{}", chip_mode::rx);
    TEST_ASSERT_EQUAL_STRING("rx", s.c_str());
#endif
}

TEST_CASE("reception to_string and formatter", "[idfxx][radio]") {
    TEST_ASSERT_EQUAL_STRING("none", idfxx::to_string(reception::none).c_str());
    TEST_ASSERT_EQUAL_STRING("preamble", idfxx::to_string(reception::preamble).c_str());
    TEST_ASSERT_EQUAL_STRING("header", idfxx::to_string(reception::header).c_str());
    TEST_ASSERT_EQUAL_STRING("unknown(99)", idfxx::to_string(static_cast<reception>(99)).c_str());
#ifdef CONFIG_IDFXX_STD_FORMAT
    auto s = std::format("{}", reception::preamble);
    TEST_ASSERT_EQUAL_STRING("preamble", s.c_str());
#endif
}

// =============================================================================
// Base-class behavior, with a fake transceiver
// =============================================================================

namespace {

// The settings that try_configure applies.
enum class setting { frequency, output_power, modulation, packet_params, sync_word };

// A transceiver whose operations complete as the test selects. By default, an operation completes
// at once with success. Each hook records its call.
class recording_transceiver : public lora_transceiver {
public:
    // The timeout of the first wait on the future of an operation.
    std::optional<std::optional<std::chrono::milliseconds>> observed;

    // The result of the operation in progress, or nullopt while it is pending.
    std::optional<idfxx::result<void>> outcome{idfxx::result<void>{}};
    // The result that a pending operation gets just after a wait on it times out.
    std::optional<idfxx::result<void>> outcome_after_wait;
    // The result that a pending operation gets when standby stops it.
    idfxx::result<void> outcome_at_standby{idfxx::error(std::make_error_code(std::errc::operation_canceled))};
    // The value of a scan and of a receive that succeed.
    cad_info scan_info{};
    rx_info receive_info{};
    // The error with which a transmit, a receive or a scan fails to start.
    std::optional<idfxx::errc> start_error;

    // The settings that the base class applied, in order.
    std::vector<setting> applied;
    // The setting that fails, with errc::not_supported.
    std::optional<setting> failing;

    // The output power that the driver reports.
    std::optional<quanta::electro::dbm> power;

    // Whether the radio has hardware duty-cycled listening. Without it, the default hook runs.
    bool has_duty_cycling = false;
    // The windows of the last duty-cycled listen.
    std::optional<rx_duty_cycle> windows;

    int standbys = 0;
    int transmits = 0;
    int continuous_listens = 0;

private:
    idfxx::result<void> wait_operation(std::optional<std::chrono::milliseconds> t) {
        if (!observed) {
            observed.emplace(t);
        }
        if (!outcome) {
            outcome = outcome_after_wait;
            return idfxx::error(idfxx::errc::timeout);
        }
        return *outcome;
    }

    idfxx::result<void> apply(setting which) {
        applied.push_back(which);
        if (failing == which) {
            return idfxx::error(idfxx::errc::not_supported);
        }
        return {};
    }

    chip_mode do_current_mode() const noexcept override { return chip_mode::stdby; }
    idfxx::result<void> do_standby() override {
        ++standbys;
        if (!outcome) {
            outcome = outcome_at_standby;
        }
        return {};
    }
    idfxx::result<void> do_sleep() override { return {}; }
    idfxx::result<void> do_start_listening() override {
        ++continuous_listens;
        return {};
    }
    idfxx::result<void>
    do_start_listening(std::chrono::microseconds rx_period, std::chrono::microseconds sleep_period) override {
        if (!has_duty_cycling) {
            return lora_transceiver::do_start_listening(rx_period, sleep_period);
        }
        windows = rx_duty_cycle{rx_period, sleep_period};
        return {};
    }
    idfxx::result<idfxx::future<cad_info>> do_start_channel_scan() override {
        if (start_error) {
            return idfxx::error(*start_error);
        }
        return idfxx::future<cad_info>{
            [this](std::optional<std::chrono::milliseconds> t) -> idfxx::result<cad_info> {
                return wait_operation(t).transform([this] { return scan_info; });
            },
            [this]() noexcept { return outcome.has_value(); }
        };
    }
    std::optional<quanta::electro::dbm> do_output_power() const noexcept override { return power; }
    std::optional<lora_network> do_network() const noexcept override { return std::nullopt; }
    idfxx::result<void> do_set_frequency(quanta::frequency::hertz) override { return apply(setting::frequency); }
    idfxx::result<void> do_set_output_power(quanta::electro::dbm, ramp_time) override {
        return apply(setting::output_power);
    }
    idfxx::result<void> do_set_modulation(lora_modulation) override { return apply(setting::modulation); }
    idfxx::result<void> do_set_packet_params(lora_packet_params) override { return apply(setting::packet_params); }
    idfxx::result<void> do_set_sync_word(lora_network) override { return apply(setting::sync_word); }
    idfxx::result<idfxx::future<void>> do_start_transmit(idfxx::byte_view) override {
        ++transmits;
        if (start_error) {
            return idfxx::error(*start_error);
        }
        return idfxx::future<void>{
            [this](std::optional<std::chrono::milliseconds> t) { return wait_operation(t); },
            [this]() noexcept { return outcome.has_value(); }
        };
    }
    idfxx::result<idfxx::future<rx_info>> do_start_receive(idfxx::byte_span) override {
        if (start_error) {
            return idfxx::error(*start_error);
        }
        return idfxx::future<rx_info>{
            [this](std::optional<std::chrono::milliseconds> t) -> idfxx::result<rx_info> {
                return wait_operation(t).transform([this] { return receive_info; });
            },
            [this]() noexcept { return outcome.has_value(); }
        };
    }
    idfxx::result<rx_info> do_read_received(idfxx::byte_span) override { return rx_info{}; }
    idfxx::result<void> do_probe() override { return {}; }
    idfxx::result<packet_status> do_last_packet_status() override { return packet_status{}; }
    idfxx::result<quanta::electro::centi_dbm> do_current_rssi() override { return quanta::electro::centi_dbm{}; }
    idfxx::result<reception> do_reception_state() override { return reception::none; }
};

// A link whose modulation and packet parameters differ from the defaults.
constexpr lora_link test_link{
    .frequency = quanta::frequency::hertz{915'000'000},
    .modulation = {.sf = spreading_factor::sf9, .bw = bandwidth::bw_250},
    .packet_params = {.preamble_length = 20},
};

} // namespace

// The blocking forms pass their timeout to the operation's future.
TEST_CASE("lora_transceiver try_transmit shortens a huge timeout to 100 years", "[idfxx][radio]") {
    recording_transceiver radio;
    const std::array<std::byte, 1> data{};

    TEST_ASSERT_TRUE(radio.try_transmit(data, std::chrono::milliseconds(50)).has_value());
    TEST_ASSERT_TRUE(radio.observed.has_value());
    TEST_ASSERT_TRUE(*radio.observed == std::chrono::milliseconds(50));

    radio.observed.reset();
    TEST_ASSERT_TRUE(radio.try_transmit(data, std::chrono::hours::max()).has_value());
    TEST_ASSERT_TRUE(radio.observed.has_value());
    TEST_ASSERT_TRUE(*radio.observed == std::chrono::milliseconds(std::chrono::hours(24 * 365 * 100)));
}

TEST_CASE("lora_transceiver try_receive shortens a huge timeout to 100 years", "[idfxx][radio]") {
    recording_transceiver radio;
    std::array<std::byte, 4> buffer{};

    TEST_ASSERT_TRUE(radio.try_receive(buffer, std::chrono::milliseconds(50)).has_value());
    TEST_ASSERT_TRUE(radio.observed.has_value());
    TEST_ASSERT_TRUE(*radio.observed == std::chrono::milliseconds(50));

    radio.observed.reset();
    TEST_ASSERT_TRUE(radio.try_receive(buffer, std::chrono::milliseconds::max()).has_value());
    TEST_ASSERT_TRUE(radio.observed.has_value());
    TEST_ASSERT_TRUE(*radio.observed == std::chrono::milliseconds(std::chrono::hours(24 * 365 * 100)));
}

TEST_CASE("lora_transceiver reports the frequency and the ramp time that were set", "[idfxx][radio]") {
    recording_transceiver radio;
    TEST_ASSERT_FALSE(radio.frequency().has_value());
    TEST_ASSERT_FALSE(radio.output_ramp().has_value());

    TEST_ASSERT_TRUE(radio.try_set_frequency(quanta::frequency::hertz{915'000'000}).has_value());
    TEST_ASSERT_TRUE(
        radio.try_set_output_power(quanta::electro::dbm{14}, idfxx::radio::ramp_time::us_40).has_value()
    );
    TEST_ASSERT_TRUE(radio.frequency() == quanta::frequency::hertz{915'000'000});
    TEST_ASSERT_TRUE(radio.output_ramp() == idfxx::radio::ramp_time::us_40);

    // A setting that fails does not change the values.
    radio.failing = setting::frequency;
    TEST_ASSERT_FALSE(radio.try_set_frequency(quanta::frequency::hertz{868'000'000}).has_value());
    TEST_ASSERT_TRUE(radio.frequency() == quanta::frequency::hertz{915'000'000});

    // The driver reports the power, because it can lower the power that was set.
    TEST_ASSERT_FALSE(radio.output_power().has_value());
    radio.power = quanta::electro::dbm{13};
    TEST_ASSERT_TRUE(radio.output_power() == quanta::electro::dbm{13});
}

TEST_CASE("rx_duty_cycle_for observes 12 symbols at SF5 and SF6 by default", "[idfxx][radio]") {
    using enum spreading_factor;
    for (auto sf : {sf5, sf6}) {
        const lora_modulation mod{.sf = sf};
        TEST_ASSERT_TRUE(rx_duty_cycle_for(mod, 200) == rx_duty_cycle_for(mod, 200, 12));
    }
    for (auto sf : {sf7, sf12}) {
        const lora_modulation mod{.sf = sf};
        TEST_ASSERT_TRUE(rx_duty_cycle_for(mod, 200) == rx_duty_cycle_for(mod, 200, 8));
    }
}

TEST_CASE("lora_transceiver try_configure applies every setting in order", "[idfxx][radio]") {
    recording_transceiver radio;
    TEST_ASSERT_TRUE(radio.try_configure(test_link).has_value());

    const std::vector<setting> expected{
        setting::frequency, setting::output_power, setting::modulation, setting::packet_params, setting::sync_word
    };
    TEST_ASSERT_TRUE(radio.applied == expected);
    TEST_ASSERT_TRUE(radio.modulation() == test_link.modulation);
    TEST_ASSERT_TRUE(radio.packet_params() == test_link.packet_params);
}

TEST_CASE("lora_transceiver try_configure stops at the first failure", "[idfxx][radio]") {
    const std::array order{
        setting::frequency, setting::output_power, setting::modulation, setting::packet_params, setting::sync_word
    };
    for (size_t i = 0; i < order.size(); ++i) {
        recording_transceiver radio;
        radio.failing = order[i];
        auto r = radio.try_configure(test_link);
        TEST_ASSERT_FALSE(r.has_value());
        TEST_ASSERT_TRUE(r.error() == idfxx::errc::not_supported);

        // The failing setting is the last one that the call applies.
        TEST_ASSERT_TRUE(radio.applied == std::vector<setting>(order.begin(), order.begin() + i + 1));

        // modulation() and packet_params() return only what the radio accepted.
        const bool modulation_set = order[i] == setting::packet_params || order[i] == setting::sync_word;
        const bool packet_params_set = order[i] == setting::sync_word;
        TEST_ASSERT_TRUE(radio.modulation() == (modulation_set ? test_link.modulation : lora_modulation{}));
        TEST_ASSERT_TRUE(
            radio.packet_params() == (packet_params_set ? test_link.packet_params : lora_packet_params{})
        );
    }
}

TEST_CASE("lora_transceiver try_configure rejects a zero frequency", "[idfxx][radio]") {
    recording_transceiver radio;
    lora_link link = test_link;
    link.frequency = quanta::frequency::hertz{0};
    auto r = radio.try_configure(link);
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::errc::invalid_arg);
    TEST_ASSERT_TRUE(radio.applied.empty());
    TEST_ASSERT_TRUE(radio.modulation() == lora_modulation{});
}

TEST_CASE("lora_transceiver keeps the link parameters when a setter fails", "[idfxx][radio]") {
    recording_transceiver radio;
    const lora_modulation mod{.sf = spreading_factor::sf10};
    const lora_packet_params pkt{.preamble_length = 32};
    TEST_ASSERT_TRUE(radio.try_set_modulation(mod).has_value());
    TEST_ASSERT_TRUE(radio.try_set_packet_params(pkt).has_value());
    TEST_ASSERT_TRUE(radio.modulation() == mod);
    TEST_ASSERT_TRUE(radio.packet_params() == pkt);

    radio.failing = setting::modulation;
    TEST_ASSERT_FALSE(radio.try_set_modulation({.sf = spreading_factor::sf12}).has_value());
    TEST_ASSERT_TRUE(radio.modulation() == mod);

    radio.failing = setting::packet_params;
    TEST_ASSERT_FALSE(radio.try_set_packet_params({.preamble_length = 64}).has_value());
    TEST_ASSERT_TRUE(radio.packet_params() == pkt);
}

TEST_CASE("lora_transceiver checks the payload length of a transmit", "[idfxx][radio]") {
    recording_transceiver radio;
    const std::array<std::byte, 256> data{};
    const idfxx::byte_view bytes{data};

    for (size_t length : {size_t{0}, size_t{256}}) {
        auto started = radio.try_start_transmit(bytes.first(length));
        TEST_ASSERT_FALSE(started.has_value());
        TEST_ASSERT_TRUE(started.error() == idfxx::errc::invalid_arg);
        auto sent = radio.try_transmit(bytes.first(length));
        TEST_ASSERT_FALSE(sent.has_value());
        TEST_ASSERT_TRUE(sent.error() == idfxx::errc::invalid_arg);
        auto sent_in_time = radio.try_transmit(bytes.first(length), std::chrono::seconds(1));
        TEST_ASSERT_FALSE(sent_in_time.has_value());
        TEST_ASSERT_TRUE(sent_in_time.error() == idfxx::errc::invalid_arg);
    }
    TEST_ASSERT_EQUAL(0, radio.transmits);

    TEST_ASSERT_TRUE(radio.try_start_transmit(bytes.first(1)).has_value());
    TEST_ASSERT_TRUE(radio.try_start_transmit(bytes.first(255)).has_value());
    TEST_ASSERT_TRUE(radio.try_transmit(bytes.first(255)).has_value());
    TEST_ASSERT_EQUAL(3, radio.transmits);
}

TEST_CASE("lora_transceiver try_transmit waits for the air time and the margin", "[idfxx][radio]") {
    recording_transceiver radio;
    const std::array<std::byte, 16> data{};
    TEST_ASSERT_TRUE(radio.try_transmit(data).has_value());
    // 51.456 ms at the default modulation, plus 250 ms, rounded up.
    TEST_ASSERT_TRUE(radio.observed.has_value());
    TEST_ASSERT_TRUE(*radio.observed == std::chrono::milliseconds(302));
}

TEST_CASE("lora_transceiver rejects non-positive listen windows", "[idfxx][radio]") {
    using std::chrono::microseconds;
    recording_transceiver radio;
    radio.has_duty_cycling = true;
    const std::array<rx_duty_cycle, 4> invalid{{
        {microseconds(0), microseconds(1000)},
        {microseconds(-1), microseconds(1000)},
        {microseconds(1000), microseconds(0)},
        {microseconds(1000), microseconds(-1)},
    }};
    for (const auto& cycle : invalid) {
        auto from_windows = radio.try_start_listening(cycle.rx_period, cycle.sleep_period);
        TEST_ASSERT_FALSE(from_windows.has_value());
        TEST_ASSERT_TRUE(from_windows.error() == idfxx::errc::invalid_arg);
        auto from_cycle = radio.try_start_listening(cycle);
        TEST_ASSERT_FALSE(from_cycle.has_value());
        TEST_ASSERT_TRUE(from_cycle.error() == idfxx::errc::invalid_arg);
        auto from_optional = radio.try_start_listening(std::optional{cycle});
        TEST_ASSERT_FALSE(from_optional.has_value());
        TEST_ASSERT_TRUE(from_optional.error() == idfxx::errc::invalid_arg);
    }
    TEST_ASSERT_FALSE(radio.windows.has_value());
    TEST_ASSERT_EQUAL(0, radio.continuous_listens);

    const rx_duty_cycle shortest{microseconds(1), microseconds(1)};
    TEST_ASSERT_TRUE(radio.try_start_listening(shortest).has_value());
    TEST_ASSERT_TRUE(radio.windows == shortest);
}

TEST_CASE("lora_transceiver listens continuously without windows", "[idfxx][radio]") {
    recording_transceiver radio;
    radio.has_duty_cycling = true;
    TEST_ASSERT_TRUE(radio.try_start_listening(std::optional<rx_duty_cycle>{}).has_value());
    TEST_ASSERT_EQUAL(1, radio.continuous_listens);
    TEST_ASSERT_FALSE(radio.windows.has_value());

    const std::optional<rx_duty_cycle> cycle{{std::chrono::milliseconds(5), std::chrono::milliseconds(50)}};
    TEST_ASSERT_TRUE(radio.try_start_listening(cycle).has_value());
    TEST_ASSERT_EQUAL(1, radio.continuous_listens);
    TEST_ASSERT_TRUE(radio.windows == cycle);
}

TEST_CASE("lora_transceiver reports not_supported without hardware duty-cycled listening", "[idfxx][radio]") {
    recording_transceiver radio;
    auto r = radio.try_start_listening(std::chrono::milliseconds(5), std::chrono::milliseconds(50));
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::errc::not_supported);
    TEST_ASSERT_EQUAL(0, radio.continuous_listens);
}

TEST_CASE("lora_transceiver cancels an operation that does not complete in time", "[idfxx][radio]") {
    const std::array<std::byte, 1> data{};
    std::array<std::byte, 4> buffer{};
    constexpr std::chrono::milliseconds timeout{50};

    // The cancellation by the call itself becomes a timeout.
    recording_transceiver tx;
    tx.outcome.reset();
    auto sent = tx.try_transmit(data, timeout);
    TEST_ASSERT_FALSE(sent.has_value());
    TEST_ASSERT_TRUE(sent.error() == idfxx::errc::timeout);
    TEST_ASSERT_EQUAL(1, tx.standbys);

    recording_transceiver rx;
    rx.outcome.reset();
    auto received = rx.try_receive(buffer, timeout);
    TEST_ASSERT_FALSE(received.has_value());
    TEST_ASSERT_TRUE(received.error() == idfxx::errc::timeout);
    TEST_ASSERT_EQUAL(1, rx.standbys);
}

TEST_CASE("lora_transceiver returns a late completion", "[idfxx][radio]") {
    std::array<std::byte, 4> buffer{};
    constexpr std::chrono::milliseconds timeout{50};

    // The packet arrives between the end of the wait and the cancel. Nothing is left to cancel.
    recording_transceiver before_cancel;
    before_cancel.outcome.reset();
    before_cancel.outcome_after_wait = idfxx::result<void>{};
    before_cancel.receive_info.length = 3;
    auto r = before_cancel.try_receive(buffer, timeout);
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL(3, r->length);
    TEST_ASSERT_EQUAL(0, before_cancel.standbys);

    // The packet arrives while standby runs.
    recording_transceiver during_cancel;
    during_cancel.outcome.reset();
    during_cancel.outcome_at_standby = idfxx::result<void>{};
    during_cancel.receive_info.length = 4;
    r = during_cancel.try_receive(buffer, timeout);
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL(4, r->length);
    TEST_ASSERT_EQUAL(1, during_cancel.standbys);

    // A late failure is a completion too.
    recording_transceiver late_failure;
    late_failure.outcome.reset();
    late_failure.outcome_at_standby = idfxx::error(idfxx::errc::invalid_crc);
    r = late_failure.try_receive(buffer, timeout);
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::errc::invalid_crc);
}

TEST_CASE("lora_transceiver returns the other errors of an operation", "[idfxx][radio]") {
    std::array<std::byte, 4> buffer{};
    const std::array<std::error_code, 3> errors{
        make_error_code(idfxx::errc::invalid_crc),
        make_error_code(idfxx::errc::invalid_size),
        // Another task stopped the operation, so it is not a timeout.
        std::make_error_code(std::errc::operation_canceled),
    };
    for (const auto& expected : errors) {
        recording_transceiver radio;
        radio.outcome = idfxx::error(expected);
        auto r = radio.try_receive(buffer, std::chrono::milliseconds(50));
        TEST_ASSERT_FALSE(r.has_value());
        TEST_ASSERT_TRUE(r.error() == expected);
        TEST_ASSERT_EQUAL(0, radio.standbys);
    }

    // An operation that does not start.
    recording_transceiver radio;
    radio.start_error = idfxx::errc::invalid_state;
    auto r = radio.try_receive(buffer, std::chrono::milliseconds(50));
    TEST_ASSERT_FALSE(r.has_value());
    TEST_ASSERT_TRUE(r.error() == idfxx::errc::invalid_state);
    TEST_ASSERT_FALSE(radio.observed.has_value());
}

TEST_CASE("lora_transceiver try_scan_channel and try_channel_busy return the scan result", "[idfxx][radio]") {
    for (bool detected : {false, true}) {
        recording_transceiver radio;
        radio.scan_info.detected = detected;
        auto info = radio.try_scan_channel();
        TEST_ASSERT_TRUE(info.has_value());
        TEST_ASSERT_EQUAL(detected, info->detected);
        auto busy = radio.try_channel_busy();
        TEST_ASSERT_TRUE(busy.has_value());
        TEST_ASSERT_EQUAL(detected, *busy);
    }

    recording_transceiver stuck;
    stuck.outcome.reset();
    auto timed_out = stuck.try_channel_busy();
    TEST_ASSERT_FALSE(timed_out.has_value());
    TEST_ASSERT_TRUE(timed_out.error() == idfxx::errc::timeout);
    TEST_ASSERT_EQUAL(1, stuck.standbys);

    recording_transceiver in_use;
    in_use.start_error = idfxx::errc::invalid_state;
    auto info = in_use.try_scan_channel();
    TEST_ASSERT_FALSE(info.has_value());
    TEST_ASSERT_TRUE(info.error() == idfxx::errc::invalid_state);
    auto busy = in_use.try_channel_busy();
    TEST_ASSERT_FALSE(busy.has_value());
    TEST_ASSERT_TRUE(busy.error() == idfxx::errc::invalid_state);
}

TEST_CASE("lora_transceiver waits for the longest scan at the modulation", "[idfxx][radio]") {
    struct {
        lora_modulation mod;
        std::chrono::milliseconds wait;
    } const cases[] = {
        // 17 symbols of 1.024 ms are 17.408 ms. The 1000 ms window is added and the sum rounded up.
        {{.sf = spreading_factor::sf7, .bw = bandwidth::bw_125}, std::chrono::milliseconds(1018)},
        // 17 symbols of 32.768 ms are 557.056 ms.
        {{.sf = spreading_factor::sf12, .bw = bandwidth::bw_125}, std::chrono::milliseconds(1558)},
        // 17 symbols of 524.288 ms are 8912.896 ms, which is longer than the window.
        {{.sf = spreading_factor::sf12, .bw = bandwidth::bw_7_8}, std::chrono::milliseconds(9913)},
    };
    for (const auto& c : cases) {
        recording_transceiver radio;
        TEST_ASSERT_TRUE(radio.try_set_modulation(c.mod).has_value());
        TEST_ASSERT_TRUE(radio.try_scan_channel().has_value());
        TEST_ASSERT_TRUE(radio.observed.has_value());
        TEST_ASSERT_TRUE(*radio.observed == c.wait);

        radio.observed.reset();
        TEST_ASSERT_TRUE(radio.try_channel_busy().has_value());
        TEST_ASSERT_TRUE(radio.observed.has_value());
        TEST_ASSERT_TRUE(*radio.observed == c.wait);
    }
}

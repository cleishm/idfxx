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
#include <type_traits>
#include <utility>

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
// Reference air-times in microseconds from the classic Semtech LoRa equation.
// These are exact for SF7–SF12 and match RadioLib's getTimeOnAir. Each uses an
// 8-symbol preamble, coding rate 4/5, explicit header and CRC on (the type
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

// SF9 / BW125, 11-byte payload — the ping_pong example's configuration.
// Each bandwidth uses its exact value: 125 kHz divided by 2^n or by 3·2^n.
static_assert(time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_41_7}, {}, 16).count() == 3 * 51456);
static_assert(time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_20_8}, {}, 16).count() == 6 * 51456);
static_assert(time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_10_4}, {}, 16).count() == 12 * 51456);
static_assert(time_on_air({.sf = spreading_factor::sf7, .bw = bandwidth::bw_7_8}, {}, 16).count() == 16 * 51456);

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

// =============================================================================
// Duty-cycle windows (duty_cycle.hpp)
//
// sleep = Tsym·(preamble − 2·min_symbols), rx = (Tsym·(preamble + 12.25) −
// (sleep − 1ms))/2. The 12.25 symbols are the sync word,
// the start of frame and the header. Exact integer math, checked at compile time.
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
    TEST_ASSERT_FALSE(mod.low_data_rate_optimize);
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
// Blocking forms pass their timeout to the operation's future
// =============================================================================

namespace {

// A transceiver whose transmit and receive futures complete at once. Each waiter records the
// timeout that it receives.
class recording_transceiver : public lora_transceiver {
public:
    std::optional<std::optional<std::chrono::milliseconds>> observed;

private:
    template<typename T>
    idfxx::future<T> recording_future(T value) {
        return idfxx::future<T>{[this, value](std::optional<std::chrono::milliseconds> t) -> idfxx::result<T> {
            observed.emplace(t);
            return value;
        }};
    }

    chip_mode do_current_mode() const noexcept override { return chip_mode::stdby; }
    idfxx::result<void> do_standby() override { return {}; }
    idfxx::result<void> do_sleep() override { return {}; }
    idfxx::result<void> do_start_listening() override { return {}; }
    idfxx::result<idfxx::future<cad_info>> do_start_channel_scan() override {
        return idfxx::error(idfxx::errc::not_supported);
    }
    idfxx::result<void> do_set_frequency(quanta::frequency::hertz) override { return {}; }
    idfxx::result<void> do_set_output_power(quanta::electro::dbm, ramp_time) override { return {}; }
    idfxx::result<void> do_set_modulation(lora_modulation) override { return {}; }
    idfxx::result<void> do_set_packet_params(lora_packet_params) override { return {}; }
    idfxx::result<void> do_set_sync_word(lora_network) override { return {}; }
    idfxx::result<idfxx::future<void>> do_start_transmit(idfxx::byte_view) override {
        return idfxx::future<void>{[this](std::optional<std::chrono::milliseconds> t) -> idfxx::result<void> {
            observed.emplace(t);
            return {};
        }};
    }
    idfxx::result<idfxx::future<rx_info>> do_start_receive(idfxx::byte_span) override {
        return recording_future(rx_info{});
    }
    idfxx::result<rx_info> do_read_received(idfxx::byte_span) override { return rx_info{}; }
    idfxx::result<void> do_probe() override { return {}; }
    idfxx::result<packet_status> do_last_packet_status() override { return packet_status{}; }
    idfxx::result<quanta::electro::centi_dbm> do_current_rssi() override { return quanta::electro::centi_dbm{}; }
    idfxx::result<reception> do_reception_state() override { return reception::none; }
};

} // namespace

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

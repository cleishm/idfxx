// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx_rmt
// QEMU accepts the RMT's register writes but does not run the peripheral: channels can be created
// and configured there, but a transmission or reception never ends on its own. Tests that wait for
// one to end are tagged [hw]. The loopback tests send and receive on GPIO 4 (one pin, no wiring).
// Some tests also drive GPIO 5.

#include "idfxx/rmt"
#include "idfxx/intr_alloc"
#include "idfxx/sched"
#include "sdkconfig.h"
#include "unity.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <driver/rmt_types.h>
#include <esp_clk_tree.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <iterator>
#include <ranges>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <vector>

using namespace std::chrono_literals;
using namespace quanta::frequency_literals;
using namespace idfxx::rmt;

// =============================================================================
// Compile-time tests (static_assert)
// =============================================================================

// Channels, encoders and transfers are move-only.
static_assert(!std::is_copy_constructible_v<tx_channel>);
static_assert(!std::is_copy_assignable_v<tx_channel>);
static_assert(std::is_nothrow_move_constructible_v<tx_channel>);
static_assert(std::is_nothrow_move_assignable_v<tx_channel>);
static_assert(!std::is_copy_constructible_v<rx_channel>);
static_assert(std::is_nothrow_move_constructible_v<rx_channel>);
static_assert(!std::is_copy_constructible_v<tx_channel::transfer>);
static_assert(std::is_nothrow_move_constructible_v<tx_channel::transfer>);
static_assert(!std::is_copy_constructible_v<rx_channel::transfer>);
static_assert(std::is_nothrow_move_constructible_v<rx_channel::transfer>);
static_assert(!std::is_copy_constructible_v<bytes_encoder>);
static_assert(std::is_nothrow_move_constructible_v<bytes_encoder>);
static_assert(std::is_nothrow_move_constructible_v<copy_encoder>);
static_assert(std::is_nothrow_move_constructible_v<simple_encoder>);
static_assert(std::is_abstract_v<encoder>);
#if IDFXX_RMT_SUPPORTS_SYNC_GROUP
static_assert(!std::is_copy_constructible_v<sync_group>);
static_assert(std::is_nothrow_move_constructible_v<sync_group>);
#endif

// The pin and the resolution must be set.
static_assert(!std::is_default_constructible_v<tx_channel::config>);
static_assert(!std::is_default_constructible_v<rx_channel::config>);
static_assert(!std::is_default_constructible_v<bytes_encoder::config>);
static_assert(!std::is_default_constructible_v<receive_options>);
static_assert(std::is_default_constructible_v<transmit_options>);

// The capability macros are 0 or 1, so that they also work in C++ expressions.
static_assert(IDFXX_RMT_SUPPORTS_SYNC_GROUP == 0 || IDFXX_RMT_SUPPORTS_SYNC_GROUP == 1);
static_assert(IDFXX_RMT_SUPPORTS_RX_CARRIER == 0 || IDFXX_RMT_SUPPORTS_RX_CARRIER == 1);
#if CONFIG_IDF_TARGET_ESP32
static_assert(!IDFXX_RMT_SUPPORTS_SYNC_GROUP && !IDFXX_RMT_SUPPORTS_RX_CARRIER);
#endif

// A symbol has the size and layout of rmt_symbol_word_t.
static_assert(sizeof(symbol) == sizeof(rmt_symbol_word_t));
static_assert(alignof(symbol) == alignof(rmt_symbol_word_t));
static_assert(std::is_trivially_copyable_v<symbol>);
static_assert(std::to_underlying(level::low) == 0);
static_assert(std::to_underlying(level::high) == 1);

// Symbols and ticks are constexpr.
static_assert(ticks::max_count == 32767);
static_assert(ticks{}.count() == 0);
static_assert(ticks{32767}.count() == 32767);
static_assert(ticks::max() == ticks{32767});
static_assert(ticks{3} < ticks{4});
static_assert(symbol{} == symbol{level::low, ticks{0}, level::low, ticks{0}});
constexpr symbol test_symbol{level::high, ticks{1234}, level::low, ticks{32767}};
static_assert(test_symbol.level0() == level::high);
static_assert(test_symbol.duration0() == ticks{1234});
static_assert(test_symbol.level1() == level::low);
static_assert(test_symbol.duration1() == ticks{32767});
static_assert(std::bit_cast<uint32_t>(symbol{level::high, ticks{1}, level::high, ticks{2}}) ==
              (1u | (1u << 15) | (2u << 16) | (1u << 31)));

// to_ticks() converts constant durations when the code is compiled.
static_assert(to_ticks(300ns, 10_MHz) == ticks{3});
static_assert(to_ticks(1us, 1_MHz) == ticks{1});
static_assert(to_ticks(0ns, 10_MHz) == ticks{0});
static_assert(to_ticks(1s, 1_kHz) == ticks{1000});
static_assert(to_ticks(32767us, 1_MHz) == ticks{32767});
static_assert(to_ticks(3276700ns, 10_MHz) == ticks{32767});
static_assert(to_ticks(std::chrono::minutes{1}, 500_Hz) == ticks{30000});

// to_ticks() does not compile for a duration that is too long, negative or not a whole number of
// ticks. An immediate call that is not a constant expression makes the requirement false.
template<int64_t ns, int64_t hz>
concept to_ticks_compiles = requires {
    typename std::integral_constant<
        uint16_t,
        to_ticks(std::chrono::nanoseconds{ns}, quanta::frequency::hertz{hz}).count()>;
};
static_assert(to_ticks_compiles<300, 10'000'000>);
static_assert(to_ticks_compiles<3'276'700, 10'000'000>);
static_assert(!to_ticks_compiles<3'276'800, 10'000'000>); // 32768 ticks
static_assert(!to_ticks_compiles<250, 10'000'000>);       // 2.5 ticks
static_assert(!to_ticks_compiles<-100, 10'000'000>);      // negative
static_assert(!to_ticks_compiles<100, 0>);                // no resolution

// The same arithmetic, as the channels use it when the code runs.
static_assert(detail::duration_to_ticks(32767, 1, 1'000'000, 1'000'000).count == 32767);
static_assert(
    detail::duration_to_ticks(32768, 1, 1'000'000, 1'000'000).error == detail::tick_error::too_long
);
static_assert(
    detail::duration_to_ticks(1, 1, 1'000'000'000, 3'000'000).error == detail::tick_error::inexact
);
static_assert(
    detail::duration_to_ticks(INT64_MAX, 1, 1, 80'000'000).error == detail::tick_error::too_long
);
static_assert(
    detail::duration_to_ticks(INT64_MAX, 1, 1'000'000'000, 1).error == detail::tick_error::inexact
);
// The 32-bit and 64-bit greatest common divisors, and the path without a division.
static_assert(detail::positive_gcd(80'000'000, 1'000'000'000) == 40'000'000);
static_assert(detail::positive_gcd(4'294'967'295, 4'294'967'295) == 4'294'967'295);
static_assert(detail::positive_gcd(1'000'000'000'000, 10'000'000) == 10'000'000);
static_assert(detail::duration_to_ticks(32767, 1, 1, 1).count == 32767);          // whole seconds
static_assert(detail::duration_to_ticks(300, 1, 1'000'000'000, 10'000'000).count == 3);
static_assert(
    detail::duration_to_ticks(1, 1, 1'000'000'000'000, 1'000'000).error == detail::tick_error::inexact
); // 1 ps at 1 MHz
static_assert(detail::duration_to_ticks(1'000'000, 1, 1'000'000'000'000, 1'000'000).count == 1);
static_assert(
    detail::duration_to_ticks(1, 1, 1, 4'294'967'295).error == detail::tick_error::too_long
);
static_assert(to_ticks(std::chrono::duration<int64_t, std::pico>{100'000}, 10_MHz) == ticks{1});

// A symbol_writer is a random-access output range, but not a contiguous one, so that algorithms
// can't replace the 32-bit stores with memcpy.
static_assert(std::random_access_iterator<symbol_writer::iterator>);
static_assert(!std::contiguous_iterator<symbol_writer::iterator>);
static_assert(std::output_iterator<symbol_writer::iterator, symbol>);
static_assert(std::indirectly_writable<symbol_writer::iterator, symbol>);
static_assert(std::ranges::random_access_range<symbol_writer>);
static_assert(std::ranges::sized_range<symbol_writer>);
static_assert(std::ranges::output_range<symbol_writer, symbol>);
static_assert(!std::ranges::contiguous_range<symbol_writer>);
static_assert(std::is_same_v<std::iter_value_t<symbol_writer::iterator>, symbol>);

// The loop_forever tag can't be made from {}, so that {} selects transmit_options.
static_assert(!std::is_default_constructible_v<loop_forever_t>);

// =============================================================================
// Helpers
// =============================================================================

namespace {

constexpr auto loopback_pin = idfxx::gpio_4;
constexpr auto second_pin = idfxx::gpio_5;
constexpr auto resolution = 1_MHz; // 1 tick = 1 us

constexpr symbol pulse(uint32_t high_us, uint32_t low_us) {
    return symbol{
        level::high, ticks::make(high_us).value(), level::low, ticks::make(low_us).value()
    };
}

// True when a received duration is within 2 ticks of the sent one.
bool near(ticks received, uint32_t expected) {
    const int32_t d = static_cast<int32_t>(received.count()) - static_cast<int32_t>(expected);
    return d >= -2 && d <= 2;
}

constexpr receive_options loopback_receive{.min_pulse = 1us, .idle_threshold = 2ms};

// Sends each byte as one pulse of (byte + 1) microseconds.
size_t pulse_per_byte(idfxx::byte_view data, size_t written, symbol_writer& out, bool& done) {
    size_t n = 0;
    for (size_t i = written; i < data.size() && !out.empty(); ++i, ++n) {
        out.push(pulse(std::to_integer<uint32_t>(data[i]) + 1, 20));
    }
    done = written + n == data.size();
    return n;
}

// A custom encoder: a fixed header symbol, then the data as bytes.
class framed_encoder : public encoder {
public:
    framed_encoder(copy_encoder copy, bytes_encoder bytes)
        : _copy(std::move(copy))
        , _bytes(std::move(bytes)) {}

    int resets = 0;

private:
    encode_result do_encode(idfxx::byte_view data) noexcept override {
        encode_result total;
        if (!_header_sent) {
            auto r = encode(_copy, std::span{&header, 1});
            total.symbols += r.symbols;
            _header_sent = r.complete;
            if (r.memory_full || !r.complete) {
                total.memory_full = r.memory_full;
                return total;
            }
        }
        auto r = encode(_bytes, data);
        total.symbols += r.symbols;
        total.memory_full = r.memory_full;
        total.complete = r.complete;
        return total;
    }

    void do_reset() noexcept override {
        reset(_copy);
        reset(_bytes);
        _header_sent = false;
        ++resets;
    }

public:
    static constexpr symbol header = pulse(300, 100);

private:
    copy_encoder _copy;
    bytes_encoder _bytes;
    bool _header_sent = false;
};

constexpr symbol bit0 = pulse(20, 40);
constexpr symbol bit1 = pulse(60, 40);

tx_channel make_tx(idfxx::gpio pin = loopback_pin, size_t queue_depth = 4) {
    auto tx = tx_channel::make({.pin = pin, .resolution = resolution, .queue_depth = queue_depth});
    TEST_ASSERT_TRUE_MESSAGE(tx.has_value(), "tx_channel::make failed");
    return std::move(*tx);
}

rx_channel make_rx(idfxx::gpio pin = loopback_pin) {
    auto rx = rx_channel::make({.pin = pin, .resolution = resolution});
    TEST_ASSERT_TRUE_MESSAGE(rx.has_value(), "rx_channel::make failed");
    return std::move(*rx);
}

} // namespace

// =============================================================================
// Symbols and ticks
// =============================================================================

TEST_CASE("symbol has the bit layout of rmt_symbol_word_t", "[idfxx][rmt]") {
    const symbol s{level::high, ticks{1234}, level::low, ticks{32767}};
    auto w = std::bit_cast<rmt_symbol_word_t>(s);
    TEST_ASSERT_EQUAL_UINT32(1234, w.duration0);
    TEST_ASSERT_EQUAL_UINT32(1, w.level0);
    TEST_ASSERT_EQUAL_UINT32(32767, w.duration1);
    TEST_ASSERT_EQUAL_UINT32(0, w.level1);

    rmt_symbol_word_t w2{};
    w2.duration0 = 7;
    w2.level0 = 0;
    w2.duration1 = 9000;
    w2.level1 = 1;
    auto s2 = std::bit_cast<symbol>(w2);
    TEST_ASSERT_TRUE(s2.level0() == level::low);
    TEST_ASSERT_EQUAL_UINT16(7, s2.duration0().count());
    TEST_ASSERT_TRUE(s2.level1() == level::high);
    TEST_ASSERT_EQUAL_UINT16(9000, s2.duration1().count());
}

TEST_CASE("ticks::make checks the 15-bit range", "[idfxx][rmt]") {
    auto ok = ticks::make(32767);
    TEST_ASSERT_TRUE(ok.has_value());
    TEST_ASSERT_EQUAL_UINT16(32767, ok->count());

    auto zero = ticks::make(0);
    TEST_ASSERT_TRUE(zero.has_value());
    TEST_ASSERT_EQUAL_UINT16(0, zero->count());

    auto too_big = ticks::make(32768);
    TEST_ASSERT_FALSE(too_big.has_value());
    TEST_ASSERT_TRUE(too_big.error() == idfxx::errc::invalid_arg);
}

// =============================================================================
// symbol_writer
// =============================================================================

TEST_CASE("symbol_writer push fills the free slots and then reports full", "[idfxx][rmt]") {
    std::array<symbol, 3> buf{};
    symbol_writer out{buf};
    TEST_ASSERT_EQUAL_UINT32(3, out.size());
    TEST_ASSERT_TRUE(out.push(pulse(1, 2)));
    TEST_ASSERT_EQUAL_UINT32(2, out.size());
    TEST_ASSERT_TRUE(out.push(pulse(3, 4)));
    TEST_ASSERT_TRUE(out.push(pulse(5, 6)));
    TEST_ASSERT_TRUE(out.empty());
    TEST_ASSERT_FALSE(out.push(pulse(7, 8)));
    TEST_ASSERT_TRUE(buf[0] == pulse(1, 2));
    TEST_ASSERT_TRUE(buf[1] == pulse(3, 4));
    TEST_ASSERT_TRUE(buf[2] == pulse(5, 6));
}

TEST_CASE("symbol_writer begin moves past the pushed symbols", "[idfxx][rmt]") {
    std::array<symbol, 4> buf{};
    symbol_writer out{buf};
    out.push(pulse(1, 1));
    const std::array<symbol, 3> more{pulse(2, 2), pulse(3, 3), pulse(4, 4)};
    std::copy(more.begin(), more.end(), out.begin());
    TEST_ASSERT_TRUE(buf[0] == pulse(1, 1));
    TEST_ASSERT_TRUE(buf[1] == pulse(2, 2));
    TEST_ASSERT_TRUE(buf[3] == pulse(4, 4));
}

TEST_CASE("symbol_writer stores whole symbols through std algorithms", "[idfxx][rmt]") {
    std::array<symbol, 6> buf{};

    {
        symbol_writer out{buf};
        const std::array<symbol, 2> src{pulse(10, 20), pulse(30, 40)};
        auto end = std::copy(src.begin(), src.end(), out.begin());
        TEST_ASSERT_EQUAL_INT32(2, static_cast<int32_t>(end - out.begin()));
        TEST_ASSERT_TRUE(buf[0] == pulse(10, 20));
        TEST_ASSERT_TRUE(buf[1] == pulse(30, 40));
    }
    {
        symbol_writer out{buf};
        const std::array<symbol, 6> src{pulse(1, 1), pulse(2, 2), pulse(3, 3),
                                        pulse(4, 4), pulse(5, 5), pulse(6, 6)};
        std::ranges::copy(src, out.begin());
        for (size_t i = 0; i < buf.size(); ++i) {
            TEST_ASSERT_TRUE(buf[i] == src[i]);
        }
    }
    {
        symbol_writer out{buf};
        std::fill(out.begin(), out.end(), pulse(7, 8));
        for (const auto& s : buf) {
            TEST_ASSERT_TRUE(s == pulse(7, 8));
        }
        std::ranges::fill(out, pulse(9, 9));
        TEST_ASSERT_TRUE(buf[5] == pulse(9, 9));
    }
    {
        symbol_writer out{buf};
        const std::array<uint8_t, 3> widths{5, 6, 7};
        std::transform(widths.begin(), widths.end(), out.begin(), [](uint8_t w) {
            return pulse(w, w);
        });
        TEST_ASSERT_TRUE(buf[2] == pulse(7, 7));
    }
    {
        // Slot-to-slot copies go through the slots' values, not their addresses.
        symbol_writer out{buf};
        out[0] = pulse(11, 12);
        out[1] = out[0];
        TEST_ASSERT_TRUE(buf[1] == pulse(11, 12));
        TEST_ASSERT_TRUE(static_cast<symbol>(out[1]) == pulse(11, 12));
    }
}

// =============================================================================
// Encoders (no peripheral needed)
// =============================================================================

TEST_CASE("built-in encoders can be created and moved", "[idfxx][rmt]") {
    auto bytes = bytes_encoder::make({.bit0 = bit0, .bit1 = bit1});
    TEST_ASSERT_TRUE(bytes.has_value());
    auto copy = copy_encoder::make();
    TEST_ASSERT_TRUE(copy.has_value());
    auto simple = simple_encoder::make(pulse_per_byte);
    TEST_ASSERT_TRUE(simple.has_value());
    auto simple_cfg = simple_encoder::make(pulse_per_byte, {.min_chunk_size = 4});
    TEST_ASSERT_TRUE(simple_cfg.has_value());

    bytes_encoder moved{std::move(*bytes)};
    *bytes = std::move(moved);
    simple_encoder moved_simple{std::move(*simple)};
    *simple = std::move(moved_simple);
}

TEST_CASE("simple_encoder rejects a minimum chunk size of 0", "[idfxx][rmt]") {
    auto enc = simple_encoder::make(pulse_per_byte, {.min_chunk_size = 0});
    TEST_ASSERT_FALSE(enc.has_value());
    TEST_ASSERT_TRUE(enc.error() == idfxx::errc::invalid_arg);
}

TEST_CASE("simple_encoder keeps a lambda with captures", "[idfxx][rmt]") {
    int calls = 0;
    auto enc = simple_encoder::make([&calls](idfxx::byte_view, size_t, symbol_writer&, bool& done) {
        ++calls;
        done = true;
        return size_t{0};
    });
    TEST_ASSERT_TRUE(enc.has_value());
    TEST_ASSERT_EQUAL_INT32(0, calls);
}

TEST_CASE("custom encoder can be created and moved", "[idfxx][rmt]") {
    auto copy = copy_encoder::make();
    auto bytes = bytes_encoder::make({.bit0 = bit0, .bit1 = bit1});
    TEST_ASSERT_TRUE(copy.has_value() && bytes.has_value());
    framed_encoder enc{std::move(*copy), std::move(*bytes)};
    framed_encoder moved{std::move(enc)};
    TEST_ASSERT_EQUAL_INT32(0, moved.resets);
}

// =============================================================================
// Channel configuration errors (checked before the driver is called)
// =============================================================================

TEST_CASE("tx_channel::make rejects invalid configurations", "[idfxx][rmt]") {
    auto nc = tx_channel::make({.pin = idfxx::gpio::nc(), .resolution = resolution});
    TEST_ASSERT_TRUE(!nc && nc.error() == idfxx::errc::invalid_arg);

    auto zero_res = tx_channel::make({.pin = loopback_pin, .resolution = 0_Hz});
    TEST_ASSERT_TRUE(!zero_res && zero_res.error() == idfxx::errc::invalid_arg);

    auto no_queue =
        tx_channel::make({.pin = loopback_pin, .resolution = resolution, .queue_depth = 0});
    TEST_ASSERT_TRUE(!no_queue && no_queue.error() == idfxx::errc::invalid_arg);

    auto prio4 = tx_channel::make(
        {.pin = loopback_pin, .resolution = resolution, .intr_level = idfxx::intr_level::level_4}
    );
    TEST_ASSERT_TRUE(!prio4 && prio4.error() == idfxx::errc::invalid_arg);

    auto nmi = tx_channel::make(
        {.pin = loopback_pin, .resolution = resolution, .intr_level = idfxx::intr_level::nmi}
    );
    TEST_ASSERT_TRUE(!nmi && nmi.error() == idfxx::errc::invalid_arg);
}

TEST_CASE("rx_channel::make rejects invalid configurations", "[idfxx][rmt]") {
    auto nc = rx_channel::make({.pin = idfxx::gpio::nc(), .resolution = resolution});
    TEST_ASSERT_TRUE(!nc && nc.error() == idfxx::errc::invalid_arg);

    auto zero_res = rx_channel::make({.pin = loopback_pin, .resolution = 0_Hz});
    TEST_ASSERT_TRUE(!zero_res && zero_res.error() == idfxx::errc::invalid_arg);

    auto prio = rx_channel::make(
        {.pin = loopback_pin, .resolution = resolution, .intr_level = idfxx::intr_level::level_5}
    );
    TEST_ASSERT_TRUE(!prio && prio.error() == idfxx::errc::invalid_arg);
}

TEST_CASE("channels accept the low and medium interrupt levels", "[idfxx][rmt]") {
    auto tx = tx_channel::make(
        {.pin = loopback_pin, .resolution = resolution, .intr_level = idfxx::intr_level::level_3}
    );
    TEST_ASSERT_TRUE(tx.has_value());
    auto rx = rx_channel::make(
        {.pin = second_pin, .resolution = resolution, .intr_level = idfxx::intr_level::level_3}
    );
    TEST_ASSERT_TRUE(rx.has_value());
}

TEST_CASE("channels accept the lowest interrupt level", "[idfxx][rmt]") {
    auto tx = tx_channel::make(
        {.pin = loopback_pin, .resolution = resolution, .intr_level = idfxx::intr_level::level_1}
    );
    TEST_ASSERT_TRUE(tx.has_value());
}

// =============================================================================
// Channels on the peripheral
// =============================================================================

TEST_CASE("tx_channel reports its configuration", "[idfxx][rmt]") {
    auto tx = make_tx();
    TEST_ASSERT_TRUE(tx.enabled());
    TEST_ASSERT_TRUE(tx.pin() == loopback_pin);
    TEST_ASSERT_EQUAL_INT32(1'000'000, static_cast<int32_t>(tx.resolution().count()));

    auto odd =
        tx_channel::make({.pin = second_pin, .resolution = resolution, .mem_block_symbols = 63});
    TEST_ASSERT_TRUE(!odd && odd.error() == idfxx::errc::invalid_arg);
}

TEST_CASE("tx_channel converts durations to ticks when the code runs", "[idfxx][rmt]") {
    auto tx = make_tx();
    auto t = tx.try_to_ticks(250us);
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_EQUAL_UINT16(250, t->count());
    TEST_ASSERT_TRUE(tx.try_to_ticks(32767us).has_value());
    TEST_ASSERT_TRUE(tx.try_to_ticks(32768us).error() == idfxx::errc::invalid_arg);
    TEST_ASSERT_TRUE(tx.try_to_ticks(1500ns).error() == idfxx::errc::invalid_arg);
    TEST_ASSERT_TRUE(tx.try_to_ticks(-1us).error() == idfxx::errc::invalid_arg);
}

TEST_CASE("rx_channel converts ticks to durations", "[idfxx][rmt]") {
    auto rx = make_rx();
    auto ns = rx.try_to_duration(ticks{40});
    TEST_ASSERT_TRUE(ns.has_value());
    TEST_ASSERT_EQUAL_INT32(40'000, static_cast<int32_t>(ns->count()));
    auto us = rx.try_to_duration<std::chrono::microseconds>(ticks{40});
    TEST_ASSERT_EQUAL_INT32(40, static_cast<int32_t>(us->count()));
    auto ms = rx.try_to_duration<std::chrono::milliseconds>(ticks{1500});
    TEST_ASSERT_TRUE(!ms && ms.error() == idfxx::errc::invalid_arg); // 1.5 ms
    auto ms_ok = rx.try_to_duration<std::chrono::milliseconds>(ticks{2000});
    TEST_ASSERT_EQUAL_INT32(2, static_cast<int32_t>(ms_ok->count()));
}

// The rate that the driver makes from the default clock source when 3 MHz is requested. No target
// has a default source that 3 MHz divides exactly.
static int64_t rounded_3mhz() {
    uint32_t source = 0;
    TEST_ASSERT_EQUAL(
        ESP_OK,
        esp_clk_tree_src_get_freq_hz(
            static_cast<soc_module_clk_t>(RMT_CLK_SRC_DEFAULT),
            ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED,
            &source
        )
    );
    const uint32_t divider = (source + 1'500'000) / 3'000'000;
    return source / divider;
}

TEST_CASE("tx_channel reports and uses the real resolution", "[idfxx][rmt]") {
    auto tx = tx_channel::make({.pin = loopback_pin, .resolution = 3_MHz});
    TEST_ASSERT_TRUE(tx.has_value());
    const int64_t real = tx->resolution().count();
    TEST_ASSERT_NOT_EQUAL_INT32(3'000'000, static_cast<int32_t>(real));
    TEST_ASSERT_EQUAL_INT32(static_cast<int32_t>(rounded_3mhz()), static_cast<int32_t>(real));
    // 1 us is 3 ticks of the requested rate, but not a whole number of ticks of the real rate.
    TEST_ASSERT_TRUE(tx->try_to_ticks(1us).error_or({}) == idfxx::errc::invalid_arg);
}

TEST_CASE("rx_channel reports and uses the real resolution", "[idfxx][rmt]") {
    auto rx = rx_channel::make({.pin = loopback_pin, .resolution = 3_MHz});
    TEST_ASSERT_TRUE(rx.has_value());
    const int64_t real = rx->resolution().count();
    TEST_ASSERT_NOT_EQUAL_INT32(3'000'000, static_cast<int32_t>(real));
    TEST_ASSERT_EQUAL_INT32(static_cast<int32_t>(rounded_3mhz()), static_cast<int32_t>(real));
    // 3 ticks are 1 us at the requested rate, but not a whole number of microseconds at the real
    // rate.
    auto us = rx->try_to_duration<std::chrono::microseconds>(ticks{3});
    TEST_ASSERT_TRUE(us.error_or({}) == idfxx::errc::invalid_arg);
}

TEST_CASE("tx_channel enable and disable are idempotent", "[idfxx][rmt]") {
    auto tx = make_tx();
    TEST_ASSERT_TRUE(tx.try_enable().has_value());
    TEST_ASSERT_TRUE(tx.try_disable().has_value());
    TEST_ASSERT_FALSE(tx.enabled());
    TEST_ASSERT_TRUE(tx.try_disable().has_value());

    const std::array<symbol, 1> s{pulse(10, 10)};
    auto r = tx.try_start_transmit(s);
    TEST_ASSERT_TRUE(!r && r.error() == idfxx::errc::invalid_state);

    TEST_ASSERT_TRUE(tx.try_enable().has_value());
    TEST_ASSERT_TRUE(tx.enabled());
}

TEST_CASE("tx_channel rejects empty data and a loop count of 0", "[idfxx][rmt]") {
    auto tx = make_tx();
    auto r = tx.try_transmit(std::span<const symbol>{});
    TEST_ASSERT_TRUE(!r && r.error() == idfxx::errc::invalid_arg);
#if SOC_RMT_SUPPORT_TX_LOOP_COUNT
    const std::array<symbol, 1> s{pulse(10, 10)};
    auto loop0 = tx.try_transmit(s, {.loop_count = 0});
    TEST_ASSERT_TRUE(!loop0 && loop0.error() == idfxx::errc::invalid_arg);
#endif
}

TEST_CASE("tx_channel switches its pin only while disabled", "[idfxx][rmt]") {
    auto tx = make_tx();
    auto busy = tx.try_switch_gpio(second_pin);
    TEST_ASSERT_TRUE(!busy && busy.error() == idfxx::errc::invalid_state);
    TEST_ASSERT_TRUE(tx.try_disable().has_value());
    auto nc = tx.try_switch_gpio(idfxx::gpio::nc());
    TEST_ASSERT_TRUE(!nc && nc.error() == idfxx::errc::invalid_arg);
    TEST_ASSERT_TRUE(tx.try_switch_gpio(second_pin).has_value());
    TEST_ASSERT_TRUE(tx.pin() == second_pin);
    TEST_ASSERT_TRUE(tx.try_switch_gpio(loopback_pin, true).has_value());
    TEST_ASSERT_TRUE(tx.try_enable().has_value());
}

TEST_CASE("tx_channel checks carriers", "[idfxx][rmt]") {
    auto tx = make_tx();
    auto ok = tx.try_set_carrier(tx_channel::carrier{.frequency = 38_kHz, .duty_cycle = 0.33f});
    TEST_ASSERT_TRUE(ok.has_value());
    auto zero = tx.try_set_carrier(tx_channel::carrier{.frequency = 0_Hz});
    TEST_ASSERT_TRUE(!zero && zero.error() == idfxx::errc::invalid_arg);
    auto duty = tx.try_set_carrier(tx_channel::carrier{.frequency = 38_kHz, .duty_cycle = 1.0f});
    TEST_ASSERT_TRUE(!duty && duty.error() == idfxx::errc::invalid_arg);
    TEST_ASSERT_TRUE(tx.try_set_carrier(std::nullopt).has_value());
}

#if IDFXX_RMT_SUPPORTS_RX_CARRIER
TEST_CASE("rx_channel checks carriers", "[idfxx][rmt]") {
    auto rx = make_rx();
    TEST_ASSERT_TRUE(rx.try_set_carrier(rx_channel::carrier{.frequency = 38_kHz}).has_value());
    auto zero = rx.try_set_carrier(rx_channel::carrier{.frequency = 0_Hz});
    TEST_ASSERT_TRUE(!zero && zero.error() == idfxx::errc::invalid_arg);
    TEST_ASSERT_TRUE(rx.try_set_carrier(std::nullopt).has_value());
}
#endif

// =============================================================================
// Loopback: TX and RX on one pin
// =============================================================================

TEST_CASE("loopback: symbols sent are received", "[idfxx][rmt][hw]") {
    auto rx = make_rx();
    auto tx = make_tx();
    std::array<symbol, 64> buf{};
    const std::array<symbol, 3> sent{pulse(100, 50), pulse(200, 50), pulse(300, 50)};

    auto t = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(tx.try_transmit(sent).has_value());
    auto got = t->try_wait_for(100ms);
    TEST_ASSERT_TRUE(got.has_value());
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(3, static_cast<int32_t>(got->size()));
    for (size_t i = 0; i < sent.size(); ++i) {
        TEST_ASSERT_TRUE((*got)[i].level0() == level::high);
        TEST_ASSERT_TRUE(near((*got)[i].duration0(), sent[i].duration0().count()));
    }
    TEST_ASSERT_TRUE(t->done());
}

TEST_CASE("loopback: bytes_encoder sends each bit as its symbol", "[idfxx][rmt][hw]") {
    auto rx = make_rx();
    auto tx = make_tx();
    auto enc = bytes_encoder::make({.bit0 = bit0, .bit1 = bit1});
    TEST_ASSERT_TRUE(enc.has_value());
    std::array<symbol, 64> buf{};
    const std::array<uint8_t, 1> data{0xA5};

    auto t = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(tx.try_transmit(*enc, data).has_value());
    auto got = t->try_wait_for(100ms);
    TEST_ASSERT_TRUE(got.has_value());
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(8, static_cast<int32_t>(got->size()));
    uint8_t decoded = 0;
    for (size_t i = 0; i < 8; ++i) {
        const bool one = (*got)[i].duration0().count() > 40;
        decoded = static_cast<uint8_t>((decoded << 1) | (one ? 1 : 0));
    }
    TEST_ASSERT_EQUAL_HEX8(0xA5, decoded);
}

TEST_CASE("loopback: simple_encoder writes symbols through symbol_writer", "[idfxx][rmt][hw]") {
    auto rx = make_rx();
    auto tx = make_tx();
    auto enc = simple_encoder::make(pulse_per_byte);
    TEST_ASSERT_TRUE(enc.has_value());
    std::array<symbol, 64> buf{};
    const std::array<uint8_t, 4> data{49, 99, 149, 199};

    auto t = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(tx.try_transmit(*enc, data).has_value());
    auto got = t->try_wait_for(100ms);
    TEST_ASSERT_TRUE(got.has_value());
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(4, static_cast<int32_t>(got->size()));
    for (size_t i = 0; i < data.size(); ++i) {
        TEST_ASSERT_TRUE(near((*got)[i].duration0(), data[i] + 1u));
    }
}

TEST_CASE("loopback: custom encoder composes built-in encoders", "[idfxx][rmt][hw]") {
    auto rx = make_rx();
    auto tx = make_tx();
    auto copy = copy_encoder::make();
    auto bytes = bytes_encoder::make({.bit0 = bit0, .bit1 = bit1});
    framed_encoder enc{std::move(*copy), std::move(*bytes)};
    std::array<symbol, 64> buf{};
    const std::array<uint8_t, 1> data{0x0F};

    for (int round = 0; round < 2; ++round) {
        auto t = rx.try_start_receive(buf, loopback_receive);
        TEST_ASSERT_TRUE(t.has_value());
        TEST_ASSERT_TRUE(tx.try_transmit(enc, data).has_value());
        auto got = t->try_wait_for(100ms);
        TEST_ASSERT_TRUE(got.has_value());
        TEST_ASSERT_GREATER_OR_EQUAL_INT32(9, static_cast<int32_t>(got->size()));
        TEST_ASSERT_TRUE(near((*got)[0].duration0(), 300));
        TEST_ASSERT_TRUE(near((*got)[1].duration0(), 20)); // first bit of 0x0F is 0
        TEST_ASSERT_TRUE(near((*got)[8].duration0(), 60)); // last bit is 1
    }
    TEST_ASSERT_EQUAL_INT32(2, enc.resets);
}

TEST_CASE("loopback: a long transmission refills the channel memory", "[idfxx][rmt][hw]") {
    auto rx = make_rx();
    auto tx = make_tx();
    std::vector<symbol> sent(200, pulse(15, 15));
    std::array<symbol, 256> buf{};

    auto t = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(tx.try_transmit(sent).has_value());
    auto got = t->try_wait_for(100ms);
    TEST_ASSERT_TRUE(got.has_value());
#if SOC_RMT_SUPPORT_RX_PINGPONG
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(200, static_cast<int32_t>(got->size()));
#else
    TEST_ASSERT_GREATER_THAN_INT32(0, static_cast<int32_t>(got->size()));
#endif
}

// =============================================================================
// Transfers
// =============================================================================

TEST_CASE("start_transmit runs queued transmissions in order", "[idfxx][rmt][hw]") {
    auto tx = make_tx(loopback_pin, 2);
    std::vector<symbol> long_burst(40, pulse(500, 500)); // 40 ms
    const std::array<symbol, 1> short_burst{pulse(10, 10)};

    auto a = tx.try_start_transmit(long_burst);
    auto b = tx.try_start_transmit(short_burst);
    auto c = tx.try_start_transmit(short_burst); // the channel holds 2: waits for space
    TEST_ASSERT_TRUE(a.has_value() && b.has_value() && c.has_value());
    // c could start only after a ended. b and c follow a.
    TEST_ASSERT_TRUE(a->done());
    TEST_ASSERT_TRUE(c->try_wait().has_value());
    TEST_ASSERT_TRUE(b->done());
    TEST_ASSERT_TRUE(a->try_wait().has_value());
    TEST_ASSERT_TRUE(b->try_wait().has_value());
}

TEST_CASE("transfer wait with a timeout reports a transmission that runs on", "[idfxx][rmt][hw]") {
    auto tx = make_tx();
    std::vector<symbol> burst(50, pulse(1000, 1000)); // 100 ms
    auto t = tx.try_start_transmit(burst);
    TEST_ASSERT_TRUE(t.has_value());
    auto early = t->try_wait_for(10ms);
    TEST_ASSERT_TRUE(!early && early.error() == idfxx::errc::timeout);
    TEST_ASSERT_FALSE(t->done());
    TEST_ASSERT_TRUE(t->try_wait_for(500ms).has_value());
    TEST_ASSERT_TRUE(t->done());
}

TEST_CASE("transfer destructor waits for the transmission", "[idfxx][rmt][hw]") {
    auto tx = make_tx();
    std::vector<symbol> burst(20, pulse(1000, 1000)); // 40 ms
    const auto start = std::chrono::steady_clock::now();
    {
        auto t = tx.try_start_transmit(burst);
        TEST_ASSERT_TRUE(t.has_value());
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(35, static_cast<int32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()));
}

TEST_CASE("loop_forever repeats until the transfer stops it", "[idfxx][rmt][hw]") {
    auto tx = make_tx();
    const std::array<symbol, 2> s{pulse(100, 100), pulse(200, 200)};
    auto t = tx.try_start_transmit(s, loop_forever);
    TEST_ASSERT_TRUE(t.has_value());
    auto early = t->try_wait_for(20ms);
    TEST_ASSERT_TRUE(!early && early.error() == idfxx::errc::timeout);

    auto blocked = tx.try_start_transmit(s);
    TEST_ASSERT_TRUE(!blocked && blocked.error() == idfxx::errc::invalid_state);
    auto blocked_forever = tx.try_start_transmit(s, loop_forever);
    TEST_ASSERT_TRUE(!blocked_forever && blocked_forever.error() == idfxx::errc::invalid_state);

    TEST_ASSERT_TRUE(t->try_stop().has_value());
    TEST_ASSERT_TRUE(t->done());
    auto r = t->try_wait();
    TEST_ASSERT_TRUE(!r && r.error() == std::errc::operation_canceled);
    TEST_ASSERT_TRUE(tx.enabled());
    TEST_ASSERT_TRUE(t->try_stop().has_value()); // has ended: does nothing
}

TEST_CASE("loop_forever transfer destructor stops the transmission", "[idfxx][rmt]") {
    auto tx = make_tx();
    const std::array<symbol, 1> s{pulse(100, 100)};
    {
        auto t = tx.try_start_transmit(s, loop_forever);
        TEST_ASSERT_TRUE(t.has_value());
    }
    // A new loop can start, so the old one has ended.
    auto t = tx.try_start_transmit(s, loop_forever);
    TEST_ASSERT_TRUE(t.has_value());
}

TEST_CASE("the channel transmits again after a loop_forever transfer stops", "[idfxx][rmt][hw]") {
    auto tx = make_tx();
    const std::array<symbol, 1> s{pulse(100, 100)};
    {
        auto t = tx.try_start_transmit(s, loop_forever);
        TEST_ASSERT_TRUE(t.has_value());
        idfxx::delay(10ms);
    }
    TEST_ASSERT_TRUE(tx.try_transmit(s).has_value());
}

TEST_CASE("stop is only for loop_forever transfers", "[idfxx][rmt]") {
    auto tx = make_tx();
    const std::array<symbol, 1> s{pulse(10, 10)};
    auto t = tx.try_start_transmit(s);
    TEST_ASSERT_TRUE(t.has_value());
    auto r = t->try_stop();
    TEST_ASSERT_TRUE(!r && r.error() == idfxx::errc::invalid_state);
    TEST_ASSERT_TRUE(tx.try_disable().has_value()); // ends it, so that the destructor returns
    TEST_ASSERT_TRUE(t->done());
}

// QEMU does not run the peripheral, so a started transmission stays in progress there until
// disable() stops it. The tests below that are not tagged [hw] rely on that.

TEST_CASE("disable cancels the transmission in progress", "[idfxx][rmt]") {
    auto tx = make_tx();
    std::vector<symbol> burst(50, pulse(1000, 1000)); // 100 ms
    auto t = tx.try_start_transmit(burst);
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_FALSE(t->done());
    TEST_ASSERT_TRUE(tx.try_disable().has_value());
    TEST_ASSERT_TRUE(t->done());
    auto r = t->try_wait();
    TEST_ASSERT_TRUE(!r && r.error() == std::errc::operation_canceled);
    auto r2 = t->try_wait_for(10ms);
    TEST_ASSERT_TRUE(!r2 && r2.error() == std::errc::operation_canceled);
}

TEST_CASE("disable keeps the queued transmissions queued", "[idfxx][rmt]") {
    auto tx = make_tx(loopback_pin, 4);
    std::vector<symbol> burst(50, pulse(1000, 1000)); // 100 ms each
    auto a = tx.try_start_transmit(burst);
    auto b = tx.try_start_transmit(burst);
    TEST_ASSERT_TRUE(a.has_value() && b.has_value());
    TEST_ASSERT_TRUE(tx.try_disable().has_value());
    TEST_ASSERT_TRUE(a->done());
    TEST_ASSERT_FALSE(b->done());
    auto r = b->try_wait_for(20ms);
    TEST_ASSERT_TRUE(!r && r.error() == idfxx::errc::timeout);
    TEST_ASSERT_FALSE(b->done());
    // b starts when the channel is enabled again.
    TEST_ASSERT_TRUE(tx.try_enable().has_value());
    TEST_ASSERT_FALSE(b->done());
    TEST_ASSERT_TRUE(tx.try_disable().has_value());
    auto rb = b->try_wait();
    TEST_ASSERT_TRUE(!rb && rb.error() == std::errc::operation_canceled);
}

TEST_CASE("transfer destructor on a disabled channel returns without waiting", "[idfxx][rmt]") {
    auto tx = make_tx(loopback_pin, 4);
    std::vector<symbol> burst(50, pulse(1000, 1000)); // 100 ms each
    auto a = tx.try_start_transmit(burst);
    TEST_ASSERT_TRUE(a.has_value());
    {
        auto b = tx.try_start_transmit(burst);
        auto c = tx.try_start_transmit(burst, transmit_options{});
        TEST_ASSERT_TRUE(b.has_value() && c.has_value());
        TEST_ASSERT_TRUE(tx.try_disable().has_value());
        // b and c are queued on a disabled channel. Their destructors cancel them.
    }
    TEST_ASSERT_TRUE(a->done());
    TEST_ASSERT_TRUE(tx.try_enable().has_value());
    TEST_ASSERT_TRUE(tx.try_disable().has_value());
}

TEST_CASE("loop_forever transfer destructor on a disabled channel cancels it", "[idfxx][rmt]") {
    auto tx = make_tx(loopback_pin, 4);
    std::vector<symbol> burst(50, pulse(1000, 1000)); // 100 ms
    const std::array<symbol, 1> s{pulse(100, 100)};
    auto a = tx.try_start_transmit(burst);
    TEST_ASSERT_TRUE(a.has_value());
    {
        auto loop = tx.try_start_transmit(s, loop_forever);
        TEST_ASSERT_TRUE(loop.has_value());
        TEST_ASSERT_TRUE(tx.try_disable().has_value());
    }
    // Enabling starts the canceled loop at once (a ended), and stops it.
    TEST_ASSERT_TRUE(tx.try_enable().has_value());
    auto again = tx.try_start_transmit(s, loop_forever);
    TEST_ASSERT_TRUE(again.has_value());
}

TEST_CASE("a blocking transmit that disable stops reports operation_canceled", "[idfxx][rmt]") {
    auto tx = make_tx();
    std::vector<symbol> burst(100, pulse(1000, 1000)); // 200 ms
    std::thread disabler([&]() {
        idfxx::delay(20ms);
        tx.try_disable();
    });
    auto r = tx.try_transmit(burst);
    disabler.join();
    TEST_ASSERT_TRUE(!r && r.error() == std::errc::operation_canceled);
}

TEST_CASE("transfer try_wait with a zero or negative timeout returns at once", "[idfxx][rmt]") {
    auto tx = make_tx();
    std::vector<symbol> burst(50, pulse(1000, 1000)); // 100 ms
    auto t = tx.try_start_transmit(burst);
    TEST_ASSERT_TRUE(t.has_value());
    const auto start = std::chrono::steady_clock::now();
    auto zero = t->try_wait_for(0ms);
    auto negative = t->try_wait_for(-10ms);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_ASSERT_TRUE(!zero && zero.error() == idfxx::errc::timeout);
    TEST_ASSERT_TRUE(!negative && negative.error() == idfxx::errc::timeout);
    TEST_ASSERT_LESS_THAN_INT32(5, static_cast<int32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()));
    TEST_ASSERT_TRUE(tx.try_disable().has_value()); // ends it, so that the destructor returns
}

TEST_CASE("transfer try_wait with a short timeout waits until it has passed", "[idfxx][rmt]") {
    auto tx = make_tx();
    std::vector<symbol> burst(50, pulse(1000, 1000)); // 100 ms
    auto t = tx.try_start_transmit(burst);
    TEST_ASSERT_TRUE(t.has_value());
    const auto start = std::chrono::steady_clock::now();
    auto r = t->try_wait_for(1ms);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_ASSERT_TRUE(!r && r.error() == idfxx::errc::timeout);
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(1000, static_cast<int32_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()));
    TEST_ASSERT_TRUE(tx.try_disable().has_value());
}

TEST_CASE("transfer try_wait with a huge timeout has no limit", "[idfxx][rmt]") {
    auto tx = make_tx();
    std::vector<symbol> burst(100, pulse(1000, 1000)); // 200 ms

    // The other task disables the channel. Until then, the wait does not time out.
    auto t = tx.try_start_transmit(burst);
    TEST_ASSERT_TRUE(t.has_value());
    std::thread disabler([&]() {
        idfxx::delay(20ms);
        tx.try_disable();
    });
    auto r = t->try_wait_for(std::chrono::hours::max());
    disabler.join();
    TEST_ASSERT_TRUE(!r && r.error() == std::errc::operation_canceled);

    TEST_ASSERT_TRUE(tx.try_enable().has_value());
    auto t2 = tx.try_start_transmit(burst);
    TEST_ASSERT_TRUE(t2.has_value());
    std::thread disabler2([&]() {
        idfxx::delay(20ms);
        tx.try_disable();
    });
    auto r2 = t2->try_wait_for(std::chrono::duration<double>(1e300));
    disabler2.join();
    TEST_ASSERT_TRUE(!r2 && r2.error() == std::errc::operation_canceled);
}

TEST_CASE("a queued transmission resumes after the channel is enabled", "[idfxx][rmt][hw]") {
    auto tx = make_tx(loopback_pin, 4);
    std::vector<symbol> burst(50, pulse(1000, 1000)); // 100 ms
    const std::array<symbol, 1> s{pulse(10, 10)};
    auto a = tx.try_start_transmit(burst);
    auto b = tx.try_start_transmit(s);
    TEST_ASSERT_TRUE(a.has_value() && b.has_value());
    TEST_ASSERT_TRUE(tx.try_disable().has_value());
    TEST_ASSERT_FALSE(b->done());
    TEST_ASSERT_TRUE(tx.try_enable().has_value());
    TEST_ASSERT_TRUE(b->try_wait_for(100ms).has_value());
    auto ra = a->try_wait();
    TEST_ASSERT_TRUE(!ra && ra.error() == std::errc::operation_canceled);
}

TEST_CASE("loopback: a canceled transmission stays off the pin", "[idfxx][rmt][hw]") {
    auto rx = make_rx();
    auto tx = make_tx(loopback_pin, 4);
    std::vector<symbol> burst(50, pulse(1000, 1000)); // 100 ms
    const std::array<symbol, 3> canceled{pulse(400, 50), pulse(400, 50), pulse(400, 50)};
    const std::array<symbol, 3> sent{pulse(100, 50), pulse(150, 50), pulse(200, 50)};
    std::array<symbol, 64> buf{};

    auto a = tx.try_start_transmit(burst);
    TEST_ASSERT_TRUE(a.has_value());
    {
        auto b = tx.try_start_transmit(canceled);
        TEST_ASSERT_TRUE(b.has_value());
        TEST_ASSERT_TRUE(tx.try_disable().has_value());
    }
    idfxx::delay(5ms); // the line is idle before the reception starts
    auto t = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(tx.try_enable().has_value());
    TEST_ASSERT_TRUE(tx.try_transmit(sent).has_value());
    auto got = t->try_wait_for(100ms);
    TEST_ASSERT_TRUE(got.has_value());
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(3, static_cast<int32_t>(got->size()));
    for (size_t i = 0; i < sent.size(); ++i) {
        TEST_ASSERT_TRUE(near((*got)[i].duration0(), sent[i].duration0().count()));
    }
}

TEST_CASE("disable stops the transmission in progress at once", "[idfxx][rmt][hw]") {
    auto tx = make_tx(loopback_pin, 4);
    std::vector<symbol> burst(50, pulse(1000, 1000)); // 100 ms
    auto a = tx.try_start_transmit(burst);
    TEST_ASSERT_TRUE(a.has_value());
    idfxx::delay(10ms);
    const auto start = std::chrono::steady_clock::now();
    TEST_ASSERT_TRUE(tx.try_disable().has_value());
    TEST_ASSERT_TRUE(a->done());
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_ASSERT_LESS_THAN_INT32(20, static_cast<int32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()));

    TEST_ASSERT_TRUE(tx.try_enable().has_value());
    const std::array<symbol, 1> s{pulse(10, 10)};
    TEST_ASSERT_TRUE(tx.try_transmit(s).has_value());
}

TEST_CASE("stop ends a loop_forever transmission queued behind another", "[idfxx][rmt][hw]") {
    auto rx = make_rx();
    auto tx = make_tx(loopback_pin, 4);
    std::vector<symbol> burst(10, pulse(1000, 1000)); // 20 ms
    const std::array<symbol, 1> s{pulse(100, 100)};
    auto a = tx.try_start_transmit(burst);
    auto loop = tx.try_start_transmit(s, loop_forever);
    TEST_ASSERT_TRUE(a.has_value() && loop.has_value());
    // stop() waits for a to complete and for the loop to start, then stops it.
    TEST_ASSERT_TRUE(loop->try_stop().has_value());
    TEST_ASSERT_TRUE(a->try_wait().has_value());
    auto r = loop->try_wait();
    TEST_ASSERT_TRUE(!r && r.error() == std::errc::operation_canceled);

    // The pin is quiet: nothing is received.
    std::array<symbol, 16> buf{};
    auto quiet = rx.try_receive(buf, loopback_receive, 30ms);
    TEST_ASSERT_TRUE(!quiet && quiet.error() == idfxx::errc::timeout);
}

TEST_CASE("a blocking transmit waits while the channel is disabled", "[idfxx][rmt][hw]") {
    auto tx = make_tx(loopback_pin, 4);
    std::vector<symbol> burst(50, pulse(1000, 1000)); // 100 ms
    const std::array<symbol, 1> s{pulse(10, 10)};
    auto a = tx.try_start_transmit(burst);
    TEST_ASSERT_TRUE(a.has_value());

    std::atomic<bool> finished{false};
    idfxx::result<void> result{};
    std::thread sender([&]() {
        result = tx.try_transmit(s);
        finished = true;
    });
    idfxx::delay(10ms); // the other task's transmission is queued behind a
    TEST_ASSERT_TRUE(tx.try_disable().has_value());
    // The queued transmission waits for the channel.
    idfxx::delay(50ms);
    const bool finished_while_disabled = finished;
    TEST_ASSERT_TRUE(tx.try_enable().has_value());
    for (int i = 0; i < 100 && !finished; ++i) {
        idfxx::delay(1ms);
    }
    sender.join();
    TEST_ASSERT_FALSE(finished_while_disabled);
    TEST_ASSERT_TRUE(result.has_value());
}

TEST_CASE("disable while queued transmissions end back to back", "[idfxx][rmt][hw]") {
    // Each disable() lands at a different point of a chain of short transmissions, often while the
    // interrupt handler ends one and starts the next. After each round, every transmission has
    // ended (complete or canceled), and none is still sending.
    auto rx = make_rx();
    auto tx = make_tx(loopback_pin, 4);
    std::vector<std::vector<symbol>> data(4, std::vector<symbol>(4, pulse(20, 20))); // 160 us each
    for (int round = 0; round < 200; ++round) {
        std::vector<tx_channel::transfer> transfers;
        for (auto& d : data) {
            auto t = tx.try_start_transmit(d);
            TEST_ASSERT_TRUE(t.has_value());
            transfers.push_back(std::move(*t));
        }
        esp_rom_delay_us(static_cast<uint32_t>((round * 37) % 700));
        TEST_ASSERT_TRUE(tx.try_disable().has_value());
        TEST_ASSERT_TRUE(tx.try_enable().has_value());
        for (auto& t : transfers) {
            auto r = t.try_wait_for(100ms);
            TEST_ASSERT_TRUE(r.has_value() || r.error() == std::errc::operation_canceled);
        }
        // The data of the canceled transmissions can be freed now: nothing sends it.
        for (auto& d : data) {
            std::fill(d.begin(), d.end(), symbol{});
        }
        std::array<symbol, 16> buf{};
        auto quiet = rx.try_receive(buf, loopback_receive, 5ms);
        TEST_ASSERT_TRUE(!quiet && quiet.error() == idfxx::errc::timeout);
        for (auto& d : data) {
            std::fill(d.begin(), d.end(), pulse(20, 20));
        }
    }
}

TEST_CASE("disable ends a loop_forever transmission", "[idfxx][rmt]") {
    auto tx = make_tx();
    const std::array<symbol, 1> s{pulse(100, 100)};
    auto t = tx.try_start_transmit(s, loop_forever);
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(tx.try_disable().has_value());
    TEST_ASSERT_TRUE(t->done());
    auto r = t->try_wait();
    TEST_ASSERT_TRUE(!r && r.error() == std::errc::operation_canceled);
    TEST_ASSERT_TRUE(t->try_stop().has_value()); // has ended: does nothing
    TEST_ASSERT_TRUE(tx.try_enable().has_value());
    auto again = tx.try_start_transmit(s, loop_forever);
    TEST_ASSERT_TRUE(again.has_value());
}

// =============================================================================
// Levels, long outputs and full buffers
// =============================================================================

TEST_CASE("end_level sets the level of the pin after a transmission", "[idfxx][rmt][hw]") {
    auto rx = make_rx(); // enables the pin's input, so that its level can be read
    auto tx = make_tx();
    const std::array<symbol, 1> s{pulse(10, 10)};
    TEST_ASSERT_TRUE(tx.try_transmit(s, {.end_level = level::high}).has_value());
    idfxx::delay(1ms);
    TEST_ASSERT_TRUE(loopback_pin.get_level() == idfxx::gpio::level::high);
    TEST_ASSERT_TRUE(tx.try_transmit(s, {.end_level = level::low}).has_value());
    idfxx::delay(1ms);
    TEST_ASSERT_TRUE(loopback_pin.get_level() == idfxx::gpio::level::low);
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 2)
TEST_CASE("initial_level sets the level of the pin before any transmission", "[idfxx][rmt][hw]") {
    auto rx = make_rx(); // enables the pin's input, so that its level can be read
    {
        auto tx = tx_channel::make(
            {.pin = loopback_pin, .resolution = resolution, .initial_level = level::high}
        );
        TEST_ASSERT_TRUE(tx.has_value());
        idfxx::delay(1ms);
        TEST_ASSERT_TRUE(loopback_pin.get_level() == idfxx::gpio::level::high);
    }
    auto tx = tx_channel::make(
        {.pin = loopback_pin, .resolution = resolution, .initial_level = level::low}
    );
    TEST_ASSERT_TRUE(tx.has_value());
    idfxx::delay(1ms);
    TEST_ASSERT_TRUE(loopback_pin.get_level() == idfxx::gpio::level::low);
}
#endif

TEST_CASE("loopback: encoders write outputs larger than the channel memory", "[idfxx][rmt][hw]") {
    auto rx = make_rx();
    auto tx = make_tx();
    std::array<symbol, 512> buf{};

    // simple_encoder: one symbol per byte, 200 symbols.
    std::vector<uint8_t> bytes(200, 9); // 10 us pulses
    auto simple = simple_encoder::make(pulse_per_byte);
    TEST_ASSERT_TRUE(simple.has_value());
    auto t = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(tx.try_transmit(*simple, bytes).has_value());
    auto got = t->try_wait_for(200ms);
    TEST_ASSERT_TRUE(got.has_value());
#if SOC_RMT_SUPPORT_RX_PINGPONG
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(200, static_cast<int32_t>(got->size()));
    TEST_ASSERT_TRUE(near((*got)[199].duration0(), 10));
#endif

    // Custom encoder: a header and 8 symbols per byte, 1 + 240 symbols.
    auto copy = copy_encoder::make();
    auto bits = bytes_encoder::make({.bit0 = bit0, .bit1 = bit1});
    framed_encoder framed{std::move(*copy), std::move(*bits)};
    std::vector<uint8_t> data(30, 0xF0);
    auto t2 = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(t2.has_value());
    TEST_ASSERT_TRUE(tx.try_transmit(framed, data).has_value());
    auto got2 = t2->try_wait_for(200ms);
    TEST_ASSERT_TRUE(got2.has_value());
#if SOC_RMT_SUPPORT_RX_PINGPONG
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(241, static_cast<int32_t>(got2->size()));
    TEST_ASSERT_TRUE(near((*got2)[0].duration0(), 300));
    TEST_ASSERT_TRUE(near((*got2)[1].duration0(), 60));   // 0xF0: first bit 1
    TEST_ASSERT_TRUE(near((*got2)[240].duration0(), 20)); // last bit 0
#endif
}

TEST_CASE("loopback: an rx transfer keeps its symbols after a later reception starts", "[idfxx][rmt][hw]") {
    auto rx = make_rx();
    auto tx = make_tx();
    std::array<symbol, 16> buf1{};
    std::array<symbol, 16> buf2{};
    const std::array<symbol, 2> first{pulse(100, 50), pulse(200, 50)};
    const std::array<symbol, 2> second{pulse(300, 50), pulse(400, 50)};

    auto t1 = rx.try_start_receive(buf1, loopback_receive);
    TEST_ASSERT_TRUE(t1.has_value());
    TEST_ASSERT_TRUE(tx.try_transmit(first).has_value());
    auto ended = t1->try_wait_for(100ms);
    TEST_ASSERT_TRUE(ended.has_value());

    auto t2 = rx.try_start_receive(buf2, loopback_receive);
    TEST_ASSERT_TRUE(t2.has_value());
    TEST_ASSERT_TRUE(tx.try_transmit(second).has_value());
    auto got2 = t2->try_wait_for(100ms);
    TEST_ASSERT_TRUE(got2.has_value());
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(2, static_cast<int32_t>(got2->size()));
    TEST_ASSERT_TRUE(near((*got2)[0].duration0(), 300));

    // t1 still reports its own symbols.
    auto got1 = t1->try_wait();
    TEST_ASSERT_TRUE(got1.has_value());
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(2, static_cast<int32_t>(got1->size()));
    TEST_ASSERT_TRUE(near((*got1)[0].duration0(), 100));
    TEST_ASSERT_TRUE(near((*got1)[1].duration0(), 200));
}

TEST_CASE("loopback: a full buffer keeps the first symbols", "[idfxx][rmt][hw]") {
    auto rx = make_rx();
    auto tx = make_tx();
    std::array<symbol, 4> buf{};
    std::vector<symbol> sent;
    for (uint32_t i = 0; i < 10; ++i) {
        sent.push_back(pulse(100 + 20 * i, 50));
    }
    auto t = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(tx.try_transmit(sent).has_value());
    auto got = t->try_wait_for(100ms);
    TEST_ASSERT_TRUE(got.has_value());
    TEST_ASSERT_GREATER_THAN_INT32(0, static_cast<int32_t>(got->size()));
    TEST_ASSERT_LESS_OR_EQUAL_INT32(4, static_cast<int32_t>(got->size()));
    TEST_ASSERT_TRUE(near((*got)[0].duration0(), 100));
}

#if SOC_RMT_SUPPORT_TX_LOOP_COUNT
TEST_CASE("loopback: a loop count repeats the symbols", "[idfxx][rmt][hw]") {
    auto rx = make_rx();
    auto tx = make_tx();
    std::array<symbol, 64> buf{};
    const std::array<symbol, 1> s{pulse(100, 100)};

    auto t = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(tx.try_transmit(s, {.loop_count = 5}).has_value());
    auto got = t->try_wait_for(100ms);
    TEST_ASSERT_TRUE(got.has_value());
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(5, static_cast<int32_t>(got->size()));
}
#endif

TEST_CASE("receive times out and stops when no signal arrives", "[idfxx][rmt]") {
    auto rx = make_rx();
    std::array<symbol, 16> buf{};
    auto r = rx.try_receive(buf, loopback_receive, 30ms);
    TEST_ASSERT_TRUE(!r && r.error() == idfxx::errc::timeout);
    TEST_ASSERT_TRUE(rx.enabled());

    // The channel can receive again.
    auto t = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(t.has_value());
    auto busy = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(!busy && busy.error() == idfxx::errc::invalid_state);
    TEST_ASSERT_TRUE(t->try_stop().has_value());
    TEST_ASSERT_TRUE(t->done());
    auto stopped = t->try_wait();
    TEST_ASSERT_TRUE(!stopped && stopped.error() == std::errc::operation_canceled);
    auto stopped_timeout = t->try_wait_for(10ms);
    TEST_ASSERT_TRUE(!stopped_timeout && stopped_timeout.error() == std::errc::operation_canceled);
}

TEST_CASE("an rx transfer keeps its result after a later reception starts", "[idfxx][rmt]") {
    auto rx = make_rx();
    std::array<symbol, 16> buf1{};
    std::array<symbol, 16> buf2{};
    auto t1 = rx.try_start_receive(buf1, loopback_receive);
    TEST_ASSERT_TRUE(t1.has_value());
    TEST_ASSERT_TRUE(t1->try_stop().has_value());
    auto t2 = rx.try_start_receive(buf2, loopback_receive);
    TEST_ASSERT_TRUE(t2.has_value());
    TEST_ASSERT_FALSE(t2->done());
    auto r1 = t1->try_wait();
    TEST_ASSERT_TRUE(!r1 && r1.error() == std::errc::operation_canceled);
    // Destroying t1 does not stop t2.
    *t1 = std::move(*t2);
    TEST_ASSERT_FALSE(t1->done());
    TEST_ASSERT_TRUE(t1->try_stop().has_value());
    auto r2 = t1->try_wait();
    TEST_ASSERT_TRUE(!r2 && r2.error() == std::errc::operation_canceled);
}

TEST_CASE("rx transfer destructor stops the reception", "[idfxx][rmt]") {
    auto rx = make_rx();
    std::array<symbol, 16> buf{};
    {
        auto t = rx.try_start_receive(buf, loopback_receive);
        TEST_ASSERT_TRUE(t.has_value());
    }
    auto again = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(again.has_value());
}

TEST_CASE("rx_channel disable cancels the reception", "[idfxx][rmt]") {
    auto rx = make_rx();
    std::array<symbol, 16> buf{};
    auto t = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(t.has_value());
    TEST_ASSERT_TRUE(rx.try_disable().has_value());
    TEST_ASSERT_TRUE(t->done());
    auto canceled = t->try_wait();
    TEST_ASSERT_TRUE(!canceled && canceled.error() == std::errc::operation_canceled);
    auto r = rx.try_start_receive(buf, loopback_receive);
    TEST_ASSERT_TRUE(!r && r.error() == idfxx::errc::invalid_state);
    TEST_ASSERT_TRUE(rx.try_enable().has_value());
}

TEST_CASE("a blocking receive that disable stops reports operation_canceled", "[idfxx][rmt]") {
    auto rx = make_rx();
    std::array<symbol, 16> buf{};
    std::thread disabler([&]() {
        idfxx::delay(20ms);
        rx.try_disable();
    });
    auto r = rx.try_receive(buf, loopback_receive, 1s);
    disabler.join();
    TEST_ASSERT_TRUE(!r && r.error() == std::errc::operation_canceled);
}

TEST_CASE("receive with a zero or negative timeout returns at once", "[idfxx][rmt]") {
    auto rx = make_rx();
    std::array<symbol, 16> buf{};
    const auto start = std::chrono::steady_clock::now();
    auto zero = rx.try_receive(buf, loopback_receive, 0ms);
    auto negative = rx.try_receive(buf, loopback_receive, -10ms);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_ASSERT_TRUE(!zero && zero.error() == idfxx::errc::timeout);
    TEST_ASSERT_TRUE(!negative && negative.error() == idfxx::errc::timeout);
    TEST_ASSERT_LESS_THAN_INT32(5, static_cast<int32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()));
}

TEST_CASE("receive with a huge timeout has no limit", "[idfxx][rmt]") {
    auto rx = make_rx();
    std::array<symbol, 16> buf{};
    std::thread disabler([&]() {
        idfxx::delay(20ms);
        rx.try_disable();
    });
    auto r = rx.try_receive(buf, loopback_receive, std::chrono::hours::max());
    disabler.join();
    TEST_ASSERT_TRUE(!r && r.error() == std::errc::operation_canceled);
}

TEST_CASE("rx_channel rejects empty buffers and invalid options", "[idfxx][rmt]") {
    auto rx = make_rx();
    std::array<symbol, 16> buf{};
    auto empty = rx.try_start_receive(std::span<symbol>{}, loopback_receive);
    TEST_ASSERT_TRUE(!empty && empty.error() == idfxx::errc::invalid_arg);
    auto zero_idle = rx.try_start_receive(buf, {.idle_threshold = 0ns});
    TEST_ASSERT_TRUE(!zero_idle && zero_idle.error() == idfxx::errc::invalid_arg);
    auto long_idle = rx.try_start_receive(buf, {.idle_threshold = 1s}); // > 32767 ticks
    TEST_ASSERT_TRUE(!long_idle && long_idle.error() == idfxx::errc::invalid_arg);
}

#if IDFXX_RMT_SUPPORTS_SYNC_GROUP
TEST_CASE("sync_group starts the transmissions of its channels together", "[idfxx][rmt][hw]") {
    auto a = make_tx(loopback_pin);
    auto b = make_tx(second_pin);
    auto empty = sync_group::make(std::span<const std::reference_wrapper<tx_channel>>{});
    TEST_ASSERT_TRUE(!empty && empty.error() == idfxx::errc::invalid_arg);

    auto group = sync_group::make({a, b});
    TEST_ASSERT_TRUE(group.has_value());
    const std::array<symbol, 1> s{pulse(100, 100)};
    auto ta = a.try_start_transmit(s);
    TEST_ASSERT_TRUE(ta.has_value());
    TEST_ASSERT_FALSE(ta->done()); // waits for b
    auto tb = b.try_start_transmit(s);
    TEST_ASSERT_TRUE(tb.has_value());
    TEST_ASSERT_TRUE(ta->try_wait_for(100ms).has_value());
    TEST_ASSERT_TRUE(tb->try_wait_for(100ms).has_value());
    TEST_ASSERT_TRUE(group->try_reset().has_value());
}
#endif

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
TEST_CASE("exception API: loopback through the throwing methods", "[idfxx][rmt][hw]") {
    idfxx::rmt::rx_channel rx({.pin = loopback_pin, .resolution = resolution});
    idfxx::rmt::tx_channel tx({.pin = loopback_pin, .resolution = resolution});
    idfxx::rmt::bytes_encoder enc({.bit0 = bit0, .bit1 = bit1});
    std::array<symbol, 64> buf{};
    const std::array<uint8_t, 1> data{0x81};

    auto t = rx.start_receive(buf, loopback_receive);
    tx.transmit(enc, data);
    auto got = t.wait_for(100ms);
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(8, static_cast<int32_t>(got.size()));
    TEST_ASSERT_EQUAL_UINT16(1000, tx.to_ticks(1ms).count());
    const auto us = rx.to_duration<std::chrono::microseconds>(ticks{5});
    TEST_ASSERT_EQUAL_INT32(5, static_cast<int32_t>(us.count()));

    bool threw = false;
    try {
        std::ignore = tx.to_ticks(40ms);
    } catch (const std::system_error& e) {
        threw = e.code() == idfxx::errc::invalid_arg;
    }
    TEST_ASSERT_TRUE(threw);
}
#endif

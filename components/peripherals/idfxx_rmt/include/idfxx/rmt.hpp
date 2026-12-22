// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/rmt>
 * @file rmt.hpp
 * @brief Pulse trains on the RMT (Remote Control Transceiver) peripheral.
 *
 * @defgroup idfxx_rmt RMT Component
 * @brief Type-safe transmission and reception of pulse trains with the ESP32 RMT peripheral.
 *
 * The RMT peripheral sends and receives signals as a series of symbols. A symbol is two pulses.
 * Each pulse has a level (high or low) and a duration in ticks. The channel's resolution sets the
 * length of one tick.
 *
 * - @ref idfxx::rmt::tx_channel "tx_channel" sends symbols on a pin. An encoder turns the data
 *   that the app passes into symbols. Typical uses are addressable LEDs (WS2812), infrared remote
 *   controls and stepper pulses.
 * - @ref idfxx::rmt::rx_channel "rx_channel" records the pulses on a pin as symbols. Typical uses
 *   are infrared receivers and single-wire sensors.
 * - @ref idfxx::rmt::bytes_encoder "bytes_encoder", @ref idfxx::rmt::copy_encoder "copy_encoder"
 *   and @ref idfxx::rmt::simple_encoder "simple_encoder" turn data into symbols. A custom encoder
 *   derives from @ref idfxx::rmt::encoder "encoder".
 * - @ref idfxx::rmt::sync_group "sync_group" starts the transmissions of several channels at the
 *   same time.
 *
 * Depends on @ref idfxx_core for error handling, @ref idfxx_gpio for pins and @ref idfxx_hw_support
 * for interrupt levels.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/byte_view>
#include <idfxx/chrono>
#include <idfxx/error>
#include <idfxx/gpio>
#include <idfxx/intr_alloc>
#include <idfxx/required>

#include <bit>
#include <chrono>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <esp_idf_version.h>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <quanta/frequency>
#include <soc/soc_caps.h>
#include <span>
#include <type_traits>
#include <utility>

/** @cond INTERNAL */
struct rmt_encoder_t;
struct rmt_channel_t;
/** @endcond */

/**
 * @brief Defined as 1 when the target has @ref idfxx::rmt::sync_group, otherwise as 0.
 *
 * Every target except the ESP32 can start several TX channels at the same time. Test this macro
 * with `#if` around code that uses @ref idfxx::rmt::sync_group.
 */
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
// ESP-IDF 6 moved this capability from soc/soc_caps.h to the RMT HAL (hal/rmt_ll.h), which a public
// header can't include. Every target with an RMT peripheral has it, except the ESP32. The
// component's sources check this value against hal/rmt_ll.h.
#if CONFIG_IDF_TARGET_ESP32
#define IDFXX_RMT_SUPPORTS_SYNC_GROUP 0
#else
#define IDFXX_RMT_SUPPORTS_SYNC_GROUP 1
#endif
#elif defined(SOC_RMT_SUPPORT_TX_SYNCHRO)
#define IDFXX_RMT_SUPPORTS_SYNC_GROUP 1
#else
#define IDFXX_RMT_SUPPORTS_SYNC_GROUP 0
#endif

/**
 * @brief Defined as 1 when an RX channel can remove a carrier, otherwise as 0.
 *
 * Every target except the ESP32 can remove a carrier from a received signal. Test this macro with
 * `#if` around code that uses @ref idfxx::rmt::rx_channel::carrier.
 */
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
// Moved to hal/rmt_ll.h in ESP-IDF 6, as above.
#if CONFIG_IDF_TARGET_ESP32
#define IDFXX_RMT_SUPPORTS_RX_CARRIER 0
#else
#define IDFXX_RMT_SUPPORTS_RX_CARRIER 1
#endif
#elif defined(SOC_RMT_SUPPORT_RX_DEMODULATION)
#define IDFXX_RMT_SUPPORTS_RX_CARRIER 1
#else
#define IDFXX_RMT_SUPPORTS_RX_CARRIER 0
#endif

/**
 * @headerfile <idfxx/rmt>
 * @brief RMT channels, symbols and encoders.
 */
namespace idfxx::rmt {

// ======================================================================
// Symbols
// ======================================================================

/**
 * @headerfile <idfxx/rmt>
 * @brief The level of one pulse of a symbol.
 */
enum class level : uint8_t {
    low = 0,  ///< Low level.
    high = 1, ///< High level.
};

/**
 * @headerfile <idfxx/rmt>
 * @brief The duration of one pulse of a symbol, in ticks of the channel's resolution.
 *
 * A duration holds 15 bits, so it is at most @ref max_count ticks. A duration of 0 ticks ends a
 * transmission.
 *
 * A duration from a constant is checked when the code is compiled. A duration from a value that is
 * known only when the code runs is made with @ref make.
 *
 * @code
 * constexpr idfxx::rmt::ticks t{40};                  // checked when the code is compiled
 * auto r = idfxx::rmt::ticks::make(count);            // checked when the code runs
 * @endcode
 */
class ticks {
public:
    /** @brief The largest duration, in ticks. */
    static constexpr uint32_t max_count = 0x7fff;

    /** @brief Creates a duration of 0 ticks. */
    constexpr ticks() noexcept = default;

    /**
     * @brief Creates a duration from a constant number of ticks.
     *
     * The compiler rejects a count that is larger than @ref max_count.
     *
     * @param count The number of ticks. Must be a constant expression.
     */
    consteval explicit ticks(uint32_t count)
        : _count(_checked(count)) {}

    /**
     * @brief Creates a duration from a number of ticks.
     *
     * @param count The number of ticks.
     * @return The duration, or an error.
     * @retval idfxx::errc::invalid_arg The count is larger than @ref max_count.
     */
    [[nodiscard]] static constexpr result<ticks> make(uint32_t count) {
        if (count > max_count) {
            return error(errc::invalid_arg);
        }
        return ticks{_unchecked{}, static_cast<uint16_t>(count)};
    }

    /**
     * @brief Returns the largest duration.
     * @return A duration of @ref max_count ticks.
     */
    [[nodiscard]] static constexpr ticks max() noexcept {
        return ticks{_unchecked{}, static_cast<uint16_t>(max_count)};
    }

    /**
     * @brief Returns the number of ticks.
     * @return The number of ticks, from 0 to @ref max_count.
     */
    [[nodiscard]] constexpr uint16_t count() const noexcept { return _count; }

    /**
     * @brief Compares two durations.
     * @return The ordering of the two durations.
     */
    [[nodiscard]] constexpr auto operator<=>(const ticks&) const noexcept = default;

private:
    /// @cond INTERNAL
    struct _unchecked {};
    constexpr ticks(_unchecked, uint16_t count) noexcept
        : _count(count) {}
    static void _count_exceeds_15_bits();
    static consteval uint16_t _checked(uint32_t count) {
        if (count > max_count) {
            _count_exceeds_15_bits(); // not constexpr: a count that is too large does not compile
        }
        return static_cast<uint16_t>(count);
    }
    friend class symbol;
    template<typename Rep, typename Period>
    friend consteval ticks to_ticks(std::chrono::duration<Rep, Period>, quanta::frequency::hertz);
    /// @endcond

    uint16_t _count = 0;
};

/**
 * @headerfile <idfxx/rmt>
 * @brief A symbol: two pulses, each with a level and a duration.
 *
 * A channel sends the first pulse and then the second pulse. A symbol has the same size and layout
 * as ESP-IDF's `rmt_symbol_word_t`.
 *
 * @code
 * using idfxx::rmt::level;
 * using idfxx::rmt::ticks;
 *
 * // At 10 MHz, 1 tick is 100 ns: 400 ns high, then 800 ns low.
 * constexpr idfxx::rmt::symbol bit0{level::high, ticks{4}, level::low, ticks{8}};
 * @endcode
 */
class symbol {
public:
    /** @brief Creates a symbol with two low pulses of 0 ticks. */
    constexpr symbol() noexcept = default;

    /**
     * @brief Creates a symbol from two pulses.
     *
     * @param level0 The level of the first pulse.
     * @param duration0 The duration of the first pulse.
     * @param level1 The level of the second pulse.
     * @param duration1 The duration of the second pulse.
     */
    constexpr symbol(level level0, ticks duration0, level level1, ticks duration1) noexcept
        : _word(
              static_cast<uint32_t>(duration0.count()) |
              (static_cast<uint32_t>(std::to_underlying(level0)) << 15) |
              (static_cast<uint32_t>(duration1.count()) << 16) |
              (static_cast<uint32_t>(std::to_underlying(level1)) << 31)
          ) {}

    /**
     * @brief Returns the level of the first pulse.
     * @return The level of the first pulse.
     */
    [[nodiscard]] constexpr level level0() const noexcept {
        return static_cast<level>((_word >> 15) & 1);
    }

    /**
     * @brief Returns the duration of the first pulse.
     * @return The duration of the first pulse.
     */
    [[nodiscard]] constexpr ticks duration0() const noexcept {
        return ticks{ticks::_unchecked{}, static_cast<uint16_t>(_word & ticks::max_count)};
    }

    /**
     * @brief Returns the level of the second pulse.
     * @return The level of the second pulse.
     */
    [[nodiscard]] constexpr level level1() const noexcept {
        return static_cast<level>((_word >> 31) & 1);
    }

    /**
     * @brief Returns the duration of the second pulse.
     * @return The duration of the second pulse.
     */
    [[nodiscard]] constexpr ticks duration1() const noexcept {
        return ticks{ticks::_unchecked{}, static_cast<uint16_t>((_word >> 16) & ticks::max_count)};
    }

    /**
     * @brief Compares two symbols for equality.
     * @return True if the two symbols are equal.
     */
    [[nodiscard]] constexpr bool operator==(const symbol&) const noexcept = default;

private:
    uint32_t _word = 0;
};

/** @cond INTERNAL */
namespace detail {

// Why a duration can't be converted to ticks.
enum class tick_error : uint8_t { none, not_positive_resolution, negative, too_long, inexact };

struct tick_conversion {
    uint32_t count = 0;
    tick_error error = tick_error::none;
};

// Converts count × (num / den) seconds to ticks of hz. Never overflows: it gives up as soon as the
// result would exceed ticks::max_count.
// The greatest common divisor of two positive values. Values that fit in 32 bits use 32-bit
// arithmetic, which is faster on the 32-bit targets.
constexpr int64_t positive_gcd(int64_t a, int64_t b) noexcept {
    constexpr int64_t max32 = std::numeric_limits<uint32_t>::max();
    if (a <= max32 && b <= max32) {
        return std::gcd(static_cast<uint32_t>(a), static_cast<uint32_t>(b));
    }
    return std::gcd(a, b);
}

constexpr tick_conversion
duration_to_ticks(int64_t count, int64_t num, int64_t den, int64_t hz) noexcept {
    if (hz <= 0) {
        return {0, tick_error::not_positive_resolution};
    }
    if (count < 0) {
        return {0, tick_error::negative};
    }
    // ticks = count × num × hz / den. With g = gcd(hz, den), den / g shares no factor with num or
    // hz / g, so the result is whole exactly when den / g divides count.
    const int64_t g = positive_gcd(hz, den);
    const int64_t hz_r = hz / g;
    const int64_t den_r = den / g;
    int64_t q = count;
    if (den_r != 1) {
        if (count % den_r != 0) {
            return {0, tick_error::inexact};
        }
        q = count / den_r;
    }
    if (q == 0) {
        return {0, tick_error::none};
    }
    constexpr int64_t max = ticks::max_count;
    if (num > max || hz_r > max || num * hz_r > max || q > max / (num * hz_r)) {
        return {0, tick_error::too_long};
    }
    return {static_cast<uint32_t>(q * num * hz_r), tick_error::none};
}

// Not constexpr: calling one of these while compiling to_ticks() makes the compiler report it.
void to_ticks_resolution_must_be_positive();
void to_ticks_duration_must_not_be_negative();
void to_ticks_duration_exceeds_15_bits_of_ticks();
void to_ticks_duration_is_not_a_whole_number_of_ticks();

} // namespace detail
/** @endcond */

/**
 * @brief Converts a constant duration to ticks of a resolution, when the code is compiled.
 *
 * The compiler rejects a duration that is negative, that is not a whole number of ticks, or that
 * is longer than @ref ticks::max_count ticks. To convert a duration when the code runs, use
 * @ref tx_channel::to_ticks.
 *
 * @code
 * using namespace std::chrono_literals;
 * using namespace quanta::frequency_literals;
 *
 * constexpr auto resolution = 10_MHz;
 * constexpr auto high = idfxx::rmt::to_ticks(400ns, resolution); // 4 ticks
 * @endcode
 *
 * @tparam Rep The integer representation type of the duration.
 * @tparam Period The period type of the duration.
 * @param d The duration. Must be a constant expression.
 * @param resolution The tick rate of the channel. Must be a constant expression.
 * @return The number of ticks.
 */
template<typename Rep, typename Period>
consteval ticks
to_ticks(std::chrono::duration<Rep, Period> d, quanta::frequency::hertz resolution) {
    static_assert(std::is_integral_v<Rep>, "to_ticks() needs a duration with an integer count");
    const auto r = detail::duration_to_ticks(
        static_cast<int64_t>(d.count()), Period::num, Period::den, resolution.count()
    );
    switch (r.error) {
    case detail::tick_error::not_positive_resolution:
        detail::to_ticks_resolution_must_be_positive();
        break;
    case detail::tick_error::negative:
        detail::to_ticks_duration_must_not_be_negative();
        break;
    case detail::tick_error::too_long:
        detail::to_ticks_duration_exceeds_15_bits_of_ticks();
        break;
    case detail::tick_error::inexact:
        detail::to_ticks_duration_is_not_a_whole_number_of_ticks();
        break;
    case detail::tick_error::none:
        break;
    }
    return ticks{ticks::_unchecked{}, static_cast<uint16_t>(r.count)};
}

// ======================================================================
// Clock sources
// ======================================================================

/**
 * @headerfile <idfxx/rmt>
 * @brief The clock that a channel divides to make its ticks.
 *
 * Every channel must use the same clock source. The sources depend on the target.
 */
enum class clk_source : int {
    default_source = 0, ///< The target's default source (APB, PLL_F80M or XTAL).
#if defined(__DOXYGEN__) || CONFIG_IDF_TARGET_ESP32 || CONFIG_IDF_TARGET_ESP32S2 ||                \
    CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3
    apb, ///< APB clock (80 MHz). ESP32, ESP32-S2, ESP32-S3 and ESP32-C3 only.
#endif
#if defined(__DOXYGEN__) || CONFIG_IDF_TARGET_ESP32 || CONFIG_IDF_TARGET_ESP32S2
    ref_tick, ///< REF_TICK clock (1 MHz). ESP32 and ESP32-S2 only.
#endif
#if defined(__DOXYGEN__) || !(CONFIG_IDF_TARGET_ESP32 || CONFIG_IDF_TARGET_ESP32S2)
    xtal,    ///< Crystal clock. Not on the ESP32 and ESP32-S2.
    rc_fast, ///< Internal fast RC oscillator, which is not exact. Not on the ESP32 and ESP32-S2.
#endif
#if defined(__DOXYGEN__) || CONFIG_IDF_TARGET_ESP32C5 || CONFIG_IDF_TARGET_ESP32C6 ||              \
    CONFIG_IDF_TARGET_ESP32P4
    pll_f80m, ///< 80 MHz PLL clock. ESP32-C5, ESP32-C6 and ESP32-P4 only.
#endif
};

// ======================================================================
// Symbol writer
// ======================================================================

/**
 * @headerfile <idfxx/rmt>
 * @brief Writes symbols into the free space of a channel's memory.
 *
 * A @ref simple_encoder passes a writer to its function. The writer is a random-access range of
 * the free slots. It is not contiguous: the channel's memory accepts only 32-bit stores, so every
 * write to a slot stores the whole symbol with one 32-bit store. As a result, `std::copy`,
 * `std::ranges::copy`, `std::fill` and `std::transform` write to it correctly, and `memcpy` must
 * not be used.
 *
 * @ref push writes the next symbol and moves the start of the range past it. @ref size is the
 * number of free slots that remain.
 *
 * @code
 * size_t encode(idfxx::byte_view, size_t, idfxx::rmt::symbol_writer& out, bool& done) {
 *     if (out.size() < header.size()) {
 *         return 0; // wait for more free space
 *     }
 *     std::ranges::copy(header, out.begin());
 *     done = true;
 *     return header.size();
 * }
 * @endcode
 */
class symbol_writer {
public:
    class iterator;

    /**
     * @headerfile <idfxx/rmt>
     * @brief A reference to one slot.
     *
     * Assigning a symbol stores it with one 32-bit store. Reading the slot loads it with one
     * 32-bit load.
     */
    class reference {
    public:
        /** @brief Copies the reference. It refers to the same slot. */
        constexpr reference(const reference&) noexcept = default;

        /**
         * @brief Stores a symbol in the slot.
         * @param s The symbol.
         * @return This reference.
         */
        const reference& operator=(symbol s) const noexcept {
            *_word = std::bit_cast<uint32_t>(s);
            return *this;
        }

        /**
         * @brief Stores the symbol of another slot in this slot.
         * @param other The slot to copy from.
         * @return This reference.
         */
        const reference& operator=(const reference& other) const noexcept {
            return *this = static_cast<symbol>(other);
        }

        /**
         * @brief Loads the symbol from the slot.
         * @return The symbol in the slot.
         */
        operator symbol() const noexcept { return std::bit_cast<symbol>(uint32_t{*_word}); }

    private:
        /// @cond INTERNAL
        explicit reference(volatile uint32_t* word) noexcept
            : _word(word) {}
        friend class iterator;
        friend class symbol_writer;
        /// @endcond

        volatile uint32_t* _word;
    };

    /**
     * @headerfile <idfxx/rmt>
     * @brief A random-access iterator over the slots.
     */
    class iterator {
    public:
        /** @brief The iterator concept: random access, not contiguous. */
        using iterator_concept = std::random_access_iterator_tag;
        /** @brief The iterator category. */
        using iterator_category = std::random_access_iterator_tag;
        /** @brief The type of the symbols. */
        using value_type = symbol;
        /** @brief The type of the distance between two iterators. */
        using difference_type = std::ptrdiff_t;
        /** @brief The proxy reference type. */
        using reference = symbol_writer::reference;

        /** @brief Creates an iterator that refers to no slot. */
        constexpr iterator() noexcept = default;

        /**
         * @brief Returns a reference to the slot.
         * @return The reference.
         */
        [[nodiscard]] reference operator*() const noexcept { return reference{_word}; }

        /**
         * @brief Returns a reference to the slot @p n slots after this one.
         * @param n The offset.
         * @return The reference.
         */
        [[nodiscard]] reference operator[](difference_type n) const noexcept {
            return reference{_word + n};
        }

        /**
         * @brief Moves to the next slot.
         * @return This iterator.
         */
        iterator& operator++() noexcept {
            ++_word;
            return *this;
        }

        /**
         * @brief Moves to the next slot and returns the old iterator.
         * @return The iterator before the move.
         */
        iterator operator++(int) noexcept {
            auto old = *this;
            ++_word;
            return old;
        }

        /**
         * @brief Moves to the previous slot.
         * @return This iterator.
         */
        iterator& operator--() noexcept {
            --_word;
            return *this;
        }

        /**
         * @brief Moves to the previous slot and returns the old iterator.
         * @return The iterator before the move.
         */
        iterator operator--(int) noexcept {
            auto old = *this;
            --_word;
            return old;
        }

        /**
         * @brief Moves @p n slots forward.
         * @param n The number of slots.
         * @return This iterator.
         */
        iterator& operator+=(difference_type n) noexcept {
            _word += n;
            return *this;
        }

        /**
         * @brief Moves @p n slots back.
         * @param n The number of slots.
         * @return This iterator.
         */
        iterator& operator-=(difference_type n) noexcept {
            _word -= n;
            return *this;
        }

        /**
         * @brief Returns an iterator @p n slots after @p it.
         * @param it The iterator.
         * @param n The number of slots.
         * @return The new iterator.
         */
        [[nodiscard]] friend iterator operator+(iterator it, difference_type n) noexcept {
            return it += n;
        }

        /**
         * @brief Returns an iterator @p n slots after @p it.
         * @param it The iterator.
         * @param n The number of slots.
         * @return The new iterator.
         */
        [[nodiscard]] friend iterator operator+(difference_type n, iterator it) noexcept {
            return it += n;
        }

        /**
         * @brief Returns an iterator @p n slots before @p it.
         * @param it The iterator.
         * @param n The number of slots.
         * @return The new iterator.
         */
        [[nodiscard]] friend iterator operator-(iterator it, difference_type n) noexcept {
            return it -= n;
        }

        /**
         * @brief Returns the number of slots from @p b to @p a.
         * @param a The later iterator.
         * @param b The earlier iterator.
         * @return The number of slots.
         */
        [[nodiscard]] friend difference_type operator-(iterator a, iterator b) noexcept {
            return a._word - b._word;
        }

        /**
         * @brief Compares two iterators for equality.
         * @param a The first iterator.
         * @param b The second iterator.
         * @return True if both refer to the same slot.
         */
        [[nodiscard]] friend bool operator==(iterator a, iterator b) noexcept {
            return a._word == b._word;
        }

        /**
         * @brief Orders two iterators.
         * @param a The first iterator.
         * @param b The second iterator.
         * @return The order of the two slots.
         */
        [[nodiscard]] friend std::strong_ordering operator<=>(iterator a, iterator b) noexcept {
            return a._word <=> b._word;
        }

    private:
        /// @cond INTERNAL
        explicit iterator(volatile uint32_t* word) noexcept
            : _word(word) {}
        friend class symbol_writer;
        /// @endcond

        volatile uint32_t* _word = nullptr;
    };

    /**
     * @brief Creates a writer over a buffer of symbols.
     *
     * A @ref simple_encoder creates the writer that it passes to its function. Create one directly
     * to test an encoder function on an ordinary buffer.
     *
     * @param buffer The free slots. Must outlive the writer.
     */
    explicit symbol_writer(std::span<symbol> buffer) noexcept
        : _next(reinterpret_cast<volatile uint32_t*>(buffer.data()))
        , _end(_next + buffer.size()) {}

    symbol_writer(const symbol_writer&) = delete;
    symbol_writer& operator=(const symbol_writer&) = delete;

    /**
     * @brief Returns the number of free slots.
     * @return The number of free slots.
     */
    [[nodiscard]] size_t size() const noexcept { return static_cast<size_t>(_end - _next); }

    /**
     * @brief Returns true when no slot is free.
     * @return True when no slot is free.
     */
    [[nodiscard]] bool empty() const noexcept { return _next == _end; }

    /**
     * @brief Returns an iterator to the first free slot.
     * @return The iterator.
     */
    [[nodiscard]] iterator begin() const noexcept { return iterator{_next}; }

    /**
     * @brief Returns an iterator past the last free slot.
     * @return The iterator.
     */
    [[nodiscard]] iterator end() const noexcept { return iterator{_end}; }

    /**
     * @brief Returns a reference to the free slot at an index.
     * @param i The index. Must be less than @ref size.
     * @return The reference.
     */
    [[nodiscard]] reference operator[](size_t i) const noexcept { return reference{_next + i}; }

    /**
     * @brief Writes a symbol to the first free slot and moves the start of the range past it.
     *
     * @param s The symbol.
     * @return True if the symbol was written. False if no slot is free.
     */
    bool push(symbol s) noexcept {
        if (_next == _end) {
            return false;
        }
        *_next++ = std::bit_cast<uint32_t>(s);
        return true;
    }

private:
    volatile uint32_t* _next;
    volatile uint32_t* _end;
};

// ======================================================================
// Encoders
// ======================================================================

class tx_channel;

/**
 * @headerfile <idfxx/rmt>
 * @brief The base class of all encoders.
 *
 * An encoder turns the data of a transmission into symbols. A TX channel calls the encoder
 * when a transmission starts, and again each time the channel's memory has free space, until the
 * encoder reports that it is complete.
 *
 * The built-in encoders are @ref bytes_encoder, @ref copy_encoder and @ref simple_encoder. A
 * custom encoder derives from this class and overrides the private functions `do_encode()` and
 * `do_reset()`. It encodes its data with other encoders, which are usually its members, through
 * the protected @ref encode and @ref reset functions.
 *
 * Rules for every encoder:
 * - The channel calls the encoder from an interrupt handler. The encoder must not block, and must
 *   not throw.
 * - With `CONFIG_RMT_TX_ISR_CACHE_SAFE`, the encoder runs while the flash cache is disabled. The
 *   code of a custom encoder and of a @ref simple_encoder is in flash: a custom encoder calls its
 *   functions through a virtual function table, and a simple encoder calls its function through
 *   code that the compiler generates for it. As a result, only @ref bytes_encoder and
 *   @ref copy_encoder can be used with that option.
 * - An encoder encodes one transmission at a time. A channel finishes one transmission before
 *   it starts the next, so the transmissions that one channel queues can share an encoder. The
 *   channels of a @ref sync_group need one encoder each.
 *
 * @code
 * // Sends a fixed header symbol, then the data as bytes.
 * class framed_encoder : public idfxx::rmt::encoder {
 * public:
 *     explicit framed_encoder(const idfxx::rmt::bytes_encoder::config& bits)
 *         : _bytes(bits) {}
 *
 * private:
 *     encode_result do_encode(idfxx::byte_view data) noexcept override {
 *         encode_result total;
 *         if (!_header_sent) {
 *             auto r = encode(_copy, std::span{&header, 1});
 *             total.symbols += r.symbols;
 *             _header_sent = r.complete;
 *             if (r.memory_full || !r.complete) {
 *                 total.memory_full = r.memory_full;
 *                 return total;
 *             }
 *         }
 *         auto r = encode(_bytes, data);
 *         total.symbols += r.symbols;
 *         total.memory_full = r.memory_full;
 *         total.complete = r.complete;
 *         return total;
 *     }
 *
 *     void do_reset() noexcept override {
 *         reset(_copy);
 *         reset(_bytes);
 *         _header_sent = false;
 *     }
 *
 *     static constexpr idfxx::rmt::symbol header{
 *         idfxx::rmt::level::high, idfxx::rmt::ticks{90}, idfxx::rmt::level::low,
 *         idfxx::rmt::ticks{45}};
 *     idfxx::rmt::copy_encoder _copy;
 *     idfxx::rmt::bytes_encoder _bytes;
 *     bool _header_sent = false;
 * };
 * @endcode
 *
 * This type is non-copyable. A moved-from object must not be used: any operation other than
 * destruction or assignment is undefined behavior.
 */
class encoder {
public:
    /**
     * @headerfile <idfxx/rmt>
     * @brief The result of one call to an encoder.
     */
    struct encode_result {
        /// The number of symbols that the call wrote.
        size_t symbols = 0;
        /// True when the encoder has written all the symbols of the data.
        bool complete = false;
        /// True when the channel's memory is full. The channel calls the encoder again when
        /// space is free. An encoder that receives this from an inner encoder must return at once
        /// with this flag set.
        bool memory_full = false;

        /**
         * @brief Compares two results for equality.
         * @return True if the two results are equal.
         */
        [[nodiscard]] constexpr bool operator==(const encode_result&) const noexcept = default;
    };

    /** @brief Destroys the encoder. It must not be in use by a transmission. */
    virtual ~encoder();

    encoder(const encoder&) = delete;
    encoder& operator=(const encoder&) = delete;

protected:
    /**
     * @brief Creates the base of a custom encoder.
     *
     * Throws `std::bad_alloc`, or aborts without exceptions, when memory runs out.
     */
    encoder();

    /**
     * @brief Moves an encoder.
     * @param other The encoder to move from.
     */
    encoder(encoder&& other) noexcept;

    /**
     * @brief Moves an encoder.
     * @param other The encoder to move from.
     * @return This encoder.
     */
    encoder& operator=(encoder&& other) noexcept;

    /**
     * @brief Encodes data with another encoder, as one step of this encoder's `do_encode()`.
     *
     * Call it only from `do_encode()`. The inner encoder writes into the same channel memory as
     * this encoder.
     *
     * @param inner The encoder that encodes the data.
     * @param data The data for the inner encoder.
     * @return The result of the inner encoder.
     */
    [[nodiscard]] encode_result encode(encoder& inner, byte_view data) noexcept;

    /**
     * @brief Writes symbols with a @ref copy_encoder, as one step of this encoder's `do_encode()`.
     *
     * Call it only from `do_encode()`.
     *
     * @param inner The encoder that copies the symbols. Usually a @ref copy_encoder.
     * @param symbols The symbols.
     * @return The result of the inner encoder.
     */
    [[nodiscard]] encode_result encode(encoder& inner, std::span<const symbol> symbols) noexcept {
        return encode(inner, byte_view{std::as_bytes(symbols)});
    }

    /**
     * @brief Resets another encoder, as one step of this encoder's `do_reset()`.
     * @param inner The encoder to reset.
     */
    void reset(encoder& inner) noexcept;

private:
    /**
     * @brief Encodes the data of a transmission into the channel's memory.
     *
     * The channel calls it when a transmission starts, and again each time the channel's memory
     * has free space, until it reports that it is complete. Each call receives the whole data of
     * the transmission. The encoder keeps its own position in the data.
     *
     * @param data The data that the app passed to the transmission.
     * @return The number of symbols written, and whether the encoder is complete or the memory is
     *         full.
     */
    virtual encode_result do_encode(byte_view data) noexcept = 0;

    /**
     * @brief Returns the encoder to its initial state, before a new transmission.
     */
    virtual void do_reset() noexcept = 0;

    /// @cond INTERNAL
    struct state;
    struct _adopt {};
    encoder(_adopt, ::rmt_encoder_t* handle) noexcept;
    [[nodiscard]] ::rmt_encoder_t* _handle() const noexcept;
    friend class bytes_encoder;
    friend class copy_encoder;
    friend class simple_encoder;
    friend class tx_channel;
    /// @endcond

    std::unique_ptr<state> _state;
};

/**
 * @headerfile <idfxx/rmt>
 * @brief Encodes each bit of the data as one of two symbols.
 *
 * Typical uses are addressable LEDs and other protocols that send each bit as a pulse of one of
 * two lengths.
 *
 * @code
 * using namespace std::chrono_literals;
 * using namespace quanta::frequency_literals;
 * using idfxx::rmt::level;
 * using idfxx::rmt::symbol;
 * using idfxx::rmt::to_ticks;
 *
 * constexpr auto resolution = 10_MHz;
 * constexpr auto short_pulse = to_ticks(300ns, resolution);
 * constexpr auto long_pulse = to_ticks(900ns, resolution);
 * idfxx::rmt::bytes_encoder ws2812({
 *     .bit0 = symbol{level::high, short_pulse, level::low, long_pulse},
 *     .bit1 = symbol{level::high, long_pulse, level::low, short_pulse},
 * });
 * @endcode
 *
 * This type is non-copyable and move-only. A moved-from object must not be used: any operation
 * other than destruction or assignment is undefined behavior.
 */
class bytes_encoder final : public encoder {
public:
    /**
     * @headerfile <idfxx/rmt>
     * @brief Configuration for a bytes encoder.
     */
    struct config {
        idfxx::required<symbol> bit0; ///< The symbol for a 0 bit.
        idfxx::required<symbol> bit1; ///< The symbol for a 1 bit.
        bool msb_first = true;        ///< Encode the most significant bit of each byte first.

        /**
         * @brief Compares two configurations for equality.
         * @return True if the two configurations are equal.
         */
        [[nodiscard]] bool operator==(const config&) const noexcept = default;
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a bytes encoder.
     *
     * @param cfg The symbols for the two bit values, and the bit order.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit bytes_encoder(const config& cfg);
#endif

    /**
     * @brief Creates a bytes encoder.
     *
     * @param cfg The symbols for the two bit values, and the bit order.
     * @return The encoder, or an error.
     */
    [[nodiscard]] static result<bytes_encoder> make(const config& cfg);

    /** @brief Destroys the encoder. It must not be in use by a transmission. */
    ~bytes_encoder() override;

    /**
     * @brief Moves an encoder.
     * @param other The encoder to move from.
     */
    bytes_encoder(bytes_encoder&& other) noexcept;

    /**
     * @brief Moves an encoder.
     * @param other The encoder to move from.
     * @return This encoder.
     */
    bytes_encoder& operator=(bytes_encoder&& other) noexcept;

private:
    /// @cond INTERNAL
    explicit bytes_encoder(::rmt_encoder_t* handle) noexcept;
    encode_result do_encode(byte_view data) noexcept override;
    void do_reset() noexcept override;
    /// @endcond
};

/**
 * @headerfile <idfxx/rmt>
 * @brief Copies symbols from the data into the channel's memory.
 *
 * The data of a transmission is an array of @ref symbol. @ref tx_channel::transmit with a span of
 * symbols uses a copy encoder that the channel owns. Create a copy encoder to write fixed symbols
 * from a custom encoder.
 *
 * This type is non-copyable and move-only. A moved-from object must not be used: any operation
 * other than destruction or assignment is undefined behavior.
 */
class copy_encoder final : public encoder {
public:
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a copy encoder.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] copy_encoder();
#endif

    /**
     * @brief Creates a copy encoder.
     * @return The encoder, or an error.
     */
    [[nodiscard]] static result<copy_encoder> make();

    /** @brief Destroys the encoder. It must not be in use by a transmission. */
    ~copy_encoder() override;

    /**
     * @brief Moves an encoder.
     * @param other The encoder to move from.
     */
    copy_encoder(copy_encoder&& other) noexcept;

    /**
     * @brief Moves an encoder.
     * @param other The encoder to move from.
     * @return This encoder.
     */
    copy_encoder& operator=(copy_encoder&& other) noexcept;

private:
    /// @cond INTERNAL
    explicit copy_encoder(::rmt_encoder_t* handle) noexcept;
    encode_result do_encode(byte_view data) noexcept override;
    void do_reset() noexcept override;
    /// @endcond
};

/**
 * @headerfile <idfxx/rmt>
 * @brief Encodes data with a function that writes symbols.
 *
 * The encoder calls the function when a transmission starts, and again each time the channel's
 * memory has free space. The function has this form:
 *
 * @code
 * size_t f(idfxx::byte_view data, size_t symbols_written, idfxx::rmt::symbol_writer& out,
 *          bool& done);
 * @endcode
 *
 * - `data` is the whole data of the transmission.
 * - `symbols_written` is the number of symbols that earlier calls wrote for this transmission.
 * - `out` holds the free space. The function writes symbols into it, from its start.
 * - The function returns the number of symbols that it wrote. It returns 0 when `out` is too
 *   small for its next step. The encoder then calls it again with more space. With at least
 *   @ref config::min_chunk_size free slots, the function must write at least one symbol.
 * - The function sets `done` to true when it has written the last symbol.
 *
 * The function runs in an interrupt handler: see the rules of @ref encoder.
 *
 * @code
 * // Sends each byte as one symbol: a high pulse of (byte + 1) ticks, then a low pulse of 10 ticks.
 * idfxx::rmt::simple_encoder enc([](idfxx::byte_view data, size_t written,
 *                                   idfxx::rmt::symbol_writer& out, bool& done) -> size_t {
 *     size_t n = 0;
 *     for (size_t i = written; i < data.size() && !out.empty(); ++i, ++n) {
 *         auto high = idfxx::rmt::ticks::make(std::to_integer<uint32_t>(data[i]) + 1).value();
 *         out.push({idfxx::rmt::level::high, high, idfxx::rmt::level::low, idfxx::rmt::ticks{10}});
 *     }
 *     done = written + n == data.size();
 *     return n;
 * });
 * @endcode
 *
 * This type is non-copyable and move-only. A moved-from object must not be used: any operation
 * other than destruction or assignment is undefined behavior.
 */
class simple_encoder final : public encoder {
public:
    /**
     * @headerfile <idfxx/rmt>
     * @brief Configuration for a simple encoder.
     */
    struct config {
        /// The number of free slots that the function needs to write at least one symbol. Without
        /// a value, the driver's default applies.
        std::optional<size_t> min_chunk_size = std::nullopt;

        /**
         * @brief Compares two configurations for equality.
         * @return True if the two configurations are equal.
         */
        [[nodiscard]] bool operator==(const config&) const noexcept = default;
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a simple encoder with the driver's default minimum chunk size.
     *
     * @tparam F The type of the function.
     * @param fn The function that writes the symbols. The encoder keeps a copy.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    template<typename F>
        requires std::is_invocable_r_v<size_t, F&, byte_view, size_t, symbol_writer&, bool&>
    [[nodiscard]] explicit simple_encoder(F fn)
        : simple_encoder(unwrap(make(std::move(fn)))) {}

    /**
     * @brief Creates a simple encoder.
     *
     * @tparam F The type of the function.
     * @param fn The function that writes the symbols. The encoder keeps a copy.
     * @param cfg The encoder's configuration.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, with idfxx::errc::invalid_arg when
     *         `cfg.min_chunk_size` is 0.
     */
    template<typename F>
        requires std::is_invocable_r_v<size_t, F&, byte_view, size_t, symbol_writer&, bool&>
    [[nodiscard]] simple_encoder(F fn, const config& cfg)
        : simple_encoder(unwrap(make(std::move(fn), cfg))) {}
#endif

    /**
     * @brief Creates a simple encoder with the driver's default minimum chunk size.
     *
     * @tparam F The type of the function.
     * @param fn The function that writes the symbols. The encoder keeps a copy.
     * @return The encoder, or an error.
     */
    template<typename F>
        requires std::is_invocable_r_v<size_t, F&, byte_view, size_t, symbol_writer&, bool&>
    [[nodiscard]] static result<simple_encoder> make(F fn) {
        return make(std::move(fn), config{});
    }

    /**
     * @brief Creates a simple encoder.
     *
     * @tparam F The type of the function.
     * @param fn The function that writes the symbols. The encoder keeps a copy.
     * @param cfg The encoder's configuration.
     * @return The encoder, or an error.
     * @retval idfxx::errc::invalid_arg `cfg.min_chunk_size` is 0.
     */
    template<typename F>
        requires std::is_invocable_r_v<size_t, F&, byte_view, size_t, symbol_writer&, bool&>
    [[nodiscard]] static result<simple_encoder> make(F fn, const config& cfg) {
        using target_type = _target_for<std::decay_t<F>>;
        auto target = std::unique_ptr<_target, _target_deleter>(new target_type(std::move(fn)));
        return _make(std::move(target), cfg);
    }

    /** @brief Destroys the encoder. It must not be in use by a transmission. */
    ~simple_encoder() override;

    /**
     * @brief Moves an encoder.
     * @param other The encoder to move from.
     */
    simple_encoder(simple_encoder&& other) noexcept;

    /**
     * @brief Moves an encoder.
     * @param other The encoder to move from.
     * @return This encoder.
     */
    simple_encoder& operator=(simple_encoder&& other) noexcept;

private:
    /// @cond INTERNAL
    // The function, behind a pointer that stays the same when the encoder moves.
    struct _target {
        size_t (*invoke)(_target*, byte_view, size_t, symbol_writer&, bool&) noexcept;
        void (*destroy)(_target*) noexcept;
    };

    template<typename F>
    struct _target_for : _target {
        explicit _target_for(F f)
            : _target{&_invoke, &_destroy}
            , fn(std::move(f)) {}

        static size_t _invoke(
            _target* t,
            byte_view data,
            size_t written,
            symbol_writer& out,
            bool& done
        ) noexcept {
            return static_cast<size_t>(static_cast<_target_for*>(t)->fn(data, written, out, done));
        }

        static void _destroy(_target* t) noexcept { delete static_cast<_target_for*>(t); }

        F fn;
    };

    struct _target_deleter {
        void operator()(_target* t) const noexcept { t->destroy(t); }
    };

    simple_encoder(
        ::rmt_encoder_t* handle,
        std::unique_ptr<_target, _target_deleter> target
    ) noexcept;
    [[nodiscard]] static result<simple_encoder>
    _make(std::unique_ptr<_target, _target_deleter> target, const config& cfg);
    struct _access; // the driver's callback, in the component's sources
    encode_result do_encode(byte_view data) noexcept override;
    void do_reset() noexcept override;
    /// @endcond

    std::unique_ptr<_target, _target_deleter> _target_ptr;
};

// ======================================================================
// TX channel
// ======================================================================

/**
 * @headerfile <idfxx/rmt>
 * @brief Settings for one transmission.
 */
struct transmit_options {
    /// The level of the pin after the transmission.
    level end_level = level::low;
#if SOC_RMT_SUPPORT_TX_LOOP_COUNT
    /// The number of times that the channel sends the symbols. Must be at least 1. With more
    /// than 1, all symbols must fit in the channel's memory (@ref
    /// tx_channel::config::mem_block_symbols), with one slot to spare.
    /// @note Only available on targets with a TX loop count (`SOC_RMT_SUPPORT_TX_LOOP_COUNT`).
    uint32_t loop_count = 1;
#endif

    /**
     * @brief Compares two sets of options for equality.
     * @return True if the two sets of options are equal.
     */
    [[nodiscard]] bool operator==(const transmit_options&) const noexcept = default;
};

/**
 * @headerfile <idfxx/rmt>
 * @brief The type of @ref loop_forever.
 */
struct loop_forever_t {
    /// @cond INTERNAL
    struct _key {
        explicit constexpr _key() = default;
    };
    explicit constexpr loop_forever_t(_key) noexcept {}
    /// @endcond
};

/**
 * @headerfile <idfxx/rmt>
 * @brief Tag that starts a transmission that repeats until it is stopped:
 *        `tx.start_transmit(symbols, idfxx::rmt::loop_forever)`.
 */
inline constexpr loop_forever_t loop_forever{loop_forever_t::_key{}};

/**
 * @headerfile <idfxx/rmt>
 * @brief A channel that sends symbols on a pin.
 *
 * The channel is enabled when it is created. A transmission passes data and an encoder, which turns
 * the data into symbols:
 *
 * - @ref transmit returns when the transmission is complete.
 * - @ref start_transmit queues the transmission and returns a @ref transfer. The transmissions of
 *   a channel run one after another, in the order in which they were started. The channel holds
 *   up to @ref config::queue_depth transmissions, including the one in progress. When it holds
 *   that many, @ref start_transmit waits for space.
 *
 * The data and the encoder of a transmission must outlive its @ref transfer. With
 * `CONFIG_RMT_TX_ISR_CACHE_SAFE`, the data must be in internal RAM. Otherwise, a transmission fails
 * with idfxx::errc::invalid_arg.
 *
 * @ref disable stops the transmission in progress. Its transfer ends with
 * `std::errc::operation_canceled`. The transfer has ended. It may not have been sent in full.
 * The transmissions in the queue stay there, and start when @ref enable enables the channel
 * again.
 *
 * The methods of the channel and of its transfers must be called from one task at a time. Only
 * @ref transfer::done and the wait functions of a transfer may be called from another task.
 *
 * With `CONFIG_RMT_TX_ISR_CACHE_SAFE`, the interrupt handler uses no memory on the stack of a task
 * that waits for a transmission or that calls @ref transmit. The task's stack can be in PSRAM.
 *
 * @code
 * using namespace quanta::frequency_literals;
 *
 * idfxx::rmt::tx_channel tx({.pin = idfxx::gpio_18, .resolution = 1_MHz});
 *
 * using idfxx::rmt::level;
 * using idfxx::rmt::ticks;
 *
 * // 100 us high and 100 us low, then 300 us high and 100 us low.
 * std::array<idfxx::rmt::symbol, 2> pulses{{
 *     {level::high, ticks{100}, level::low, ticks{100}},
 *     {level::high, ticks{300}, level::low, ticks{100}},
 * }};
 * tx.transmit(pulses);
 * @endcode
 *
 * This type is non-copyable and move-only. A moved-from object must not be used: any operation
 * other than destruction or assignment is undefined behavior.
 */
class tx_channel {
    struct state;
    struct record;
    struct cell;

public:
    /**
     * @headerfile <idfxx/rmt>
     * @brief Configuration for a TX channel.
     */
    struct config {
        /// The pin that the channel drives. It must be able to output.
        idfxx::required<idfxx::gpio> pin;
        /// The tick rate. Pick a rate that divides the clock source's frequency exactly, for
        /// example 1 MHz or 10 MHz from an 80 MHz source. Otherwise, the driver rounds the divider
        /// and the ticks are longer or shorter than requested.
        idfxx::required<quanta::frequency::hertz> resolution;
        /// The clock that the channel divides to make its ticks.
        enum clk_source clk_source = clk_source::default_source;
        /// The size of the channel's memory, in symbols. It must be even, and at least the size of
        /// one memory block (`SOC_RMT_MEM_WORDS_PER_CHANNEL`). Without DMA, a value larger than
        /// one block also uses the blocks of other channels. With DMA, it is the size of the DMA
        /// buffer.
        size_t mem_block_symbols = SOC_RMT_MEM_WORDS_PER_CHANNEL;
        /// The number of transmissions that the channel holds, including the one in progress.
        /// Must be at least 1.
        size_t queue_depth = 4;
        /// Invert the signal at the pin.
        bool invert = false;
#if SOC_RMT_SUPPORT_DMA
        /// Move the symbols to the channel's memory with DMA. Only one channel can use DMA.
        /// @note Only available on targets with RMT DMA (`SOC_RMT_SUPPORT_DMA`).
        bool dma = false;
#endif
#if SOC_RMT_SUPPORT_SLEEP_RETENTION
        /// Let the RMT's power domain turn off in light sleep. The driver saves the channel's
        /// registers before sleep, and uses more RAM to do so.
        /// @note Only available on targets with RMT sleep retention
        ///       (`SOC_RMT_SUPPORT_SLEEP_RETENTION`).
        bool allow_power_down = false;
#endif
        /// The interrupt priority level: `intr_level::level_1`, `level_2` or `level_3`. Without a
        /// value, the driver chooses the level. The channels share one interrupt.
        /// Give the channels that exist at the same time the same level. Otherwise, creating a
        /// channel can fail with idfxx::errc::not_found, or with idfxx::errc::invalid_arg on
        /// ESP-IDF 6.0 and earlier.
        std::optional<idfxx::intr_level> intr_level = std::nullopt;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 2)
        /// The level of the pin before the first transmission.
        /// @note Only available with ESP-IDF 5.5.2 or later. Earlier versions start low.
        level initial_level = level::low;
#endif

        /**
         * @brief Compares two configurations for equality.
         * @return True if the two configurations are equal.
         */
        [[nodiscard]] bool operator==(const config&) const noexcept = default;
    };

    /**
     * @headerfile <idfxx/rmt>
     * @brief A carrier that the channel adds to its signal.
     *
     * The carrier is a square wave. The channel outputs it during the pulses of one level, and
     * outputs the other level without it. Infrared remote controls use a carrier of 36 kHz to 40
     * kHz.
     */
    struct carrier {
        /// The frequency of the carrier. Must be positive.
        idfxx::required<quanta::frequency::hertz> frequency;
        /// The fraction of each carrier period that is high. Must be greater than 0 and less
        /// than 1.
        float duty_cycle = 0.5f;
        /// The level of the pulses that carry the carrier.
        level modulated_level = level::high;
        /// Output the carrier also when no transmission runs.
        bool always_on = false;

        /**
         * @brief Compares two carriers for equality.
         * @return True if the two carriers are equal.
         */
        [[nodiscard]] bool operator==(const carrier&) const noexcept = default;
    };

    /**
     * @headerfile <idfxx/rmt>
     * @brief A transmission that @ref start_transmit started.
     *
     * The data and the encoder of the transmission must outlive the transfer. The channel must
     * also outlive it.
     *
     * A transmission ends in one of two ways:
     * - It is complete. A wait for it succeeds.
     * - It is canceled: @ref tx_channel::disable or @ref stop stopped it, or its transfer was
     *   destroyed before it started. A wait for it fails with `std::errc::operation_canceled`.
     *   The transfer has ended. It may not have been sent in full.
     *
     * Destroying the transfer of a transmission that has not ended does this:
     * - On an enabled channel, it waits for the transmission to complete. For a transmission
     *   started with @ref loop_forever, it stops the transmission.
     * - On a disabled channel, it cancels the transmission and returns at once. The transmission
     *   sends nothing when the channel is enabled again.
     *
     * This type is non-copyable and move-only. A moved-from object must not be used: any
     * operation other than destruction or assignment is undefined behavior.
     */
    class transfer {
    public:
        /** @brief Ends the transmission, as the class description says. */
        ~transfer();

        transfer(const transfer&) = delete;
        transfer& operator=(const transfer&) = delete;

        /**
         * @brief Moves a transfer.
         * @param other The transfer to move from.
         */
        transfer(transfer&& other) noexcept;

        /**
         * @brief Moves a transfer.
         *
         * Before it takes over @p other, it ends its own transmission as the destructor does.
         *
         * @param other The transfer to move from.
         * @return This transfer.
         */
        transfer& operator=(transfer&& other) noexcept;

        /**
         * @brief Returns true when the transmission has ended.
         * @return True when the transmission is complete or canceled.
         */
        [[nodiscard]] bool done() const noexcept;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
        /**
         * @brief Waits until the transmission has ended.
         *
         * On a disabled channel, a transmission in the queue does not end until the channel is
         * enabled again and the transmission completes. For a transmission started with
         * @ref loop_forever, this waits until @ref stop or @ref tx_channel::disable stops it.
         *
         * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
         * @throws std::system_error with `std::errc::operation_canceled` if the transmission was
         *         canceled. The transfer has ended. It may not have been sent in full.
         */
        void wait() { unwrap(try_wait()); }

        /**
         * @brief Waits until the transmission has ended, or the timeout expires.
         *
         * @tparam Rep The representation type of the duration.
         * @tparam Period The period type of the duration.
         * @param timeout The longest time to wait. A zero or negative timeout does not wait. A
         *                timeout of `portMAX_DELAY - 1` ticks or longer has no limit.
         * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
         * @throws std::system_error with idfxx::errc::timeout if the transmission did not end in
         *         time (it continues), or with `std::errc::operation_canceled` if it was canceled.
         *         The transfer has ended. It may not have been sent in full.
         */
        template<typename Rep, typename Period>
        void wait_for(const std::chrono::duration<Rep, Period>& timeout) {
            unwrap(try_wait_for(timeout));
        }

        /**
         * @brief Stops a transmission that @ref loop_forever started.
         *
         * On an enabled channel, it waits until the transmissions that were started before it are
         * complete, then stops it. The transmission ends as canceled.
         *
         * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
         * @throws std::system_error with idfxx::errc::invalid_state if the transmission was not
         *         started with @ref loop_forever, or on driver failure.
         */
        void stop() { unwrap(try_stop()); }
#endif

        /**
         * @brief Waits until the transmission has ended.
         *
         * On a disabled channel, a transmission in the queue does not end until the channel is
         * enabled again and the transmission completes. For a transmission started with
         * @ref loop_forever, this waits until @ref try_stop or @ref tx_channel::try_disable stops
         * it.
         *
         * @return Success when the transmission is complete, or an error.
         * @retval std::errc::operation_canceled The transmission was canceled by
         *         @ref tx_channel::try_disable, @ref try_stop or the destructor of its transfer.
         *         The transfer has ended. It may not have been sent in full.
         */
        [[nodiscard]] result<void> try_wait();

        /**
         * @brief Waits until the transmission has ended, or the timeout expires.
         *
         * @tparam Rep The representation type of the duration.
         * @tparam Period The period type of the duration.
         * @param timeout The longest time to wait. A zero or negative timeout does not wait. A
         *                timeout of `portMAX_DELAY - 1` ticks or longer has no limit.
         * @return Success when the transmission is complete, or an error.
         * @retval idfxx::errc::timeout The transmission did not end in time. It continues.
         * @retval std::errc::operation_canceled The transmission was canceled by
         *         @ref tx_channel::try_disable, @ref try_stop or the destructor of its transfer.
         *         The transfer has ended. It may not have been sent in full.
         */
        template<typename Rep, typename Period>
        [[nodiscard]] result<void> try_wait_for(const std::chrono::duration<Rep, Period>& timeout) {
            return _try_wait_for(idfxx::chrono::detail::timeout_milliseconds(timeout));
        }

        /**
         * @brief Stops a transmission that @ref loop_forever started.
         *
         * On an enabled channel, it waits until the transmissions that were started before it are
         * complete, then stops it. On a disabled channel, it cancels the transmission. Either way,
         * the transmission ends as canceled. Stopping a transmission that has ended does nothing.
         *
         * @return Success, or an error.
         * @retval idfxx::errc::invalid_state The transmission was not started with
         *         @ref loop_forever.
         */
        result<void> try_stop();

    private:
        /// @cond INTERNAL
        friend class tx_channel;
        transfer(state* s, record* rec, std::unique_ptr<cell> c, bool forever) noexcept;
        [[nodiscard]] result<void> _try_wait_for(std::chrono::milliseconds timeout);
        void _finish() noexcept;
        /// @endcond

        state* _state = nullptr;
        record* _record = nullptr;
        std::unique_ptr<cell> _cell;
        bool _forever = false;
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a TX channel and enables it.
     *
     * @param cfg The channel's configuration.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, with idfxx::errc::invalid_arg for an invalid
     *         configuration and idfxx::errc::not_found when no TX channel is free.
     */
    [[nodiscard]] explicit tx_channel(config cfg);
#endif

    /**
     * @brief Creates a TX channel and enables it.
     *
     * @param cfg The channel's configuration.
     * @return The channel, or an error.
     * @retval idfxx::errc::invalid_arg The configuration is invalid. One of these is true:
     *         - The pin is not connected, or can't output.
     *         - The resolution is not positive, or the clock source can't make it.
     *         - `mem_block_symbols` is odd or too small.
     *         - `queue_depth` is 0.
     *         - `intr_level` is higher than `intr_level::level_3`.
     *         - On ESP-IDF 6.0 and earlier, `intr_level` differs from the level of the
     *           channels that exist.
     * @retval idfxx::errc::invalid_state Another channel uses a different clock source.
     * @retval idfxx::errc::not_found No TX channel is free, no DMA channel is free, or no
     *         interrupt is free at `intr_level`.
     */
    [[nodiscard]] static result<tx_channel> make(config cfg);

    /** @brief Stops the channel and releases it. Its transfers must have been destroyed. */
    ~tx_channel();

    tx_channel(const tx_channel&) = delete;
    tx_channel& operator=(const tx_channel&) = delete;

    /**
     * @brief Moves a channel.
     * @param other The channel to move from.
     */
    tx_channel(tx_channel&& other) noexcept;

    /**
     * @brief Moves a channel.
     * @param other The channel to move from.
     * @return This channel.
     */
    tx_channel& operator=(tx_channel&& other) noexcept;

    /**
     * @brief Returns the pin that the channel drives.
     * @return The pin.
     */
    [[nodiscard]] idfxx::gpio pin() const noexcept;

    /**
     * @brief Returns the tick rate that the configuration requested.
     *
     * The driver can't report the rate that it set. The two differ when the resolution does not
     * divide the clock source's frequency exactly.
     *
     * @return The requested resolution.
     */
    [[nodiscard]] quanta::frequency::hertz resolution() const noexcept;

    /**
     * @brief Returns true while the channel is enabled.
     * @return True while the channel is enabled.
     */
    [[nodiscard]] bool enabled() const noexcept;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Converts a duration to ticks of the channel's resolution.
     *
     * @tparam Rep The integer representation type of the duration.
     * @tparam Period The period type of the duration.
     * @param d The duration.
     * @return The number of ticks.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if the duration is negative, is not
     *         a whole number of ticks, or is longer than @ref ticks::max_count ticks.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] ticks to_ticks(const std::chrono::duration<Rep, Period>& d) const {
        return unwrap(try_to_ticks(d));
    }
#endif

    /**
     * @brief Converts a duration to ticks of the channel's resolution.
     *
     * @tparam Rep The integer representation type of the duration.
     * @tparam Period The period type of the duration.
     * @param d The duration.
     * @return The number of ticks, or an error.
     * @retval idfxx::errc::invalid_arg The duration is negative, is not a whole number of ticks,
     *         or is longer than @ref ticks::max_count ticks.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<ticks> try_to_ticks(const std::chrono::duration<Rep, Period>& d) const {
        static_assert(std::is_integral_v<Rep>, "try_to_ticks() needs an integer duration");
        const auto r = detail::duration_to_ticks(
            static_cast<int64_t>(d.count()), Period::num, Period::den, resolution().count()
        );
        if (r.error != detail::tick_error::none) {
            return error(errc::invalid_arg);
        }
        return ticks::make(r.count);
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Enables the channel. Does nothing if it is enabled.
     *
     * The transmissions in the queue start. A transmission whose transfer was destroyed while the
     * channel was disabled sends nothing. If that transmission was started with
     * @ref loop_forever, this waits until the transmissions before it are complete.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on driver failure.
     */
    void enable() { unwrap(try_enable()); }

    /**
     * @brief Disables the channel. Does nothing if it is disabled.
     *
     * Stops the transmission in progress. Its transfer ends with `std::errc::operation_canceled`.
     * The transfer has ended. It may not have been sent in full.
     * The transmissions in the queue stay there, and start when the channel is enabled again.
     * Until then, a wait for one of them without a timeout does not return. A disabled channel
     * releases its power management lock, so that the CPU frequency can drop and light sleep can
     * start.
     *
     * With ESP-IDF 5.5.0 and 5.5.1, the driver stops a transmission in progress by waiting for
     * its end in a critical section, on every target. This can take long, and with DMA it can
     * hang. ESP-IDF 5.5.2 fixes this.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on driver failure.
     */
    void disable() { unwrap(try_disable()); }
#endif

    /**
     * @brief Enables the channel. Does nothing if it is enabled.
     *
     * The transmissions in the queue start. A transmission whose transfer was destroyed while the
     * channel was disabled sends nothing. If that transmission was started with
     * @ref loop_forever, this waits until the transmissions before it are complete.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_enable();

    /**
     * @brief Disables the channel. Does nothing if it is disabled.
     *
     * Stops the transmission in progress. Its transfer ends with `std::errc::operation_canceled`.
     * The transfer has ended. It may not have been sent in full.
     * The transmissions in the queue stay there, and start when the channel is enabled again.
     * Until then, a wait for one of them without a timeout does not return. A disabled channel
     * releases its power management lock, so that the CPU frequency can drop and light sleep can
     * start.
     *
     * With ESP-IDF 5.5.0 and 5.5.1, the driver stops a transmission in progress by waiting for
     * its end in a critical section, on every target. This can take long, and with DMA it can
     * hang. ESP-IDF 5.5.2 fixes this.
     *
     * @return Success, or an error.
     */
    result<void> try_disable();

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Adds a carrier to the signal, or removes it.
     *
     * @param c The carrier, or `std::nullopt` to remove the carrier.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if the frequency is not positive or
     *         the duty cycle is not between 0 and 1.
     */
    void set_carrier(const std::optional<carrier>& c) { unwrap(try_set_carrier(c)); }
#endif

    /**
     * @brief Adds a carrier to the signal, or removes it.
     *
     * @param c The carrier, or `std::nullopt` to remove the carrier.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg The frequency is not positive, or the duty cycle is not
     *         between 0 and 1.
     */
    [[nodiscard]] result<void> try_set_carrier(const std::optional<carrier>& c);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Moves the channel's output to another pin. The channel must be disabled.
     *
     * Keeps the configured inversion.
     *
     * @param pin The new pin.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_state if the channel is enabled, or
     *         idfxx::errc::invalid_arg if the pin can't output.
     */
    void switch_gpio(idfxx::gpio pin) { unwrap(try_switch_gpio(pin)); }

    /**
     * @brief Moves the channel's output to another pin, and sets its inversion. The channel must be
     *        disabled.
     *
     * @param pin The new pin.
     * @param invert Invert the signal at the new pin.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_state if the channel is enabled, or
     *         idfxx::errc::invalid_arg if the pin can't output.
     */
    void switch_gpio(idfxx::gpio pin, bool invert) { unwrap(try_switch_gpio(pin, invert)); }
#endif

    /**
     * @brief Moves the channel's output to another pin. The channel must be disabled.
     *
     * Keeps the configured inversion.
     *
     * @param pin The new pin.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_state The channel is enabled.
     * @retval idfxx::errc::invalid_arg The pin can't output.
     */
    [[nodiscard]] result<void> try_switch_gpio(idfxx::gpio pin);

    /**
     * @brief Moves the channel's output to another pin, and sets its inversion. The channel must be
     *        disabled.
     *
     * @param pin The new pin.
     * @param invert Invert the signal at the new pin.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_state The channel is enabled.
     * @retval idfxx::errc::invalid_arg The pin can't output.
     */
    [[nodiscard]] result<void> try_switch_gpio(idfxx::gpio pin, bool invert);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sends data and waits until the transmission is complete.
     *
     * If another task disables the channel while the transmission waits in the queue, this does
     * not return until the channel is enabled again and the transmission completes.
     *
     * @param enc The encoder that turns the data into symbols.
     * @param data The data. Must not be empty.
     * @param options The transmission's settings.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_state if the channel is disabled or a
     *         transmission started with @ref loop_forever has not been stopped,
     *         idfxx::errc::invalid_arg if the data is empty or the loop count is 0, or
     *         `std::errc::operation_canceled` if another task canceled the transmission with
     *         @ref disable. The transfer has ended. It may not have been sent in full.
     */
    void transmit(encoder& enc, byte_view data, const transmit_options& options = {}) {
        unwrap(try_transmit(enc, data, options));
    }

    /**
     * @brief Sends symbols and waits until the transmission is complete.
     *
     * If another task disables the channel while the transmission waits in the queue, this does
     * not return until the channel is enabled again and the transmission completes.
     *
     * @param symbols The symbols. Must not be empty.
     * @param options The transmission's settings.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_state if the channel is disabled or a
     *         transmission started with @ref loop_forever has not been stopped,
     *         idfxx::errc::invalid_arg if there are no symbols or the loop count is 0, or
     *         `std::errc::operation_canceled` if another task canceled the transmission with
     *         @ref disable. The transfer has ended. It may not have been sent in full.
     */
    void transmit(std::span<const symbol> symbols, const transmit_options& options = {}) {
        unwrap(try_transmit(symbols, options));
    }

    /**
     * @brief Starts sending data, and returns while the transmission runs.
     *
     * @param enc The encoder that turns the data into symbols. Must outlive the transfer.
     * @param data The data. Must not be empty, and must outlive the transfer.
     * @param options The transmission's settings.
     * @return The transfer.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_state if the channel is disabled or a
     *         transmission started with @ref loop_forever has not been stopped, or
     *         idfxx::errc::invalid_arg if the data is empty or the loop count is 0.
     */
    [[nodiscard]] transfer
    start_transmit(encoder& enc, byte_view data, const transmit_options& options = {}) {
        return unwrap(try_start_transmit(enc, data, options));
    }

    /**
     * @brief Starts sending symbols, and returns while the transmission runs.
     *
     * @param symbols The symbols. Must not be empty, and must outlive the transfer.
     * @param options The transmission's settings.
     * @return The transfer.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_state if the channel is disabled or a
     *         transmission started with @ref loop_forever has not been stopped, or
     *         idfxx::errc::invalid_arg if there are no symbols or the loop count is 0.
     */
    [[nodiscard]] transfer
    start_transmit(std::span<const symbol> symbols, const transmit_options& options = {}) {
        return unwrap(try_start_transmit(symbols, options));
    }

    /**
     * @brief Starts sending data again and again, until the transfer stops it.
     *
     * All symbols must fit in the channel's memory (@ref config::mem_block_symbols), with one slot
     * to spare. No other transmission can start until this one stops.
     *
     * @param enc The encoder that turns the data into symbols. Must outlive the transfer.
     * @param data The data. Must not be empty, and must outlive the transfer.
     * @param tag @ref loop_forever.
     * @return The transfer. @ref transfer::stop or its destructor stops the transmission.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_state if the channel is disabled or
     *         another transmission started with @ref loop_forever has not been stopped, or
     *         idfxx::errc::invalid_arg if the data is empty.
     */
    [[nodiscard]] transfer start_transmit(encoder& enc, byte_view data, loop_forever_t tag) {
        return unwrap(try_start_transmit(enc, data, tag));
    }

    /**
     * @brief Starts sending symbols again and again, until the transfer stops it.
     *
     * All symbols must fit in the channel's memory (@ref config::mem_block_symbols), with one slot
     * to spare. No other transmission can start until this one stops.
     *
     * @param symbols The symbols. Must not be empty, and must outlive the transfer.
     * @param tag @ref loop_forever.
     * @return The transfer. @ref transfer::stop or its destructor stops the transmission.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_state if the channel is disabled or
     *         another transmission started with @ref loop_forever has not been stopped, or
     *         idfxx::errc::invalid_arg if there are no symbols.
     */
    [[nodiscard]] transfer start_transmit(std::span<const symbol> symbols, loop_forever_t tag) {
        return unwrap(try_start_transmit(symbols, tag));
    }
#endif

    /**
     * @brief Sends data and waits until the transmission is complete.
     *
     * If another task disables the channel while the transmission waits in the queue, this does
     * not return until the channel is enabled again and the transmission completes.
     *
     * @param enc The encoder that turns the data into symbols.
     * @param data The data. Must not be empty.
     * @param options The transmission's settings.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_state The channel is disabled, or a transmission started with
     *         @ref loop_forever has not been stopped.
     * @retval idfxx::errc::invalid_arg The data is empty, or the loop count is 0.
     * @retval std::errc::operation_canceled Another task canceled the transmission with
     *         @ref try_disable. The transfer has ended. It may not have been sent in full.
     */
    [[nodiscard]] result<void>
    try_transmit(encoder& enc, byte_view data, const transmit_options& options = {});

    /**
     * @brief Sends symbols and waits until the transmission is complete.
     *
     * If another task disables the channel while the transmission waits in the queue, this does
     * not return until the channel is enabled again and the transmission completes.
     *
     * @param symbols The symbols. Must not be empty.
     * @param options The transmission's settings.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_state The channel is disabled, or a transmission started with
     *         @ref loop_forever has not been stopped.
     * @retval idfxx::errc::invalid_arg There are no symbols, or the loop count is 0.
     * @retval std::errc::operation_canceled Another task canceled the transmission with
     *         @ref try_disable. The transfer has ended. It may not have been sent in full.
     */
    [[nodiscard]] result<void>
    try_transmit(std::span<const symbol> symbols, const transmit_options& options = {});

    /**
     * @brief Starts sending data, and returns while the transmission runs.
     *
     * @param enc The encoder that turns the data into symbols. Must outlive the transfer.
     * @param data The data. Must not be empty, and must outlive the transfer.
     * @param options The transmission's settings.
     * @return The transfer, or an error.
     * @retval idfxx::errc::invalid_state The channel is disabled, or a transmission started with
     *         @ref loop_forever has not been stopped.
     * @retval idfxx::errc::invalid_arg The data is empty, or the loop count is 0.
     */
    [[nodiscard]] result<transfer>
    try_start_transmit(encoder& enc, byte_view data, const transmit_options& options = {});

    /**
     * @brief Starts sending symbols, and returns while the transmission runs.
     *
     * @param symbols The symbols. Must not be empty, and must outlive the transfer.
     * @param options The transmission's settings.
     * @return The transfer, or an error.
     * @retval idfxx::errc::invalid_state The channel is disabled, or a transmission started with
     *         @ref loop_forever has not been stopped.
     * @retval idfxx::errc::invalid_arg There are no symbols, or the loop count is 0.
     */
    [[nodiscard]] result<transfer>
    try_start_transmit(std::span<const symbol> symbols, const transmit_options& options = {});

    /**
     * @brief Starts sending data again and again, until the transfer stops it.
     *
     * All symbols must fit in the channel's memory (@ref config::mem_block_symbols), with one slot
     * to spare. No other transmission can start until this one stops.
     *
     * @param enc The encoder that turns the data into symbols. Must outlive the transfer.
     * @param data The data. Must not be empty, and must outlive the transfer.
     * @param tag @ref loop_forever.
     * @return The transfer, or an error. @ref transfer::try_stop or its destructor stops the
     *         transmission.
     * @retval idfxx::errc::invalid_state The channel is disabled, or another transmission started
     *         with @ref loop_forever has not been stopped.
     * @retval idfxx::errc::invalid_arg The data is empty.
     */
    [[nodiscard]] result<transfer>
    try_start_transmit(encoder& enc, byte_view data, loop_forever_t tag);

    /**
     * @brief Starts sending symbols again and again, until the transfer stops it.
     *
     * All symbols must fit in the channel's memory (@ref config::mem_block_symbols), with one slot
     * to spare. No other transmission can start until this one stops.
     *
     * @param symbols The symbols. Must not be empty, and must outlive the transfer.
     * @param tag @ref loop_forever.
     * @return The transfer, or an error. @ref transfer::try_stop or its destructor stops the
     *         transmission.
     * @retval idfxx::errc::invalid_state The channel is disabled, or another transmission started
     *         with @ref loop_forever has not been stopped.
     * @retval idfxx::errc::invalid_arg There are no symbols.
     */
    [[nodiscard]] result<transfer>
    try_start_transmit(std::span<const symbol> symbols, loop_forever_t tag);

private:
    /// @cond INTERNAL
    // Deletes the state only after the driver's channel is deleted.
    struct _state_deleter {
        void operator()(state* s) const noexcept;
    };
    using _state_ptr = std::unique_ptr<state, _state_deleter>;
    explicit tx_channel(_state_ptr s) noexcept;
    [[nodiscard]] result<record*>
    _start(::rmt_encoder_t* enc, byte_view data, level end_level, int loop_count, cell* c);
    [[nodiscard]] result<transfer>
    _start_transfer(::rmt_encoder_t* enc, byte_view data, level end_level, int loop_count);
    [[nodiscard]] result<void>
    _transmit(::rmt_encoder_t* enc, byte_view data, level end_level, int loop_count);
#if IDFXX_RMT_SUPPORTS_SYNC_GROUP
    friend class sync_group;
#endif
    /// @endcond

    _state_ptr _state;
};

// ======================================================================
// RX channel
// ======================================================================

/**
 * @headerfile <idfxx/rmt>
 * @brief Settings for one reception.
 */
struct receive_options {
    /// The channel ignores a pulse that is shorter than this. The longest value depends on
    /// the clock source (about 3 µs with an 80 MHz source). 0 turns the filter off.
    std::chrono::nanoseconds min_pulse{0};
    /// The reception ends when the signal stays at one level for longer than this. The
    /// longest value is 32767 ticks of the resolution (65535 on the ESP32 and ESP32-S2).
    idfxx::required<std::chrono::nanoseconds> idle_threshold;

    /**
     * @brief Compares two sets of options for equality.
     * @return True if the two sets of options are equal.
     */
    [[nodiscard]] bool operator==(const receive_options&) const noexcept = default;
};

/**
 * @headerfile <idfxx/rmt>
 * @brief A channel that records the pulses on a pin as symbols.
 *
 * The channel is enabled when it is created. A reception fills a buffer that the app passes:
 *
 * - @ref receive waits until the reception ends, and returns the symbols.
 * - @ref start_receive starts the reception and returns a @ref transfer. Use it to start the
 *   reception before the signal starts, for example before the app sends a request to a sensor.
 *
 * A reception ends when the signal stays at one level for longer than
 * @ref receive_options::idle_threshold. A full buffer does not end it: the channel drops the
 * symbols that do not fit, and the reception still ends at the idle threshold. A target with RX
 * ping-pong (`SOC_RMT_SUPPORT_RX_PINGPONG`: every target except the ESP32 and ESP32-S2) moves the
 * symbols to the buffer while it receives, so the buffer can be larger than the channel's memory.
 * On the ESP32 and ESP32-S2, a reception holds at most the symbols that fit in the channel's
 * memory (@ref config::mem_block_symbols), whatever the size of the buffer.
 *
 * A channel runs one reception at a time. The symbols stay in ticks of the channel's resolution.
 * @ref to_duration converts them.
 *
 * The channel's methods must be called from one task at a time. A @ref transfer may be waited for
 * from another task.
 *
 * With `CONFIG_RMT_RX_ISR_CACHE_SAFE`, the interrupt handler uses no memory on the stack of a task
 * that waits for a reception or that calls @ref receive. The task's stack can be in PSRAM.
 *
 * @code
 * using namespace std::chrono_literals;
 * using namespace quanta::frequency_literals;
 *
 * idfxx::rmt::rx_channel rx({.pin = idfxx::gpio_5, .resolution = 1_MHz});
 *
 * std::array<idfxx::rmt::symbol, 64> buffer;
 * auto symbols = rx.receive(buffer, {.min_pulse = 1us, .idle_threshold = 10ms}, 1s);
 * for (const auto& s : symbols) {
 *     std::chrono::nanoseconds high = rx.to_duration(s.duration0());
 *     // ...
 * }
 * @endcode
 *
 * This type is non-copyable and move-only. A moved-from object must not be used: any operation
 * other than destruction or assignment is undefined behavior.
 */
class rx_channel {
    struct state;
    struct cell;

public:
    /**
     * @headerfile <idfxx/rmt>
     * @brief Configuration for an RX channel.
     */
    struct config {
        /// The pin that the channel reads.
        idfxx::required<idfxx::gpio> pin;
        /// The tick rate. Pick a rate that divides the clock source's frequency exactly, for
        /// example 1 MHz or 10 MHz from an 80 MHz source. Otherwise, the driver rounds the divider
        /// and the ticks are longer or shorter than requested.
        idfxx::required<quanta::frequency::hertz> resolution;
        /// The clock that the channel divides to make its ticks.
        enum clk_source clk_source = clk_source::default_source;
        /// The size of the channel's memory, in symbols. It must be even, and at least the size of
        /// one memory block (`SOC_RMT_MEM_WORDS_PER_CHANNEL`). Without DMA, a value larger than
        /// one block also uses the blocks of other channels. With DMA, it is the size of the DMA
        /// buffer.
        size_t mem_block_symbols = SOC_RMT_MEM_WORDS_PER_CHANNEL;
        /// Invert the signal from the pin.
        bool invert = false;
#if SOC_RMT_SUPPORT_DMA
        /// Move the symbols from the channel's memory with DMA. Only one channel can use DMA. The
        /// buffers of the receptions must be in internal RAM that DMA can access.
        /// @note Only available on targets with RMT DMA (`SOC_RMT_SUPPORT_DMA`).
        bool dma = false;
#endif
#if SOC_RMT_SUPPORT_SLEEP_RETENTION
        /// Let the RMT's power domain turn off in light sleep. The driver saves the channel's
        /// registers before sleep, and uses more RAM to do so.
        /// @note Only available on targets with RMT sleep retention
        ///       (`SOC_RMT_SUPPORT_SLEEP_RETENTION`).
        bool allow_power_down = false;
#endif
        /// The interrupt priority level: `intr_level::level_1`, `level_2` or `level_3`. Without a
        /// value, the driver chooses the level. The channels without DMA share one interrupt.
        /// Give the channels that exist at the same time the same level. Otherwise, creating a
        /// channel can fail with idfxx::errc::not_found, or with idfxx::errc::invalid_arg on
        /// ESP-IDF 6.0 and earlier.
        /// @note This has no effect on a channel that uses DMA. The DMA driver chooses the level of
        ///       the DMA interrupt.
        std::optional<idfxx::intr_level> intr_level = std::nullopt;

        /**
         * @brief Compares two configurations for equality.
         * @return True if the two configurations are equal.
         */
        [[nodiscard]] bool operator==(const config&) const noexcept = default;
    };

#if IDFXX_RMT_SUPPORTS_RX_CARRIER
    /**
     * @headerfile <idfxx/rmt>
     * @brief A carrier that the channel removes from the received signal.
     *
     * The channel reads the pulses that carry the carrier as one steady level.
     *
     * @note Only available when `IDFXX_RMT_SUPPORTS_RX_CARRIER` is 1 (every target except the
     *       ESP32).
     */
    struct carrier {
        /// The frequency of the carrier. Must be positive.
        idfxx::required<quanta::frequency::hertz> frequency;
        /// The fraction of each carrier period that is high. Must be greater than 0 and less
        /// than 1.
        float duty_cycle = 0.5f;
        /// The level of the pulses that carry the carrier.
        level modulated_level = level::high;

        /**
         * @brief Compares two carriers for equality.
         * @return True if the two carriers are equal.
         */
        [[nodiscard]] bool operator==(const carrier&) const noexcept = default;
    };
#endif

    /**
     * @headerfile <idfxx/rmt>
     * @brief A reception that @ref start_receive started.
     *
     * The buffer of the reception and the channel must outlive the transfer. Destroying the
     * transfer stops a reception that has not ended.
     *
     * This type is non-copyable and move-only. A moved-from object must not be used: any
     * operation other than destruction or assignment is undefined behavior.
     */
    class transfer {
    public:
        /** @brief Stops the reception if it has not ended. */
        ~transfer();

        transfer(const transfer&) = delete;
        transfer& operator=(const transfer&) = delete;

        /**
         * @brief Moves a transfer.
         * @param other The transfer to move from.
         */
        transfer(transfer&& other) noexcept;

        /**
         * @brief Moves a transfer.
         *
         * Before it takes over @p other, it stops its own reception as the destructor does.
         *
         * @param other The transfer to move from.
         * @return This transfer.
         */
        transfer& operator=(transfer&& other) noexcept;

        /**
         * @brief Returns true when the reception has ended.
         *
         * A reception ends when the signal is idle, or when @ref stop or @ref rx_channel::disable
         * stops it.
         *
         * @return True when the reception has ended.
         */
        [[nodiscard]] bool done() const noexcept;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
        /**
         * @brief Waits until the reception has ended.
         *
         * @return The received symbols: a part of the buffer. With DMA, the part can start after
         *         the start of the buffer.
         * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
         * @throws std::system_error with `std::errc::operation_canceled` if @ref stop or
         *         @ref rx_channel::disable canceled the reception. The transfer has ended. It
         *         may not have been received in full.
         */
        [[nodiscard]] std::span<symbol> wait() { return unwrap(try_wait()); }

        /**
         * @brief Waits until the reception has ended, or the timeout expires.
         *
         * @tparam Rep The representation type of the duration.
         * @tparam Period The period type of the duration.
         * @param timeout The longest time to wait. A zero or negative timeout does not wait. A
         *                timeout of `portMAX_DELAY - 1` ticks or longer has no limit.
         * @return The received symbols: a part of the buffer. With DMA, the part can start after
         *         the start of the buffer.
         * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
         * @throws std::system_error with idfxx::errc::timeout if the reception did not end in
         *         time (it continues), or with `std::errc::operation_canceled` if @ref stop or
         *         @ref rx_channel::disable canceled it. The transfer has ended. It may not have
         *         been received in full.
         */
        template<typename Rep, typename Period>
        [[nodiscard]] std::span<symbol>
        wait_for(const std::chrono::duration<Rep, Period>& timeout) {
            return unwrap(try_wait_for(timeout));
        }

        /**
         * @brief Stops the reception. Does nothing if it has ended.
         *
         * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
         * @throws std::system_error on driver failure.
         */
        void stop() { unwrap(try_stop()); }
#endif

        /**
         * @brief Waits until the reception has ended.
         *
         * @return The received symbols, or an error. The symbols are a part of the buffer. With
         *         DMA, the part can start after the start of the buffer.
         * @retval std::errc::operation_canceled @ref try_stop or @ref rx_channel::try_disable
         *         canceled the reception. The transfer has ended. It may not have been received
         *         in full.
         */
        [[nodiscard]] result<std::span<symbol>> try_wait();

        /**
         * @brief Waits until the reception has ended, or the timeout expires.
         *
         * @tparam Rep The representation type of the duration.
         * @tparam Period The period type of the duration.
         * @param timeout The longest time to wait. A zero or negative timeout does not wait. A
         *                timeout of `portMAX_DELAY - 1` ticks or longer has no limit.
         * @return The received symbols, or an error. The symbols are a part of the buffer. With
         *         DMA, the part can start after the start of the buffer.
         * @retval idfxx::errc::timeout The reception did not end in time. It continues.
         * @retval std::errc::operation_canceled @ref try_stop or @ref rx_channel::try_disable
         *         canceled the reception. The transfer has ended. It may not have been received
         *         in full.
         */
        template<typename Rep, typename Period>
        [[nodiscard]] result<std::span<symbol>>
        try_wait_for(const std::chrono::duration<Rep, Period>& timeout) {
            return _try_wait_for(idfxx::chrono::detail::timeout_milliseconds(timeout));
        }

        /**
         * @brief Stops the reception. Does nothing if it has ended.
         * @return Success, or an error.
         */
        result<void> try_stop();

    private:
        /// @cond INTERNAL
        friend class rx_channel;
        transfer(state* s, std::unique_ptr<cell> c) noexcept;
        [[nodiscard]] result<std::span<symbol>> _try_wait_for(std::chrono::milliseconds timeout);
        void _finish() noexcept;
        /// @endcond

        state* _state = nullptr;
        std::unique_ptr<cell> _cell;
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates an RX channel and enables it.
     *
     * @param cfg The channel's configuration.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, with idfxx::errc::invalid_arg for an invalid
     *         configuration and idfxx::errc::not_found when no RX channel is free.
     */
    [[nodiscard]] explicit rx_channel(config cfg);
#endif

    /**
     * @brief Creates an RX channel and enables it.
     *
     * @param cfg The channel's configuration.
     * @return The channel, or an error.
     * @retval idfxx::errc::invalid_arg The configuration is invalid. One of these is true:
     *         - The pin is not connected.
     *         - The resolution is not positive, or the clock source can't make it.
     *         - `mem_block_symbols` is odd or too small.
     *         - `intr_level` is higher than `intr_level::level_3`.
     *         - On ESP-IDF 6.0 and earlier, `intr_level` differs from the level of the
     *           channels that exist.
     * @retval idfxx::errc::invalid_state Another channel uses a different clock source.
     * @retval idfxx::errc::not_found No RX channel is free, no DMA channel is free, or no
     *         interrupt is free at `intr_level`.
     */
    [[nodiscard]] static result<rx_channel> make(config cfg);

    /** @brief Stops the channel and releases it. Its transfers must have been destroyed. */
    ~rx_channel();

    rx_channel(const rx_channel&) = delete;
    rx_channel& operator=(const rx_channel&) = delete;

    /**
     * @brief Moves a channel.
     * @param other The channel to move from.
     */
    rx_channel(rx_channel&& other) noexcept;

    /**
     * @brief Moves a channel.
     * @param other The channel to move from.
     * @return This channel.
     */
    rx_channel& operator=(rx_channel&& other) noexcept;

    /**
     * @brief Returns the pin that the channel reads.
     * @return The pin.
     */
    [[nodiscard]] idfxx::gpio pin() const noexcept;

    /**
     * @brief Returns the tick rate that the configuration requested.
     *
     * The driver can't report the rate that it set. The two differ when the resolution does not
     * divide the clock source's frequency exactly.
     *
     * @return The requested resolution.
     */
    [[nodiscard]] quanta::frequency::hertz resolution() const noexcept;

    /**
     * @brief Returns true while the channel is enabled.
     * @return True while the channel is enabled.
     */
    [[nodiscard]] bool enabled() const noexcept;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Converts a duration in ticks of the channel's resolution to a `std::chrono` duration.
     *
     * @tparam Duration The `std::chrono::duration` type of the result.
     * @param t The duration in ticks.
     * @return The duration.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if the duration is not a whole
     *         number of units of `Duration`, or does not fit in it.
     */
    template<typename Duration = std::chrono::nanoseconds>
    [[nodiscard]] Duration to_duration(ticks t) const {
        return unwrap(try_to_duration<Duration>(t));
    }
#endif

    /**
     * @brief Converts a duration in ticks of the channel's resolution to a `std::chrono` duration.
     *
     * @tparam Duration The `std::chrono::duration` type of the result.
     * @param t The duration in ticks.
     * @return The duration, or an error.
     * @retval idfxx::errc::invalid_arg The duration is not a whole number of units of `Duration`,
     *         or does not fit in it.
     */
    template<typename Duration = std::chrono::nanoseconds>
    [[nodiscard]] result<Duration> try_to_duration(ticks t) const {
        using period = typename Duration::period;
        using rep = typename Duration::rep;
        static_assert(std::is_integral_v<rep>, "try_to_duration() needs an integer duration");
        // units = ticks × den / (hz × num). Reduce by the common factors first, so that the
        // product does not overflow.
        const int64_t hz = resolution().count();
        if (hz <= 0) {
            return error(errc::invalid_arg);
        }
        const int64_t g1 = detail::positive_gcd(static_cast<int64_t>(period::den), hz);
        const int64_t den = period::den / g1;
        const int64_t divisor = (hz / g1) * period::num;
        const int64_t count = t.count();
        if (divisor <= 0 || den > std::numeric_limits<int64_t>::max() / ticks::max_count) {
            return error(errc::invalid_arg);
        }
        const int64_t scaled = count * den;
        int64_t units = scaled;
        if (divisor != 1) {
            if (scaled % divisor != 0) {
                return error(errc::invalid_arg);
            }
            units = scaled / divisor;
        }
        if (std::cmp_greater(units, std::numeric_limits<rep>::max())) {
            return error(errc::invalid_arg);
        }
        return Duration{static_cast<rep>(units)};
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Enables the channel. Does nothing if it is enabled.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on driver failure.
     */
    void enable() { unwrap(try_enable()); }

    /**
     * @brief Disables the channel. Does nothing if it is disabled.
     *
     * Stops the reception in progress. Its transfer ends with `std::errc::operation_canceled`.
     * The transfer has ended. It may not have been received in full.
     * A disabled channel releases its power management lock, so that the CPU frequency can drop
     * and light sleep can start.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on driver failure.
     */
    void disable() { unwrap(try_disable()); }
#endif

    /**
     * @brief Enables the channel. Does nothing if it is enabled.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_enable();

    /**
     * @brief Disables the channel. Does nothing if it is disabled.
     *
     * Stops the reception in progress. Its transfer ends with `std::errc::operation_canceled`.
     * The transfer has ended. It may not have been received in full.
     * A disabled channel releases its power management lock, so that the CPU frequency can drop
     * and light sleep can start.
     *
     * @return Success, or an error.
     */
    result<void> try_disable();

#if IDFXX_RMT_SUPPORTS_RX_CARRIER
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Removes a carrier from the received signal, or stops removing it.
     *
     * @param c The carrier, or `std::nullopt` to stop removing a carrier.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig, and when
     *       `IDFXX_RMT_SUPPORTS_RX_CARRIER` is 1 (every target except the ESP32).
     * @throws std::system_error with idfxx::errc::invalid_arg if the frequency is not positive or
     *         the duty cycle is not between 0 and 1.
     */
    void set_carrier(const std::optional<carrier>& c) { unwrap(try_set_carrier(c)); }
#endif

    /**
     * @brief Removes a carrier from the received signal, or stops removing it.
     *
     * @param c The carrier, or `std::nullopt` to stop removing a carrier.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg The frequency is not positive, or the duty cycle is not
     *         between 0 and 1.
     * @note Only available when `IDFXX_RMT_SUPPORTS_RX_CARRIER` is 1 (every target except the
     *       ESP32).
     */
    [[nodiscard]] result<void> try_set_carrier(const std::optional<carrier>& c);
#endif

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Receives symbols, and waits until the reception ends or the timeout expires.
     *
     * @tparam Rep The representation type of the duration.
     * @tparam Period The period type of the duration.
     * @param buffer The buffer for the symbols. Must not be empty.
     * @param options The reception's settings.
     * @param timeout The longest time to wait. When it expires, the reception stops. A zero or
     *                negative timeout does not wait. A timeout of `portMAX_DELAY - 1` ticks or
     *                longer has no limit.
     * @return The received symbols: a part of the buffer. With DMA, the part can start after the
     *         start of the buffer.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::timeout if the reception did not end in time,
     *         idfxx::errc::invalid_state if the channel is disabled or another reception runs,
     *         idfxx::errc::invalid_arg if the buffer is empty or the options are out of range, or
     *         `std::errc::operation_canceled` if another task canceled the reception with
     *         @ref disable. The transfer has ended. It may not have been received in full.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] std::span<symbol> receive(
        std::span<symbol> buffer,
        const receive_options& options,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return unwrap(try_receive(buffer, options, timeout));
    }

    /**
     * @brief Starts a reception, and returns while it runs.
     *
     * @param buffer The buffer for the symbols. Must not be empty, and must outlive the transfer.
     * @param options The reception's settings.
     * @return The transfer.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_state if the channel is disabled or
     *         another reception runs, or idfxx::errc::invalid_arg if the buffer is empty or the
     *         options are out of range.
     */
    [[nodiscard]] transfer start_receive(std::span<symbol> buffer, const receive_options& options) {
        return unwrap(try_start_receive(buffer, options));
    }
#endif

    /**
     * @brief Receives symbols, and waits until the reception ends or the timeout expires.
     *
     * @tparam Rep The representation type of the duration.
     * @tparam Period The period type of the duration.
     * @param buffer The buffer for the symbols. Must not be empty.
     * @param options The reception's settings.
     * @param timeout The longest time to wait. When it expires, the reception stops. A zero or
     *                negative timeout does not wait. A timeout of `portMAX_DELAY - 1` ticks or
     *                longer has no limit.
     * @return The received symbols, or an error. The symbols are a part of the buffer. With DMA,
     *         the part can start after the start of the buffer.
     * @retval idfxx::errc::timeout The reception did not end in time.
     * @retval idfxx::errc::invalid_state The channel is disabled, or another reception runs.
     * @retval idfxx::errc::invalid_arg The buffer is empty, or the options are out of range.
     * @retval std::errc::operation_canceled Another task canceled the reception with
     *         @ref try_disable. The transfer has ended. It may not have been received in full.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<std::span<symbol>> try_receive(
        std::span<symbol> buffer,
        const receive_options& options,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return _try_receive(buffer, options, idfxx::chrono::detail::timeout_milliseconds(timeout));
    }

    /**
     * @brief Starts a reception, and returns while it runs.
     *
     * @param buffer The buffer for the symbols. Must not be empty, and must outlive the transfer.
     * @param options The reception's settings.
     * @return The transfer, or an error.
     * @retval idfxx::errc::invalid_state The channel is disabled, or another reception runs.
     * @retval idfxx::errc::invalid_arg The buffer is empty, or the options are out of range.
     */
    [[nodiscard]] result<transfer>
    try_start_receive(std::span<symbol> buffer, const receive_options& options);

private:
    /// @cond INTERNAL
    // Deletes the state only after the driver's channel is deleted.
    struct _state_deleter {
        void operator()(state* s) const noexcept;
    };
    using _state_ptr = std::unique_ptr<state, _state_deleter>;
    explicit rx_channel(_state_ptr s) noexcept;
    [[nodiscard]] result<void>
    _start(std::span<symbol> buffer, const receive_options& options, cell* c);
    [[nodiscard]] result<std::span<symbol>> _try_receive(
        std::span<symbol> buffer,
        const receive_options& options,
        std::chrono::milliseconds timeout
    );
    /// @endcond

    _state_ptr _state;
};

// ======================================================================
// Sync group
// ======================================================================

#if IDFXX_RMT_SUPPORTS_SYNC_GROUP
/**
 * @headerfile <idfxx/rmt>
 * @brief Starts the transmissions of several TX channels at the same time.
 *
 * While the group exists, a channel in the group does not start a transmission until every channel
 * in the group has started one. The channels then start together. They usually end at different
 * times. @ref reset prepares the group to start the next transmissions together.
 *
 * Each channel needs its own encoder. The channels must outlive the group, and must stay
 * enabled while it exists.
 *
 * @code
 * idfxx::rmt::sync_group group({tx_a, tx_b});
 * auto a = tx_a.start_transmit(enc_a, data_a);
 * auto b = tx_b.start_transmit(enc_b, data_b); // both start now
 * a.wait();
 * b.wait();
 * group.reset();
 * @endcode
 *
 * This type is non-copyable and move-only. A moved-from object must not be used: any operation
 * other than destruction or assignment is undefined behavior.
 *
 * @note Only available when `IDFXX_RMT_SUPPORTS_SYNC_GROUP` is 1 (every target except the ESP32).
 */
class sync_group {
public:
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a sync group.
     *
     * @param channels The channels. They must be enabled.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_state if a channel is disabled,
     *         idfxx::errc::invalid_arg if there are no channels, or idfxx::errc::not_found if
     *         another group uses the hardware.
     */
    [[nodiscard]] explicit sync_group(
        std::initializer_list<std::reference_wrapper<tx_channel>> channels
    );

    /**
     * @brief Creates a sync group.
     *
     * @param channels The channels. They must be enabled.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_state if a channel is disabled,
     *         idfxx::errc::invalid_arg if there are no channels, or idfxx::errc::not_found if
     *         another group uses the hardware.
     */
    [[nodiscard]] explicit sync_group(std::span<const std::reference_wrapper<tx_channel>> channels);
#endif

    /**
     * @brief Creates a sync group.
     *
     * @param channels The channels. They must be enabled.
     * @return The group, or an error.
     * @retval idfxx::errc::invalid_state A channel is disabled.
     * @retval idfxx::errc::invalid_arg There are no channels.
     * @retval idfxx::errc::not_found Another group uses the hardware.
     */
    [[nodiscard]] static result<sync_group>
    make(std::initializer_list<std::reference_wrapper<tx_channel>> channels);

    /**
     * @brief Creates a sync group.
     *
     * @param channels The channels. They must be enabled.
     * @return The group, or an error.
     * @retval idfxx::errc::invalid_state A channel is disabled.
     * @retval idfxx::errc::invalid_arg There are no channels.
     * @retval idfxx::errc::not_found Another group uses the hardware.
     */
    [[nodiscard]] static result<sync_group>
    make(std::span<const std::reference_wrapper<tx_channel>> channels);

    /** @brief Releases the group. The channels then start their transmissions on their own. */
    ~sync_group();

    sync_group(const sync_group&) = delete;
    sync_group& operator=(const sync_group&) = delete;

    /**
     * @brief Moves a group.
     * @param other The group to move from.
     */
    sync_group(sync_group&& other) noexcept;

    /**
     * @brief Moves a group.
     * @param other The group to move from.
     * @return This group.
     */
    sync_group& operator=(sync_group&& other) noexcept;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Prepares the group to start the next transmissions of its channels together.
     *
     * Call it after the transmissions of every channel in the group are complete.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on driver failure.
     */
    void reset() { unwrap(try_reset()); }
#endif

    /**
     * @brief Prepares the group to start the next transmissions of its channels together.
     *
     * Call it after the transmissions of every channel in the group are complete.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_reset();

private:
    /// @cond INTERNAL
    struct state;
    explicit sync_group(std::unique_ptr<state> s) noexcept;
    // Defined in tx_channel.cpp, where the channel's state is complete.
    [[nodiscard]] static ::rmt_channel_t* _handle_of(const tx_channel& channel) noexcept;
    /// @endcond

    std::unique_ptr<state> _state;
};
#endif // IDFXX_RMT_SUPPORTS_SYNC_GROUP

} // namespace idfxx::rmt

/** @} */ // end of idfxx_rmt

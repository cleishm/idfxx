// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/i2c/master>
 * @file master.hpp
 * @brief I2C master bus and device classes.
 *
 * @defgroup idfxx_i2c I2C Component
 * @brief Type-safe I2C master bus driver for ESP32.
 *
 * Provides I2C bus lifecycle management with thread-safe device access
 * and register operations.
 *
 * Depends on @ref idfxx_core for error handling and @ref idfxx_gpio for pin configuration.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/byte_view>
#include <idfxx/chrono>
#include <idfxx/error>
#include <idfxx/gpio>
#include <idfxx/intr_alloc>
#include <idfxx/required>
#include <idfxx/sched>

#include <array>
#include <bit>
#include <cassert>
#include <chrono>
#include <concepts>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <quanta/frequency>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

typedef struct i2c_master_bus_t* i2c_master_bus_handle_t;
typedef struct i2c_master_dev_t* i2c_master_dev_handle_t;

/**
 * @headerfile <idfxx/i2c/master>
 * @brief I2C master driver classes.
 */
namespace idfxx::i2c {

/** @brief Default timeout for I2C operations. */
static constexpr auto DEFAULT_TIMEOUT = std::chrono::milliseconds(50);

/**
 * @headerfile <idfxx/i2c/master>
 * @brief I2C port identifiers.
 */
enum class port : int {
    i2c0 = 0, ///< I2C port 0
#if SOC_HP_I2C_NUM >= 2
    i2c1 = 1, ///< I2C port 1
#endif
#if SOC_LP_I2C_NUM >= 1
    lp_i2c0 = 2, ///< LP_I2C port 0
#endif
};

// Clock source enums use sequential values rather than matching the ESP-IDF
// constants directly, since the underlying SOC_MOD_CLK_* values differ per
// target. Conversion to ESP-IDF types is done in the implementation.

/**
 * @headerfile <idfxx/i2c/master>
 * @brief I2C master bus clock source.
 */
enum class clk_source : int {
    default_source = 0, ///< Default clock source for the target.
#if SOC_I2C_SUPPORT_APB
    apb, ///< APB clock source.
#endif
#if SOC_I2C_SUPPORT_REF_TICK
    ref_tick, ///< REF_TICK clock source.
#endif
#if SOC_I2C_SUPPORT_XTAL
    xtal, ///< XTAL clock source.
#endif
#if SOC_I2C_SUPPORT_RTC
    rc_fast, ///< RC_FAST clock source.
#endif
};

#if SOC_LP_I2C_SUPPORTED
/**
 * @headerfile <idfxx/i2c/master>
 * @brief LP I2C bus clock source.
 */
enum class lp_clk_source : int {
    default_source = 0, ///< Default LP clock source for the target.
    lp_fast,            ///< LP_FAST (RTC_FAST) clock source.
    xtal_d2,            ///< XTAL_D2 clock source.
};
#endif

/**
 * @headerfile <idfxx/i2c/master>
 * @brief I2C operation command type for custom transaction sequences.
 */
enum class operation_command : int {
    start = 0, ///< Send START or repeated-START condition.
    write = 1, ///< Write data to the bus.
    read = 2,  ///< Read data from the bus.
    stop = 3,  ///< Send STOP condition.
};

/**
 * @headerfile <idfxx/i2c/master>
 * @brief ACK value sent after a read operation.
 */
enum class ack_value : uint8_t {
    ack = 0,  ///< Acknowledge, to request more data.
    nack = 1, ///< Not-acknowledge, to signal the end of the read.
};

/**
 * @headerfile <idfxx/i2c/master>
 * @brief Describes a single operation in a custom I2C transaction sequence.
 *
 * Use with master_device::execute_operations() to perform arbitrary
 * START / WRITE / READ / STOP sequences.
 *
 * For write operations, set command to operation_command::write and
 * populate write_data. For read operations, set command to
 * operation_command::read, populate read_data, and set ack_type.
 * ack_type must be ack_value::nack if the next operation is a STOP.
 */
struct operation {
    operation_command command;           ///< The operation to perform.
    bool ack_check = true;               ///< (write) Whether to check for ACK.
    byte_view write_data = {};           ///< (write) Data to send.
    byte_span read_data = {};            ///< (read) Buffer to receive into.
    ack_value ack_type = ack_value::ack; ///< (read) ACK value to send after reading.
};

/**
 * @headerfile <idfxx/i2c/master>
 * @brief I2C master bus controller with thread-safe device access.
 *
 * Represents an I2C bus operating in master mode. Every transfer finishes
 * before the call that starts it returns. Satisfies the TimedLockable named
 * requirement for use with std::lock_guard, std::unique_lock and
 * std::scoped_lock.
 *
 * @par Timeouts
 * Transfers and probes take the same lock. The timeout of a transfer or a
 * probe covers both the wait for the bus and the transfer:
 * - A call that times out while it waits for the bus fails with
 *   idfxx::errc::timeout. It does not start a transfer.
 * - A call that acquires the bus with no time left also fails with
 *   idfxx::errc::timeout. It does not start a transfer.
 * - A transfer that does not finish in the time that remains fails. The
 *   driver limits each step of the transfer to the time that remained when
 *   the transfer started. As a result, a long transfer that progresses slowly
 *   can end after the timeout.
 * - A zero or negative timeout does not wait for the bus. As a result, a
 *   call with such a timeout always fails with idfxx::errc::timeout.
 * - A timeout of `portMAX_DELAY - 1` ticks or longer, such as
 *   `std::chrono::milliseconds::max()`, has no limit. A negative timeout,
 *   such as the `-1` that ESP-IDF uses for no limit, does not wait.
 *
 * This type is non-copyable and move-only. A moved-from
 * object must not be used: any operation other than destruction or
 * assignment is undefined behavior.
 */
class master_bus {
public:
    /**
     * @headerfile <idfxx/i2c/master>
     * @brief I2C master bus configuration.
     *
     * Every field other than sda, scl, and frequency has a sensible default. For example:
     *
     * @code
     * idfxx::i2c::master_bus bus(idfxx::i2c::port::i2c0, {
     *     .sda = idfxx::gpio_21,
     *     .scl = idfxx::gpio_22,
     *     .frequency = 400_kHz,
     *     .glitch_ignore_cnt = 5,
     *     .enable_internal_pullup = false,
     * });
     * @endcode
     */
    struct config {
        /// GPIO pin for the SDA line.
        idfxx::required<idfxx::gpio> sda;
        /// GPIO pin for the SCL line.
        idfxx::required<idfxx::gpio> scl;
        /// Clock frequency in Hz.
        idfxx::required<quanta::frequency::hertz> frequency;
        /// Clock source for the I2C master bus.
        enum clk_source clk_source = clk_source::default_source;
#if SOC_LP_I2C_SUPPORTED
        /// Clock source for LP I2C bus.
        enum lp_clk_source lp_source_clk = lp_clk_source::default_source;
#endif
        /// Glitch filter count, in cycles of the I2C module clock. The bus ignores pulses that are
        /// shorter than this. Higher values filter more noise, and 0 turns the filter off. The
        /// maximum is 7 on the ESP32 and 15 on other targets.
        uint8_t glitch_ignore_cnt = 7;
        /// Interrupt priority level: `intr_level::level_1`, `level_2` or `level_3`. Without a
        /// value, the driver chooses the level.
        /// @note This has no effect with ESP-IDF 6.1 and earlier. The driver accepts the value, but
        ///       still chooses any level from 1 to 3.
        std::optional<idfxx::intr_level> intr_level = {};
        /// Enable internal pull-up resistors on SDA and SCL.
        bool enable_internal_pullup = true;
        /// Allow powering down the bus during light sleep.
        bool allow_pd = false;
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a new I2C master bus.
     *
     * @param port   I2C port number.
     * @param cfg Bus configuration.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, with the codes listed for make(enum port, const
     * config&).
     *
     * @code
     * idfxx::i2c::master_bus bus(idfxx::i2c::port::i2c0, {
     *     .sda = idfxx::gpio_21,
     *     .scl = idfxx::gpio_22,
     *     .frequency = 400_kHz,
     *     .enable_internal_pullup = false,
     * });
     * @endcode
     */
    [[nodiscard]] explicit master_bus(enum port port, const config& cfg);

    /**
     * @brief Creates a new I2C master bus with default settings.
     *
     * @param port      I2C port number.
     * @param sda       GPIO pin for the SDA line.
     * @param scl       GPIO pin for the SCL line.
     * @param frequency Clock frequency in Hz.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, with the codes listed for make(enum port, const
     * config&).
     */
    [[nodiscard]] explicit master_bus(
        enum port port,
        gpio sda,
        gpio scl,
        quanta::frequency::hertz frequency
    );
#endif

    /**
     * @brief Creates a new I2C master bus.
     *
     * Driver errors other than those listed are passed through. Running out of memory throws
     * std::bad_alloc, or aborts when exceptions are disabled.
     *
     * @param port   I2C port number.
     * @param cfg Bus configuration.
     *
     * @return The new master_bus, or an error.
     * @retval idfxx::errc::invalid_arg @p cfg is invalid. One of these is true:
     *         - config::sda or config::scl is not connected, or the driver rejected the pins.
     *         - config::frequency is 0 Hz or less, or does not fit in 32 bits.
     *         - config::glitch_ignore_cnt is higher than the target's maximum.
     *         - config::intr_level is higher than `intr_level::level_3`.
     * @retval idfxx::errc::invalid_state @p port is already in use.
     * @retval idfxx::errc::not_supported @p cfg has a setting that the target or port doesn't
     * support, such as config::allow_pd on a target that can't keep the bus powered down during
     * light sleep, or a clock source that the LP I2C port can't use.
     * @retval idfxx::errc::not_found No free interrupt was available.
     *
     * @code
     * auto bus = idfxx::i2c::master_bus::make(idfxx::i2c::port::i2c0, {
     *     .sda = idfxx::gpio_21,
     *     .scl = idfxx::gpio_22,
     *     .frequency = 400_kHz,
     *     .enable_internal_pullup = false,
     * });
     * @endcode
     */
    [[nodiscard]] static result<master_bus> make(enum port port, const config& cfg);

    /**
     * @brief Creates a new I2C master bus with default settings.
     *
     * @param port      I2C port number.
     * @param sda       GPIO pin for the SDA line.
     * @param scl       GPIO pin for the SCL line.
     * @param frequency Clock frequency in Hz.
     *
     * @return The new master_bus, or an error, with the codes listed for make(enum port, const
     * config&).
     */
    [[nodiscard]] static result<master_bus>
    make(enum port port, gpio sda, gpio scl, quanta::frequency::hertz frequency);

    /**
     * @brief Destroys the bus and releases its port.
     *
     * Destroying the bus while any thread holds its lock is undefined behavior.
     */
    ~master_bus();

    master_bus(const master_bus&) = delete;
    master_bus& operator=(const master_bus&) = delete;
    master_bus(master_bus&& other) noexcept;
    master_bus& operator=(master_bus&& other) noexcept;

    /** @brief Acquires exclusive access to the bus, waiting as long as needed. */
    void lock() const;

    /**
     * @brief Tries to acquire exclusive access without blocking.
     *
     * @return true if the lock was acquired.
     */
    [[nodiscard]] bool try_lock() const noexcept;

    /**
     * @brief Tries to acquire exclusive access, waiting at most @p timeout.
     *
     * A zero or negative timeout tries once without waiting. A call that does not acquire the
     * lock returns after the timeout has passed, not before.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param timeout Maximum time to wait for the lock.
     *
     * @return true if the lock was acquired.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] bool try_lock_for(const std::chrono::duration<Rep, Period>& timeout) const {
        return retry_for(timeout, [this](TickType_t ticks) { return _try_lock(ticks); });
    }

    /**
     * @brief Tries to acquire exclusive access, waiting until @p deadline at the latest.
     *
     * A deadline that has passed tries once without waiting. A call that does not acquire the
     * lock returns after @p deadline, not before.
     *
     * @tparam Clock    Clock of the deadline.
     * @tparam Duration Duration type of the deadline.
     *
     * @param deadline Time point after which to stop waiting for the lock.
     *
     * @return true if the lock was acquired.
     */
    template<typename Clock, typename Duration>
    [[nodiscard]] bool
    try_lock_until(const std::chrono::time_point<Clock, Duration>& deadline) const {
        return retry_until(deadline, [this](TickType_t ticks) { return _try_lock(ticks); });
    }

    /** @brief Releases exclusive access to the bus. */
    void unlock() const;

    /** @brief Returns the underlying ESP-IDF bus handle. */
    [[nodiscard]] i2c_master_bus_handle_t handle() const { return _handle; }

    /** @brief Returns the I2C port. */
    [[nodiscard]] enum port port() const { return _port; }

    /** @brief Returns the bus clock frequency in Hz. */
    [[nodiscard]] quanta::frequency::hertz frequency() const { return _frequency; }

    /**
     * @brief Scans for devices on the bus.
     *
     * Probes addresses 0x08-0x77 and returns those that acknowledge.
     *
     * @return Addresses of responding devices.
     */
    [[nodiscard]] std::vector<uint16_t> scan_devices() const {
        return scan_devices(DEFAULT_TIMEOUT);
    }

    /**
     * @brief Scans for devices on the bus.
     *
     * Probes addresses 0x08-0x77 and returns those that acknowledge.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param timeout Maximum time to wait for the bus and for the response, for each probe.
     *
     * @return Addresses of responding devices.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] std::vector<uint16_t>
    scan_devices(const std::chrono::duration<Rep, Period>& timeout) const {
        return _scan_devices(idfxx::detail::delay_microseconds(timeout));
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Probes for a device at the specified address.
     *
     * @param address Device address.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::not_found if no device acknowledges.
     * @throws std::system_error with idfxx::errc::timeout if the bus could not be acquired in time,
     *         if no time was left after the bus was acquired, or if the probe timed out on the bus
     *         (for example, SCL held low).
     * @throws std::system_error on another error.
     */
    void probe(uint16_t address) const { probe(address, DEFAULT_TIMEOUT); }

    /**
     * @brief Probes for a device at the specified address.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param address Device address.
     * @param timeout Maximum time to wait for the bus and for the response.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::not_found if no device acknowledges.
     * @throws std::system_error with idfxx::errc::timeout if the bus could not be acquired in time,
     *         if no time was left after the bus was acquired, or if the probe timed out on the bus
     *         (for example, SCL held low).
     * @throws std::system_error on another error.
     */
    template<typename Rep, typename Period>
    void probe(uint16_t address, const std::chrono::duration<Rep, Period>& timeout) const {
        unwrap(_probe(address, idfxx::detail::deadline_after(timeout)));
    }
#endif

    /**
     * @brief Probes for a device at the specified address.
     *
     * @param address Device address.
     *
     * @return Success if the device acknowledges, or an error.
     * @retval idfxx::errc::not_found No device acknowledged.
     * @retval idfxx::errc::timeout The bus could not be acquired in time, no time was left after
     * the bus was acquired, or the probe timed out on the bus (for example, SCL held low).
     */
    [[nodiscard]] result<void> try_probe(uint16_t address) const {
        return try_probe(address, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Probes for a device at the specified address.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param address Device address.
     * @param timeout Maximum time to wait for the bus and for the response.
     *
     * @return Success if the device acknowledges, or an error.
     * @retval idfxx::errc::not_found No device acknowledged.
     * @retval idfxx::errc::timeout The bus could not be acquired in time, no time was left after
     * the bus was acquired, or the probe timed out on the bus (for example, SCL held low).
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void>
    try_probe(uint16_t address, const std::chrono::duration<Rep, Period>& timeout) const {
        return _probe(address, idfxx::detail::deadline_after(timeout));
    }

private:
    friend class master_device;

    class bus_mutex;

    explicit master_bus(
        i2c_master_bus_handle_t handle,
        enum port port,
        quanta::frequency::hertz frequency
    );

    void _delete() noexcept;

    // Takes the bus lock, waiting until the deadline at most. A deadline of time_point::max()
    // waits without a limit. The returned lock doesn't own the mutex if it wasn't acquired in
    // time.
    [[nodiscard]] std::unique_lock<bus_mutex>
    _lock_until(std::chrono::steady_clock::time_point deadline) const;

    // Takes the bus lock, waiting at most the given number of ticks.
    [[nodiscard]] bool _try_lock(TickType_t ticks) const;

    // Returns the timeout in milliseconds that the driver gets for a transfer that must end by the
    // deadline. A deadline of time_point::max() gives -1, which the driver treats as no limit.
    // Returns std::nullopt if the deadline has passed. A transfer must not start then.
    [[nodiscard]] static std::optional<int>
    _xfer_timeout_ms(std::chrono::steady_clock::time_point deadline);

    // The timeout is for each probe. It is not negative, and it is at most
    // chrono::detail::max_timeout, which means no limit.
    [[nodiscard]] std::vector<uint16_t> _scan_devices(std::chrono::microseconds timeout) const;
    [[nodiscard]] result<void>
    _probe(uint16_t address, std::chrono::steady_clock::time_point deadline) const;

    mutable std::unique_ptr<bus_mutex> _mux;
    i2c_master_bus_handle_t _handle = nullptr;
    enum port _port;
    quanta::frequency::hertz _frequency;
};

/**
 * @headerfile <idfxx/i2c/master>
 * @brief Size of the register address sent before register reads and writes.
 *
 * Selected per device with master_device::config::register_address.
 */
enum class register_address_size : uint8_t {
    one_byte,  ///< One-byte register address (registers 0x00-0xFF).
    two_bytes, ///< Two-byte register address, sent most significant byte first.
};

/** @cond INTERNAL */
namespace detail {

// Unsigned integer types that can be read from or written to a register as a whole value. bool and
// the character types are excluded: they hold truth values or text, not register contents.
template<typename T>
concept register_value = std::unsigned_integral<T> && !std::same_as<std::remove_cv_t<T>, bool> &&
    !std::same_as<std::remove_cv_t<T>, char> && !std::same_as<std::remove_cv_t<T>, char8_t> &&
    !std::same_as<std::remove_cv_t<T>, char16_t> && !std::same_as<std::remove_cv_t<T>, char32_t> &&
    !std::same_as<std::remove_cv_t<T>, wchar_t>;

// Shift (in bits) of the byte at index i of a sizeof(T)-byte value sent in the given order.
template<register_value T>
constexpr unsigned register_value_shift(size_t i, std::endian order) noexcept {
    return static_cast<unsigned>((order == std::endian::big ? sizeof(T) - 1 - i : i) * 8);
}

// Encodes value into out in the given byte order.
template<register_value T>
constexpr void
encode_register_value(T value, std::endian order, std::span<uint8_t, sizeof(T)> out) noexcept {
    for (size_t i = 0; i < sizeof(T); ++i) {
        out[i] = static_cast<uint8_t>(value >> register_value_shift<T>(i, order));
    }
}

// Decodes a value sent in the given byte order.
template<register_value T>
[[nodiscard]] constexpr std::remove_cv_t<T>
decode_register_value(std::span<const uint8_t, sizeof(T)> in, std::endian order) noexcept {
    std::remove_cv_t<T> value = 0;
    for (size_t i = 0; i < sizeof(T); ++i) {
        value = static_cast<std::remove_cv_t<T>>(
            value | (static_cast<std::remove_cv_t<T>>(in[i]) << register_value_shift<T>(i, order))
        );
    }
    return value;
}

} // namespace detail
/** @endcond */

/**
 * @headerfile <idfxx/i2c/master>
 * @brief I2C device at a specific address with register operations.
 *
 * Represents a specific device on an I2C bus. Provides methods for
 * raw data transfer and register-based read/write operations. Every transfer
 * finishes before the call that starts it returns.
 *
 * @par Transfer errors
 * These apply to transmit(), receive(), the register methods,
 * execute_operations() and change_address(). probe() documents its own codes.
 * - `idfxx::errc::invalid_response`: the device didn't acknowledge, the
 *   transfer timed out on the bus (including clock stretching beyond
 *   config::scl_wait), or it didn't finish within the caller's timeout.
 *   The driver can't tell these apart. They are reported the same way on
 *   every supported ESP-IDF version. For long transfers, raise the timeout.
 * - `idfxx::errc::timeout`: the call timed out while it waited for the bus,
 *   or it acquired the bus with no time left. No transfer starts.
 * - Other driver errors are passed through.
 *
 * The timeout of each call covers both the wait for the bus and the
 * transfer. See master_bus for the timeout rules.
 *
 * This type is non-copyable and move-only. A moved-from
 * object must not be used: any operation other than destruction or
 * assignment is undefined behavior.
 */
class master_device {
public:
    /**
     * @headerfile <idfxx/i2c/master>
     * @brief I2C device configuration.
     *
     * Provides per-device settings for SCL speed, addressing mode, and ACK behavior.
     *
     * @code
     * idfxx::i2c::master_device device(bus, 0x3C, {
     *     .scl_speed = 400_kHz,
     *     .disable_ack_check = true,
     * });
     * @endcode
     */
    struct config {
        /// Per-device SCL speed, or std::nullopt to use the bus frequency. An explicit speed of 0
        /// Hz or less is rejected with `errc::invalid_arg` when the device is created.
        std::optional<quanta::frequency::hertz> scl_speed = std::nullopt;
        /// Longest time that the device can stretch the clock (hold SCL low) during a transfer, or
        /// std::nullopt to let the driver choose. An explicit time of 0 or less is rejected with
        /// `errc::invalid_arg` when the device is created. A time longer than the hardware supports
        /// is shortened to the longest time that it supports. The driver then logs a warning at
        /// the first transfer.
        std::optional<std::chrono::microseconds> scl_wait = std::nullopt;
#if SOC_I2C_SUPPORT_10BIT_ADDR
        bool addr_10bit = false; ///< Use 10-bit addressing mode instead of 7-bit.
#endif
        bool disable_ack_check = false; ///< Disable ACK checking for this device.
        /// Size of the register address sent before register reads and writes. Most devices use one
        /// byte. Devices with 16-bit register addresses, such as larger EEPROMs, use two_bytes.
        register_address_size register_address = register_address_size::one_byte;
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a new device on the specified bus.
     *
     * Does not take ownership of @p bus. It is the caller's responsibility to ensure that
     * this device does not outlive the bus.
     *
     * @param bus     The parent bus.
     * @param address Device address.
     * @param cfg     Device configuration.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, with the codes listed for
     *         make(master_bus&, uint16_t, const config&).
     *
     * @code
     * idfxx::i2c::master_device device(bus, 0x3C, {
     *     .scl_speed = 400_kHz,
     * });
     * @endcode
     */
    [[nodiscard]] explicit master_device(master_bus& bus, uint16_t address, const config& cfg);

    /**
     * @brief Creates a new device on the specified bus.
     *
     * Does not take ownership of @p bus. It is the caller's responsibility to ensure that
     * this device does not outlive the bus.
     *
     * @param bus     The parent bus.
     * @param address Device address.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, with the codes listed for
     *         make(master_bus&, uint16_t, const config&).
     */
    [[nodiscard]] explicit master_device(master_bus& bus, uint16_t address);
#endif

    /**
     * @brief Creates a new device on the specified bus.
     *
     * Does not take ownership of @p bus. It is the caller's responsibility to ensure that
     * this device does not outlive the bus.
     *
     * Driver errors other than those listed are passed through. Running out of memory throws
     * std::bad_alloc, or aborts when exceptions are disabled.
     *
     * @param bus     The parent bus.
     * @param address Device address.
     * @param cfg     Device configuration.
     *
     * @return The new master_device, or an error.
     * @retval idfxx::errc::invalid_arg config::scl_speed is 0 Hz or less or does not fit in 32
     * bits, config::scl_wait is 0 or less, or the driver rejected the configuration.
     *
     * @code
     * auto device = idfxx::i2c::master_device::make(bus, 0x3C, {
     *     .scl_speed = 400_kHz,
     * });
     * @endcode
     */
    [[nodiscard]] static result<master_device>
    make(master_bus& bus, uint16_t address, const config& cfg);

    /**
     * @brief Creates a new device on the specified bus.
     *
     * Does not take ownership of @p bus. It is the caller's responsibility to ensure that
     * this device does not outlive the bus.
     *
     * @param bus     The parent bus.
     * @param address Device address.
     *
     * @return The new master_device, or an error, with the codes listed for
     *         make(master_bus&, uint16_t, const config&).
     */
    [[nodiscard]] static result<master_device> make(master_bus& bus, uint16_t address);

    ~master_device();

    master_device(const master_device&) = delete;
    master_device& operator=(const master_device&) = delete;
    master_device(master_device&& other) noexcept;
    master_device& operator=(master_device&& other) noexcept;

    /**
     * @brief Returns the parent bus.
     * @pre The object has not been moved from.
     */
    [[nodiscard]] master_bus& bus() const {
        assert(_bus != nullptr);
        return *_bus;
    }

    /** @brief Returns the underlying ESP-IDF device handle. */
    [[nodiscard]] i2c_master_dev_handle_t handle() const { return _handle; }

    /** @brief Returns the device address. */
    [[nodiscard]] uint16_t address() const { return _address; }

    /**
     * @brief Returns the size of the register address sent before register reads and writes.
     *
     * @return The size set by config::register_address when the device was created.
     */
    [[nodiscard]] register_address_size register_address() const noexcept {
        return _register_address;
    }

    /**
     * @brief Returns the SCL speed that the device was configured with.
     *
     * This is the configured speed, not a measurement of the clock generated on the bus.
     *
     * @return config::scl_speed when it was set, or else the bus frequency when the device was
     * created.
     */
    [[nodiscard]] quanta::frequency::hertz scl_speed() const noexcept { return _scl_speed; }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Probes the device.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::not_found if the device does not acknowledge.
     * @throws std::system_error with idfxx::errc::timeout if the bus could not be acquired in time,
     *         if no time was left after the bus was acquired, or if the probe timed out on the bus
     *         (for example, SCL held low).
     * @throws std::system_error on another error.
     */
    void probe() const { probe(DEFAULT_TIMEOUT); }

    /**
     * @brief Probes the device.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param timeout Maximum time to wait for the bus and for the response.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::not_found if the device does not acknowledge.
     * @throws std::system_error with idfxx::errc::timeout if the bus could not be acquired in time,
     *         if no time was left after the bus was acquired, or if the probe timed out on the bus
     *         (for example, SCL held low).
     * @throws std::system_error on another error.
     */
    template<typename Rep, typename Period>
    void probe(const std::chrono::duration<Rep, Period>& timeout) const {
        unwrap(try_probe(timeout));
    }
#endif

    /**
     * @brief Probes the device.
     *
     * @return Success if the device acknowledges, or an error.
     * @retval idfxx::errc::not_found The device did not acknowledge.
     * @retval idfxx::errc::timeout The bus could not be acquired in time, no time was left after
     * the bus was acquired, or the probe timed out on the bus (for example, SCL held low).
     */
    [[nodiscard]] result<void> try_probe() const { return try_probe(DEFAULT_TIMEOUT); }

    /**
     * @brief Probes the device.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param timeout Maximum time to wait for the bus and for the response.
     *
     * @return Success if the device acknowledges, or an error.
     * @retval idfxx::errc::not_found The device did not acknowledge.
     * @retval idfxx::errc::timeout The bus could not be acquired in time, no time was left after
     * the bus was acquired, or the probe timed out on the bus (for example, SCL held low).
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_probe(const std::chrono::duration<Rep, Period>& timeout) const {
        if (_handle == nullptr) {
            return error(errc::invalid_state);
        }
        return _bus->try_probe(_address, timeout);
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Transmits data to the device.
     *
     * @param data Data to transmit.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     *
     * @code
     * std::array<uint8_t, 3> cmd{0x00, 0xAF, 0x01};
     * device.transmit(cmd);
     * device.transmit({cmd.data() + 1, 2}); // the last two bytes
     * @endcode
     */
    void transmit(byte_view data) { unwrap(try_transmit(data)); }

    /**
     * @brief Transmits data to the device.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param data Data to transmit.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     */
    template<typename Rep, typename Period>
    void transmit(byte_view data, const std::chrono::duration<Rep, Period>& timeout) {
        unwrap(try_transmit(data, timeout));
    }

    /**
     * @brief Transmits literal bytes to the device.
     *
     * @param data Bytes to transmit, written as a braced list.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     *
     * @code
     * device.transmit({0x00, 0xAF});
     * @endcode
     */
    void transmit(std::initializer_list<uint8_t> data) { unwrap(try_transmit(data)); }

    /**
     * @brief Transmits literal bytes to the device.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param data Bytes to transmit, written as a braced list.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     */
    template<typename Rep, typename Period>
    void transmit(
        std::initializer_list<uint8_t> data,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        unwrap(try_transmit(data, timeout));
    }

    /**
     * @brief Transmits data from multiple buffers in a single I2C transaction.
     *
     * Convenience overload that accepts two or more buffers as separate arguments.
     *
     * @tparam Buffers Types convertible to idfxx::byte_view, such as std::array, std::vector or
     *                 std::span of uint8_t or std::byte.
     * @param buffers Buffers to transmit, in order.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     *
     * @code
     * std::array<uint8_t, 1> reg{0x10};
     * std::array<uint8_t, 4> data{0x01, 0x02, 0x03, 0x04};
     * device.transmit(reg, data);
     * @endcode
     */
    template<std::convertible_to<byte_view>... Buffers>
        requires(sizeof...(Buffers) > 1)
    void transmit(const Buffers&... buffers) {
        unwrap(try_transmit(buffers...));
    }

    /**
     * @brief Transmits data from multiple buffers in a single I2C transaction.
     *
     * Performs a scatter-gather transmit, sending data from each buffer
     * sequentially without intermediate stop conditions.
     *
     * @param buffers Buffers to transmit, in order.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     *
     * @code
     * std::array<uint8_t, 1> reg{0x10};
     * std::array<std::byte, 2> payload{std::byte{0x12}, std::byte{0x34}};
     * std::array<idfxx::byte_view, 2> parts{reg, payload};
     * device.transmit(parts);
     * @endcode
     */
    void transmit(std::span<const byte_view> buffers) { unwrap(try_transmit(buffers)); }

    /**
     * @brief Transmits data from multiple buffers in a single I2C transaction.
     *
     * Performs a scatter-gather transmit, sending data from each buffer
     * sequentially without intermediate stop conditions.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param buffers Buffers to transmit, in order.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     */
    template<typename Rep, typename Period>
    void transmit(
        std::span<const byte_view> buffers,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        unwrap(try_transmit(buffers, timeout));
    }
#endif

    /**
     * @brief Transmits data to the device.
     *
     * @param data Data to transmit.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_transmit(byte_view data) {
        return try_transmit(data, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Transmits data to the device.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param data Data to transmit.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return Success, or an error.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void>
    try_transmit(byte_view data, const std::chrono::duration<Rep, Period>& timeout) {
        return _try_transmit(data, idfxx::detail::deadline_after(timeout));
    }

    /**
     * @brief Transmits literal bytes to the device.
     *
     * @param data Bytes to transmit, written as a braced list.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_transmit(std::initializer_list<uint8_t> data) {
        return try_transmit(data, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Transmits literal bytes to the device.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param data Bytes to transmit, written as a braced list.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return Success, or an error.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_transmit(
        std::initializer_list<uint8_t> data,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return try_transmit(byte_view{data.begin(), data.size()}, timeout);
    }

    /**
     * @brief Transmits data from multiple buffers in a single I2C transaction.
     *
     * Convenience overload that accepts two or more buffers as separate arguments.
     *
     * @tparam Buffers Types convertible to idfxx::byte_view, such as std::array, std::vector or
     *                 std::span of uint8_t or std::byte.
     * @param buffers Buffers to transmit, in order.
     *
     * @return Success, or an error.
     */
    template<std::convertible_to<byte_view>... Buffers>
        requires(sizeof...(Buffers) > 1)
    [[nodiscard]] result<void> try_transmit(const Buffers&... buffers) {
        const std::array<byte_view, sizeof...(Buffers)> views{byte_view(buffers)...};
        return try_transmit(std::span<const byte_view>{views});
    }

    /**
     * @brief Transmits data from multiple buffers in a single I2C transaction.
     *
     * Performs a scatter-gather transmit, sending data from each buffer
     * sequentially without intermediate stop conditions.
     *
     * @param buffers Buffers to transmit, in order.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_transmit(std::span<const byte_view> buffers) {
        return try_transmit(buffers, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Transmits data from multiple buffers in a single I2C transaction.
     *
     * Performs a scatter-gather transmit, sending data from each buffer
     * sequentially without intermediate stop conditions.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param buffers Buffers to transmit, in order.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return Success, or an error.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_transmit(
        std::span<const byte_view> buffers,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return _try_multi_buffer_transmit(buffers, idfxx::detail::deadline_after(timeout));
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Changes the I2C address used for subsequent operations.
     *
     * Useful for devices whose address can change at runtime, such as
     * after configuring an I2C multiplexer.
     *
     * @param new_address The new device address.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p new_address doesn't fit the
     * device's addressing mode (the address is unchanged), or on failure.
     */
    void change_address(uint16_t new_address) { unwrap(try_change_address(new_address)); }

    /**
     * @brief Changes the I2C address used for subsequent operations.
     *
     * Useful for devices whose address can change at runtime, such as
     * after configuring an I2C multiplexer.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param new_address The new device address.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p new_address doesn't fit the
     * device's addressing mode (the address is unchanged), or on failure.
     */
    template<typename Rep, typename Period>
    void change_address(uint16_t new_address, const std::chrono::duration<Rep, Period>& timeout) {
        unwrap(try_change_address(new_address, timeout));
    }
#endif

    /**
     * @brief Changes the I2C address used for subsequent operations.
     *
     * Useful for devices whose address can change at runtime, such as
     * after configuring an I2C multiplexer.
     *
     * @param new_address The new device address.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p new_address doesn't fit the device's addressing mode:
     * above 0x7F for a 7-bit device, or 0x7F or below for a 10-bit device. The address is
     * unchanged.
     */
    [[nodiscard]] result<void> try_change_address(uint16_t new_address) {
        return try_change_address(new_address, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Changes the I2C address used for subsequent operations.
     *
     * Useful for devices whose address can change at runtime, such as
     * after configuring an I2C multiplexer.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param new_address The new device address.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p new_address doesn't fit the device's addressing mode:
     * above 0x7F for a 7-bit device, or 0x7F or below for a 10-bit device. The address is
     * unchanged.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void>
    try_change_address(uint16_t new_address, const std::chrono::duration<Rep, Period>& timeout) {
        return _try_change_address(new_address, idfxx::detail::deadline_after(timeout));
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Executes a custom sequence of I2C operations.
     *
     * Performs the given sequence of START, WRITE, READ, and STOP
     * operations. Useful for non-standard I2C protocols.
     *
     * The device address, with the read/write bit set from the operation that
     * follows, is sent automatically after each START. Do not include it in the
     * write data.
     *
     * @param ops Operations to execute.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, receive buffers
     *       must reside in internal RAM (not PSRAM). Otherwise the call fails with
     *       `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * uint8_t reg = 0x10;
     * uint8_t buf[4];
     * device.execute_operations(std::array{
     *     idfxx::i2c::operation{.command = idfxx::i2c::operation_command::start},
     *     idfxx::i2c::operation{.command = idfxx::i2c::operation_command::write,
     *                           .write_data = {&reg, 1}},
     *     idfxx::i2c::operation{.command = idfxx::i2c::operation_command::start},
     *     idfxx::i2c::operation{.command = idfxx::i2c::operation_command::read,
     *                           .read_data = buf,
     *                           .ack_type = idfxx::i2c::ack_value::nack},
     *     idfxx::i2c::operation{.command = idfxx::i2c::operation_command::stop},
     * });
     * @endcode
     */
    void execute_operations(std::span<const operation> ops) { unwrap(try_execute_operations(ops)); }

    /**
     * @brief Executes a custom sequence of I2C operations.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param ops Operations to execute.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, receive buffers
     *       must reside in internal RAM (not PSRAM). Otherwise the call fails with
     *       `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    template<typename Rep, typename Period>
    void execute_operations(
        std::span<const operation> ops,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        unwrap(try_execute_operations(ops, timeout));
    }
#endif

    /**
     * @brief Executes a custom sequence of I2C operations.
     *
     * Performs the given sequence of START, WRITE, READ, and STOP
     * operations. Useful for non-standard I2C protocols.
     *
     * The device address, with the read/write bit set from the operation that
     * follows, is sent automatically after each START. Do not include it in the
     * write data.
     *
     * @param ops Operations to execute.
     *
     * @return Success, or an error.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, receive buffers
     *       must reside in internal RAM (not PSRAM). Otherwise the call fails with
     *       `idfxx::errc::invalid_arg`.
     */
    [[nodiscard]] result<void> try_execute_operations(std::span<const operation> ops) {
        return try_execute_operations(ops, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Executes a custom sequence of I2C operations.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param ops Operations to execute.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return Success, or an error.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, receive buffers
     *       must reside in internal RAM (not PSRAM). Otherwise the call fails with
     *       `idfxx::errc::invalid_arg`.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_execute_operations(
        std::span<const operation> ops,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return _try_execute_operations(ops, idfxx::detail::deadline_after(timeout));
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Receives data from the device, filling a buffer.
     *
     * Always reads exactly `buf.size()` bytes, filling the whole buffer.
     *
     * @param buf Buffer for received data.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, receive buffers
     *       must reside in internal RAM (not PSRAM). Otherwise the call fails with
     *       `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     *
     * @code
     * std::vector<uint8_t> buf(16);
     * device.receive(buf);
     * @endcode
     */
    void receive(byte_span buf) { unwrap(try_receive(buf)); }

    /**
     * @brief Receives data from the device, filling a buffer.
     *
     * Always reads exactly `buf.size()` bytes, filling the whole buffer.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param buf     Buffer for received data.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, receive buffers
     *       must reside in internal RAM (not PSRAM). Otherwise the call fails with
     *       `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     */
    template<typename Rep, typename Period>
    void receive(byte_span buf, const std::chrono::duration<Rep, Period>& timeout) {
        unwrap(try_receive(buf, timeout));
    }

    /**
     * @brief Receives a fixed number of bytes from the device.
     *
     * @tparam N Number of bytes to receive.
     *
     * @return The bytes received.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the bytes are received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     *
     * @code
     * auto status = device.receive<2>();
     * @endcode
     */
    template<size_t N>
        requires(N > 0)
    [[nodiscard]] std::array<uint8_t, N> receive() {
        return unwrap(try_receive<N>());
    }

    /**
     * @brief Receives a fixed number of bytes from the device.
     *
     * @tparam N Number of bytes to receive.
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return The bytes received.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the bytes are received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on error.
     */
    template<size_t N, typename Rep, typename Period>
        requires(N > 0)
    [[nodiscard]] std::array<uint8_t, N>
    receive(const std::chrono::duration<Rep, Period>& timeout) {
        return unwrap(try_receive<N>(timeout));
    }
#endif

    /**
     * @brief Receives data from the device, filling a buffer.
     *
     * Always reads exactly `buf.size()` bytes, filling the whole buffer.
     *
     * @param buf Buffer for received data.
     *
     * @return Success, or an error.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, receive buffers
     *       must reside in internal RAM (not PSRAM). Otherwise the call fails with
     *       `idfxx::errc::invalid_arg`.
     */
    [[nodiscard]] result<void> try_receive(byte_span buf) {
        return try_receive(buf, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Receives data from the device, filling a buffer.
     *
     * Always reads exactly `buf.size()` bytes, filling the whole buffer.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param buf     Buffer for received data.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return Success, or an error.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, receive buffers
     *       must reside in internal RAM (not PSRAM). Otherwise the call fails with
     *       `idfxx::errc::invalid_arg`.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void>
    try_receive(byte_span buf, const std::chrono::duration<Rep, Period>& timeout) {
        return _try_receive(buf, idfxx::detail::deadline_after(timeout));
    }

    /**
     * @brief Receives a fixed number of bytes from the device.
     *
     * @tparam N Number of bytes to receive.
     *
     * @return The bytes received, or an error.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the bytes are received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     */
    template<size_t N>
        requires(N > 0)
    [[nodiscard]] result<std::array<uint8_t, N>> try_receive() {
        return try_receive<N>(DEFAULT_TIMEOUT);
    }

    /**
     * @brief Receives a fixed number of bytes from the device.
     *
     * @tparam N Number of bytes to receive.
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return The bytes received, or an error.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the bytes are received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     */
    template<size_t N, typename Rep, typename Period>
        requires(N > 0)
    [[nodiscard]] result<std::array<uint8_t, N>>
    try_receive(const std::chrono::duration<Rep, Period>& timeout) {
        std::array<uint8_t, N> buf{};
        return try_receive(buf, timeout).transform([&]() { return buf; });
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Writes data to a register.
     *
     * @param reg Register address, sent in the size set by config::register_address.
     * @param buf Data to write.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     *
     * @code
     * std::array<uint8_t, 3> data{0x01, 0x02, 0x03};
     * sensor.write_register(0x10, data);
     * @endcode
     */
    void write_register(uint16_t reg, byte_view buf) { unwrap(try_write_register(reg, buf)); }

    /**
     * @brief Writes data to a register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg Register address, sent in the size set by config::register_address.
     * @param buf Data to write.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     */
    template<typename Rep, typename Period>
    void
    write_register(uint16_t reg, byte_view buf, const std::chrono::duration<Rep, Period>& timeout) {
        unwrap(try_write_register(reg, buf, timeout));
    }

    /**
     * @brief Writes literal bytes to a register.
     *
     * @param reg  Register address, sent in the size set by config::register_address.
     * @param data Bytes to write, written as a braced list.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     *
     * @code
     * sensor.write_register(0x20, {0x47, 0x00});
     * @endcode
     */
    void write_register(uint16_t reg, std::initializer_list<uint8_t> data) {
        unwrap(try_write_register(reg, data));
    }

    /**
     * @brief Writes literal bytes to a register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param data    Bytes to write, written as a braced list.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     */
    template<typename Rep, typename Period>
    void write_register(
        uint16_t reg,
        std::initializer_list<uint8_t> data,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        unwrap(try_write_register(reg, data, timeout));
    }

    /**
     * @brief Writes a single byte to a register.
     *
     * @param reg   Register address, sent in the size set by config::register_address.
     * @param value Byte to write.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     */
    void write_register(uint16_t reg, uint8_t value) { unwrap(try_write_register(reg, value)); }

    /**
     * @brief Writes a single byte to a register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param value   Byte to write.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     */
    template<typename Rep, typename Period>
    void
    write_register(uint16_t reg, uint8_t value, const std::chrono::duration<Rep, Period>& timeout) {
        unwrap(try_write_register(reg, value, timeout));
    }

    /**
     * @brief Writes a multi-byte integer value to a register.
     *
     * The value is sent as sizeof(T) bytes in the given byte order.
     *
     * @tparam T Unsigned integer type of the value, such as uint16_t or uint32_t. bool and the
     *           character types are not accepted.
     *
     * @param reg   Register address, sent in the size set by config::register_address.
     * @param value Value to write.
     * @param order Byte order that the device expects: std::endian::big (most significant byte
     *              first) or std::endian::little.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     *
     * @code
     * // Set the top bit of a 16-bit configuration register sent most significant byte first
     * auto config = sensor.read_register<uint16_t>(0x01, std::endian::big);
     * sensor.write_register<uint16_t>(0x01, config | 0x8000, std::endian::big);
     * @endcode
     */
    template<detail::register_value T>
    void write_register(uint16_t reg, T value, std::endian order) {
        unwrap(try_write_register(reg, value, order));
    }

    /**
     * @brief Writes a multi-byte integer value to a register.
     *
     * The value is sent as sizeof(T) bytes in the given byte order.
     *
     * @tparam T Unsigned integer type of the value, such as uint16_t or uint32_t. bool and the
     *           character types are not accepted.
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param value   Value to write.
     * @param order   Byte order that the device expects: std::endian::big (most significant byte
     *                first) or std::endian::little.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     *
     * @code
     * using namespace std::chrono_literals;
     *
     * sensor.write_register<uint16_t>(0x01, 0x8583, std::endian::big, 100ms);
     * @endcode
     */
    template<detail::register_value T, typename Rep, typename Period>
    void write_register(
        uint16_t reg,
        T value,
        std::endian order,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        unwrap(try_write_register(reg, value, order, timeout));
    }

    /** @cond INTERNAL */
    // A value wider than a byte without a byte order would otherwise convert to the uint8_t
    // overload and write only its low byte. Pass the byte order, or a uint8_t for a single byte.
    // The check is by type, so wide unsigned masks such as 0x80u or ESP-IDF's BIT(n) are rejected
    // too. Use uint8_t register constants.
    template<detail::register_value T>
        requires(sizeof(T) > 1)
    void write_register(uint16_t, T) = delete;
    template<detail::register_value T, typename Rep, typename Period>
        requires(sizeof(T) > 1)
    void write_register(uint16_t, T, const std::chrono::duration<Rep, Period>&) = delete;
    /** @endcond */
#endif

    /**
     * @brief Writes data to a register.
     *
     * @param reg Register address, sent in the size set by config::register_address.
     * @param buf Data to write.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     */
    [[nodiscard]] result<void> try_write_register(uint16_t reg, byte_view buf) {
        return try_write_register(reg, buf, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Writes data to a register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg Register address, sent in the size set by config::register_address.
     * @param buf Data to write.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_write_register(
        uint16_t reg,
        byte_view buf,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return _try_write_register(reg, buf, idfxx::detail::deadline_after(timeout));
    }

    /**
     * @brief Writes literal bytes to a register.
     *
     * @param reg  Register address, sent in the size set by config::register_address.
     * @param data Bytes to write, written as a braced list.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     */
    [[nodiscard]] result<void>
    try_write_register(uint16_t reg, std::initializer_list<uint8_t> data) {
        return try_write_register(reg, data, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Writes literal bytes to a register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param data    Bytes to write, written as a braced list.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_write_register(
        uint16_t reg,
        std::initializer_list<uint8_t> data,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return try_write_register(reg, byte_view{data.begin(), data.size()}, timeout);
    }

    /**
     * @brief Writes a single byte to a register.
     *
     * @param reg   Register address, sent in the size set by config::register_address.
     * @param value Byte to write.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     */
    [[nodiscard]] result<void> try_write_register(uint16_t reg, uint8_t value) {
        return try_write_register(reg, value, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Writes a single byte to a register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param value   Byte to write.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_write_register(
        uint16_t reg,
        uint8_t value,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return _try_write_register(
            reg, byte_view{&value, 1}, idfxx::detail::deadline_after(timeout)
        );
    }

    /**
     * @brief Writes a multi-byte integer value to a register.
     *
     * The value is sent as sizeof(T) bytes in the given byte order.
     *
     * @tparam T Unsigned integer type of the value, such as uint16_t or uint32_t. bool and the
     *           character types are not accepted.
     *
     * @param reg   Register address, sent in the size set by config::register_address.
     * @param value Value to write.
     * @param order Byte order that the device expects: std::endian::big (most significant byte
     *              first) or std::endian::little.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     */
    template<detail::register_value T>
    [[nodiscard]] result<void> try_write_register(uint16_t reg, T value, std::endian order) {
        return try_write_register(reg, value, order, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Writes a multi-byte integer value to a register.
     *
     * The value is sent as sizeof(T) bytes in the given byte order.
     *
     * @tparam T Unsigned integer type of the value, such as uint16_t or uint32_t. bool and the
     *           character types are not accepted.
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param value   Value to write.
     * @param order   Byte order that the device expects: std::endian::big (most significant byte
     *                first) or std::endian::little.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     */
    template<detail::register_value T, typename Rep, typename Period>
    [[nodiscard]] result<void> try_write_register(
        uint16_t reg,
        T value,
        std::endian order,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        std::array<uint8_t, sizeof(T)> buf;
        detail::encode_register_value<T>(value, order, buf);
        return _try_write_register(reg, buf, idfxx::detail::deadline_after(timeout));
    }

    /** @cond INTERNAL */
    // A value wider than a byte without a byte order would otherwise convert to the uint8_t
    // overload and write only its low byte. Pass the byte order, or a uint8_t for a single byte.
    // The check is by type, so wide unsigned masks such as 0x80u or ESP-IDF's BIT(n) are rejected
    // too. Use uint8_t register constants.
    template<detail::register_value T>
        requires(sizeof(T) > 1)
    void try_write_register(uint16_t, T) = delete;
    template<detail::register_value T, typename Rep, typename Period>
        requires(sizeof(T) > 1)
    void try_write_register(uint16_t, T, const std::chrono::duration<Rep, Period>&) = delete;
    /** @endcond */

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Writes data to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param buf       Data to write to each register.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if a register in @p registers exceeds
     *         0xFF on a device using one-byte register addresses (nothing is sent), or on error.
     *
     * @code
     * std::array<uint16_t, 3> channels{0x06, 0x0A, 0x0E};
     * std::array<uint8_t, 4> off{0x00, 0x00, 0x00, 0x10};
     * pwm.write_registers(channels, off);
     * @endcode
     */
    void write_registers(std::span<const uint16_t> registers, byte_view buf) {
        unwrap(try_write_registers(registers, buf));
    }

    /**
     * @brief Writes data to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param buf       Data to write to each register.
     * @param timeout   Maximum time to wait for the bus and for all of the writes.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if a register in @p registers exceeds
     *         0xFF on a device using one-byte register addresses (nothing is sent), or on error.
     */
    template<typename Rep, typename Period>
    void write_registers(
        std::span<const uint16_t> registers,
        byte_view buf,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        unwrap(try_write_registers(registers, buf, timeout));
    }

    /**
     * @brief Writes literal bytes to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param data      Bytes to write to each register, written as a braced list.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if a register in @p registers exceeds
     *         0xFF on a device using one-byte register addresses (nothing is sent), or on error.
     */
    void write_registers(std::span<const uint16_t> registers, std::initializer_list<uint8_t> data) {
        unwrap(try_write_registers(registers, data));
    }

    /**
     * @brief Writes literal bytes to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param data      Bytes to write to each register, written as a braced list.
     * @param timeout   Maximum time to wait for the bus and for all of the writes.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if a register in @p registers exceeds
     *         0xFF on a device using one-byte register addresses (nothing is sent), or on error.
     */
    template<typename Rep, typename Period>
    void write_registers(
        std::span<const uint16_t> registers,
        std::initializer_list<uint8_t> data,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        unwrap(try_write_registers(registers, data, timeout));
    }

    // C++23: std::span cannot be constructed from a braced initializer list until C++26 (P2447).
    // Remove the initializer_list register overloads when C++26 becomes the minimum standard.

    /**
     * @brief Writes data to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param buf       Data to write to each register.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if a register in @p registers exceeds
     *         0xFF on a device using one-byte register addresses (nothing is sent), or on error.
     */
    void write_registers(std::initializer_list<uint16_t> registers, byte_view buf) {
        unwrap(try_write_registers(registers, buf));
    }

    /**
     * @brief Writes data to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param buf       Data to write to each register.
     * @param timeout   Maximum time to wait for the bus and for all of the writes.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if a register in @p registers exceeds
     *         0xFF on a device using one-byte register addresses (nothing is sent), or on error.
     */
    template<typename Rep, typename Period>
    void write_registers(
        std::initializer_list<uint16_t> registers,
        byte_view buf,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        unwrap(try_write_registers(registers, buf, timeout));
    }

    /**
     * @brief Writes literal bytes to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param data      Bytes to write to each register, written as a braced list.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if a register in @p registers exceeds
     *         0xFF on a device using one-byte register addresses (nothing is sent), or on error.
     *
     * @code
     * pwm.write_registers({0x06, 0x0A, 0x0E}, {0x00, 0x00, 0x00, 0x10});
     * @endcode
     */
    void write_registers(
        std::initializer_list<uint16_t> registers,
        std::initializer_list<uint8_t> data
    ) {
        unwrap(try_write_registers(registers, data));
    }

    /**
     * @brief Writes literal bytes to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param data      Bytes to write to each register, written as a braced list.
     * @param timeout   Maximum time to wait for the bus and for all of the writes.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if a register in @p registers exceeds
     *         0xFF on a device using one-byte register addresses (nothing is sent), or on error.
     */
    template<typename Rep, typename Period>
    void write_registers(
        std::initializer_list<uint16_t> registers,
        std::initializer_list<uint8_t> data,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        unwrap(try_write_registers(registers, data, timeout));
    }
#endif

    /**
     * @brief Writes data to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param buf       Data to write to each register.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg A register in @p registers exceeds 0xFF on a device using
     *         one-byte register addresses. Nothing is sent.
     */
    [[nodiscard]] result<void>
    try_write_registers(std::span<const uint16_t> registers, byte_view buf) {
        return try_write_registers(registers, buf, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Writes data to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param buf       Data to write to each register.
     * @param timeout   Maximum time to wait for the bus and for all of the writes.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg A register in @p registers exceeds 0xFF on a device using
     *         one-byte register addresses. Nothing is sent.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_write_registers(
        std::span<const uint16_t> registers,
        byte_view buf,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return _try_write_registers(registers, buf, idfxx::detail::deadline_after(timeout));
    }

    /**
     * @brief Writes literal bytes to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param data      Bytes to write to each register, written as a braced list.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg A register in @p registers exceeds 0xFF on a device using
     *         one-byte register addresses. Nothing is sent.
     */
    [[nodiscard]] result<void>
    try_write_registers(std::span<const uint16_t> registers, std::initializer_list<uint8_t> data) {
        return try_write_registers(registers, data, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Writes literal bytes to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param data      Bytes to write to each register, written as a braced list.
     * @param timeout   Maximum time to wait for the bus and for all of the writes.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg A register in @p registers exceeds 0xFF on a device using
     *         one-byte register addresses. Nothing is sent.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_write_registers(
        std::span<const uint16_t> registers,
        std::initializer_list<uint8_t> data,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return try_write_registers(registers, byte_view{data.begin(), data.size()}, timeout);
    }

    // C++23: std::span cannot be constructed from a braced initializer list until C++26 (P2447).
    // Remove the initializer_list register overloads when C++26 becomes the minimum standard.

    /**
     * @brief Writes data to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param buf       Data to write to each register.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg A register in @p registers exceeds 0xFF on a device using
     *         one-byte register addresses. Nothing is sent.
     */
    [[nodiscard]] result<void>
    try_write_registers(std::initializer_list<uint16_t> registers, byte_view buf) {
        return try_write_registers(registers, buf, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Writes data to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param buf       Data to write to each register.
     * @param timeout   Maximum time to wait for the bus and for all of the writes.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg A register in @p registers exceeds 0xFF on a device using
     *         one-byte register addresses. Nothing is sent.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_write_registers(
        std::initializer_list<uint16_t> registers,
        byte_view buf,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return try_write_registers(
            std::span<const uint16_t>{registers.begin(), registers.size()}, buf, timeout
        );
    }

    /**
     * @brief Writes literal bytes to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param data      Bytes to write to each register, written as a braced list.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg A register in @p registers exceeds 0xFF on a device using
     *         one-byte register addresses. Nothing is sent.
     */
    [[nodiscard]] result<void> try_write_registers(
        std::initializer_list<uint16_t> registers,
        std::initializer_list<uint8_t> data
    ) {
        return try_write_registers(registers, data, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Writes literal bytes to multiple registers.
     *
     * Each register is written as a separate transaction, one immediately after the other. For
     * devices that need a write-cycle wait between writes (e.g. EEPROMs), call write_register()
     * once per register.
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param registers Register addresses, each sent in the size set by config::register_address.
     * @param data      Bytes to write to each register, written as a braced list.
     * @param timeout   Maximum time to wait for the bus and for all of the writes.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg A register in @p registers exceeds 0xFF on a device using
     *         one-byte register addresses. Nothing is sent.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_write_registers(
        std::initializer_list<uint16_t> registers,
        std::initializer_list<uint8_t> data,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return try_write_registers(
            std::span<const uint16_t>{registers.begin(), registers.size()},
            byte_view{data.begin(), data.size()},
            timeout
        );
    }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Reads data from a register, filling a buffer.
     *
     * Always reads exactly `buf.size()` bytes, filling the whole buffer. The register address and
     * the read are sent as one transaction with a repeated START. For devices that need a gap
     * between them, use transmit() then receive().
     *
     * @param reg Register address, sent in the size set by config::register_address.
     * @param buf Buffer for received data.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, receive buffers
     *       must reside in internal RAM (not PSRAM). Otherwise the call fails with
     *       `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses, or if @p buf is empty (nothing is sent), or on
     *         error.
     *
     * @code
     * std::vector<uint8_t> page(32);
     * eeprom.read_register(0x1000, page);
     * @endcode
     */
    void read_register(uint16_t reg, byte_span buf) { unwrap(try_read_register(reg, buf)); }

    /**
     * @brief Reads data from a register, filling a buffer.
     *
     * Always reads exactly `buf.size()` bytes, filling the whole buffer. The register address and
     * the read are sent as one transaction with a repeated START. For devices that need a gap
     * between them, use transmit() then receive().
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param buf     Buffer for received data.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, receive buffers
     *       must reside in internal RAM (not PSRAM). Otherwise the call fails with
     *       `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses, or if @p buf is empty (nothing is sent), or on
     *         error.
     */
    template<typename Rep, typename Period>
    void
    read_register(uint16_t reg, byte_span buf, const std::chrono::duration<Rep, Period>& timeout) {
        unwrap(try_read_register(reg, buf, timeout));
    }

    /**
     * @brief Reads a fixed number of bytes from a register.
     *
     * The register address and the read are sent as one transaction with a repeated START.
     * For devices that need a gap between them, use transmit() then receive().
     *
     * @tparam N Number of bytes to read. Must be at least 1.
     *
     * @param reg Register address, sent in the size set by config::register_address.
     *
     * @return The bytes read.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the bytes are received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     *
     * @code
     * // Accelerometer X, Y and Z, two bytes each
     * auto xyz = sensor.read_register<6>(0x28);
     * @endcode
     */
    template<size_t N>
        requires(N > 0)
    [[nodiscard]] std::array<uint8_t, N> read_register(uint16_t reg) {
        return unwrap(try_read_register<N>(reg));
    }

    /**
     * @brief Reads a fixed number of bytes from a register.
     *
     * The register address and the read are sent as one transaction with a repeated START.
     * For devices that need a gap between them, use transmit() then receive().
     *
     * @tparam N Number of bytes to read. Must be at least 1.
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return The bytes read.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the bytes are received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     */
    template<size_t N, typename Rep, typename Period>
        requires(N > 0)
    [[nodiscard]] std::array<uint8_t, N>
    read_register(uint16_t reg, const std::chrono::duration<Rep, Period>& timeout) {
        return unwrap(try_read_register<N>(reg, timeout));
    }

    /**
     * @brief Reads a single byte from a register.
     *
     * The register address and the read are sent as one transaction with a repeated START.
     * For devices that need a gap between them, use transmit() then receive().
     *
     * @param reg Register address, sent in the size set by config::register_address.
     *
     * @return The byte read.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the value is received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     */
    [[nodiscard]] uint8_t read_register(uint16_t reg) { return unwrap(try_read_register(reg)); }

    /**
     * @brief Reads a single byte from a register.
     *
     * The register address and the read are sent as one transaction with a repeated START.
     * For devices that need a gap between them, use transmit() then receive().
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return The byte read.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the value is received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] uint8_t
    read_register(uint16_t reg, const std::chrono::duration<Rep, Period>& timeout) {
        return unwrap(try_read_register(reg, timeout));
    }

    /**
     * @brief Reads a multi-byte integer value from a register.
     *
     * Reads sizeof(T) bytes and assembles them in the given byte order. The register address and
     * the read are sent as one transaction with a repeated START. For devices that need a gap
     * between them, use transmit() then receive().
     *
     * @tparam T Unsigned integer type of the value, such as uint16_t or uint32_t. bool and the
     *           character types are not accepted.
     *
     * @param reg   Register address, sent in the size set by config::register_address.
     * @param order Byte order that the device sends: std::endian::big (most significant byte
     *              first) or std::endian::little.
     *
     * @return The value read.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the value is received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     *
     * @code
     * // A 16-bit configuration register sent most significant byte first
     * uint16_t config = sensor.read_register<uint16_t>(0x01, std::endian::big);
     * @endcode
     */
    template<detail::register_value T>
    [[nodiscard]] T read_register(uint16_t reg, std::endian order) {
        return unwrap(try_read_register<T>(reg, order));
    }

    /**
     * @brief Reads a multi-byte integer value from a register.
     *
     * Reads sizeof(T) bytes and assembles them in the given byte order. The register address and
     * the read are sent as one transaction with a repeated START. For devices that need a gap
     * between them, use transmit() then receive().
     *
     * @tparam T Unsigned integer type of the value, such as uint16_t or uint32_t. bool and the
     *           character types are not accepted.
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param order   Byte order that the device sends: std::endian::big (most significant byte
     *                first) or std::endian::little.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return The value read.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the value is received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p reg exceeds 0xFF on a device
     *         using one-byte register addresses (nothing is sent), or on error.
     *
     * @code
     * using namespace std::chrono_literals;
     *
     * uint32_t counter = sensor.read_register<uint32_t>(0x10, std::endian::little, 100ms);
     * @endcode
     */
    template<detail::register_value T, typename Rep, typename Period>
    [[nodiscard]] T read_register(
        uint16_t reg,
        std::endian order,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return unwrap(try_read_register<T>(reg, order, timeout));
    }
#endif

    /**
     * @brief Reads data from a register, filling a buffer.
     *
     * Always reads exactly `buf.size()` bytes, filling the whole buffer. The register address and
     * the read are sent as one transaction with a repeated START. For devices that need a gap
     * between them, use transmit() then receive().
     *
     * @param reg Register address, sent in the size set by config::register_address.
     * @param buf Buffer for received data.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses, or @p buf is empty. Nothing is sent.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, receive buffers
     *       must reside in internal RAM (not PSRAM). Otherwise the call fails with
     *       `idfxx::errc::invalid_arg`.
     */
    [[nodiscard]] result<void> try_read_register(uint16_t reg, byte_span buf) {
        return try_read_register(reg, buf, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Reads data from a register, filling a buffer.
     *
     * Always reads exactly `buf.size()` bytes, filling the whole buffer. The register address and
     * the read are sent as one transaction with a repeated START. For devices that need a gap
     * between them, use transmit() then receive().
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param buf     Buffer for received data.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses, or @p buf is empty. Nothing is sent.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, receive buffers
     *       must reside in internal RAM (not PSRAM). Otherwise the call fails with
     *       `idfxx::errc::invalid_arg`.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_read_register(
        uint16_t reg,
        byte_span buf,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return _try_read_register(reg, buf, idfxx::detail::deadline_after(timeout));
    }

    /**
     * @brief Reads a fixed number of bytes from a register.
     *
     * The register address and the read are sent as one transaction with a repeated START.
     * For devices that need a gap between them, use transmit() then receive().
     *
     * @tparam N Number of bytes to read. Must be at least 1.
     *
     * @param reg Register address, sent in the size set by config::register_address.
     *
     * @return The bytes read, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the bytes are received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     */
    template<size_t N>
        requires(N > 0)
    [[nodiscard]] result<std::array<uint8_t, N>> try_read_register(uint16_t reg) {
        return try_read_register<N>(reg, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Reads a fixed number of bytes from a register.
     *
     * The register address and the read are sent as one transaction with a repeated START.
     * For devices that need a gap between them, use transmit() then receive().
     *
     * @tparam N Number of bytes to read. Must be at least 1.
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return The bytes read, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the bytes are received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     */
    template<size_t N, typename Rep, typename Period>
        requires(N > 0)
    [[nodiscard]] result<std::array<uint8_t, N>>
    try_read_register(uint16_t reg, const std::chrono::duration<Rep, Period>& timeout) {
        std::array<uint8_t, N> buf{};
        return _try_read_register(reg, buf, idfxx::detail::deadline_after(timeout))
            .transform([&]() { return buf; });
    }

    /**
     * @brief Reads a single byte from a register.
     *
     * The register address and the read are sent as one transaction with a repeated START.
     * For devices that need a gap between them, use transmit() then receive().
     *
     * @param reg Register address, sent in the size set by config::register_address.
     *
     * @return The byte read, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the value is received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     */
    [[nodiscard]] result<uint8_t> try_read_register(uint16_t reg) {
        return try_read_register(reg, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Reads a single byte from a register.
     *
     * The register address and the read are sent as one transaction with a repeated START.
     * For devices that need a gap between them, use transmit() then receive().
     *
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return The byte read, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the value is received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<uint8_t>
    try_read_register(uint16_t reg, const std::chrono::duration<Rep, Period>& timeout) {
        return try_read_register<1>(reg, timeout).transform([](const auto& buf) { return buf[0]; });
    }

    /**
     * @brief Reads a multi-byte integer value from a register.
     *
     * Reads sizeof(T) bytes and assembles them in the given byte order. The register address and
     * the read are sent as one transaction with a repeated START. For devices that need a gap
     * between them, use transmit() then receive().
     *
     * @tparam T Unsigned integer type of the value, such as uint16_t or uint32_t. bool and the
     *           character types are not accepted.
     *
     * @param reg   Register address, sent in the size set by config::register_address.
     * @param order Byte order that the device sends: std::endian::big (most significant byte
     *              first) or std::endian::little.
     *
     * @return The value read, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the value is received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     */
    template<detail::register_value T>
    [[nodiscard]] result<T> try_read_register(uint16_t reg, std::endian order) {
        return try_read_register<T>(reg, order, DEFAULT_TIMEOUT);
    }

    /**
     * @brief Reads a multi-byte integer value from a register.
     *
     * Reads sizeof(T) bytes and assembles them in the given byte order. The register address and
     * the read are sent as one transaction with a repeated START. For devices that need a gap
     * between them, use transmit() then receive().
     *
     * @tparam T Unsigned integer type of the value, such as uint16_t or uint32_t. bool and the
     *           character types are not accepted.
     * @tparam Rep Duration arithmetic type.
     * @tparam Period Duration period type.
     *
     * @param reg     Register address, sent in the size set by config::register_address.
     * @param order   Byte order that the device sends: std::endian::big (most significant byte
     *                first) or std::endian::little.
     * @param timeout Maximum time to wait for the bus and for the transfer.
     *
     * @return The value read, or an error.
     * @retval idfxx::errc::invalid_arg @p reg exceeds 0xFF on a device using one-byte register
     *         addresses. Nothing is sent.
     *
     * @note With ESP-IDF 6.1 or later and CONFIG_I2C_ISR_IRAM_SAFE enabled, the value is received
     *       into a buffer on the calling task's stack. The stack must reside in internal RAM (not
     *       PSRAM). Otherwise the call fails with `idfxx::errc::invalid_arg`.
     */
    template<detail::register_value T, typename Rep, typename Period>
    [[nodiscard]] result<T> try_read_register(
        uint16_t reg,
        std::endian order,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return try_read_register<sizeof(T)>(reg, timeout).transform([order](const auto& buf) -> T {
            return detail::decode_register_value<T>(buf, order);
        });
    }

private:
    explicit master_device(
        master_bus* bus,
        i2c_master_dev_handle_t handle,
        uint16_t address,
        bool addr_10bit,
        register_address_size register_address,
        quanta::frequency::hertz scl_speed
    );

    void _delete() noexcept;

    [[nodiscard]] result<void> _map_xfer_error(esp_err_t err, const char* op) const;

    [[nodiscard]] std::unique_lock<master_bus::bus_mutex>
    _lock_bus(std::chrono::steady_clock::time_point deadline) const;

    // The bus lock of a transfer, and the timeout in milliseconds that the driver gets.
    struct xfer;

    // Takes the bus lock for a transfer that must end by the deadline. Fails with errc::timeout if
    // the bus is not acquired in time, or if the deadline passes before the transfer can start.
    [[nodiscard]] result<xfer> _begin_xfer(std::chrono::steady_clock::time_point deadline) const;

    [[nodiscard]] result<void>
    _try_transmit(byte_view data, std::chrono::steady_clock::time_point deadline);
    [[nodiscard]] result<void> _try_multi_buffer_transmit(
        std::span<const byte_view> buffers,
        std::chrono::steady_clock::time_point deadline
    );
    [[nodiscard]] result<void>
    _try_change_address(uint16_t new_address, std::chrono::steady_clock::time_point deadline);
    [[nodiscard]] result<void> _try_execute_operations(
        std::span<const operation> ops,
        std::chrono::steady_clock::time_point deadline
    );
    [[nodiscard]] result<void>
    _try_receive(byte_span buf, std::chrono::steady_clock::time_point deadline);

    [[nodiscard]] result<void> _try_write_register(
        uint16_t reg,
        byte_view buf,
        std::chrono::steady_clock::time_point deadline
    );
    [[nodiscard]] result<void> _try_write_registers(
        std::span<const uint16_t> registers,
        byte_view buf,
        std::chrono::steady_clock::time_point deadline
    );
    [[nodiscard]] result<void>
    _try_read_register(uint16_t reg, byte_span buf, std::chrono::steady_clock::time_point deadline);

    master_bus* _bus = nullptr;
    i2c_master_dev_handle_t _handle = nullptr;
    uint16_t _address = 0;
    bool _addr_10bit = false;
    register_address_size _register_address = register_address_size::one_byte;
    quanta::frequency::hertz _scl_speed{};
};

} // namespace idfxx::i2c

/** @} */ // end of idfxx_i2c

namespace idfxx {

/**
 * @headerfile <idfxx/i2c/master>
 * @brief Returns a string representation of an I2C port.
 *
 * @param p The port identifier to convert.
 * @return "I2C0", "I2C1" (when available), "LP_I2C0" (when available), or "unknown(N)" for
 * unrecognized values.
 */
[[nodiscard]] inline std::string to_string(i2c::port p) {
    switch (p) {
    case i2c::port::i2c0:
        return "I2C0";
#if SOC_HP_I2C_NUM >= 2
    case i2c::port::i2c1:
        return "I2C1";
#endif
#if SOC_LP_I2C_NUM >= 1
    case i2c::port::lp_i2c0:
        return "LP_I2C0";
#endif
    default:
        return "unknown(" + std::to_string(static_cast<int>(p)) + ")";
    }
}

} // namespace idfxx

#ifdef CONFIG_IDFXX_STD_FORMAT
/** @cond INTERNAL */
#include <algorithm>
#include <format>
namespace std {
template<>
struct formatter<idfxx::i2c::port> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::i2c::port p, FormatContext& ctx) const {
        auto s = idfxx::to_string(p);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
} // namespace std
/** @endcond */
#endif // CONFIG_IDFXX_STD_FORMAT

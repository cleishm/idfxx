// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/spi/master>
 * @file master.hpp
 * @brief SPI master bus and device classes.
 *
 * @defgroup idfxx_spi SPI Component
 * @brief Type-safe SPI master bus and device driver for ESP32.
 *
 * Provides SPI bus lifecycle management with support for DMA transfers,
 * along with blocking, polling, and asynchronous queue-based transaction
 * APIs for communicating with devices on the bus.
 *
 * Depends on @ref idfxx_core for error handling and @ref idfxx_gpio for pin configuration.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/byte_view>
#include <idfxx/chrono>
#include <idfxx/cpu>
#include <idfxx/error>
#include <idfxx/flags>
#include <idfxx/future>
#include <idfxx/gpio>
#include <idfxx/intr_alloc>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <driver/spi_master.h>
#include <esp_idf_version.h>
#include <initializer_list>
#include <memory>
#include <optional>
#include <quanta/frequency>
#include <string>

/**
 * @headerfile <idfxx/spi/master>
 * @brief SPI driver classes.
 */
namespace idfxx::spi {

/**
 * @headerfile <idfxx/spi/master>
 * @brief General purpose SPI Host Controller ID.
 */
enum class host_device : int {
    spi1 = SPI1_HOST, ///< SPI1
    spi2 = SPI2_HOST, ///< SPI2
#if SOC_SPI_PERIPH_NUM > 2
    spi3 = SPI3_HOST, ///< SPI3
#endif
};

/**
 * @headerfile <idfxx/spi/master>
 * @brief SPI DMA channel selection.
 */
enum class dma_chan : int {
    disabled = SPI_DMA_DISABLED, ///< No DMA
#if CONFIG_IDF_TARGET_ESP32
    ch_1 = SPI_DMA_CH1, ///< Use DMA channel 1
    ch_2 = SPI_DMA_CH2, ///< Use DMA channel 2
#endif
    ch_auto = SPI_DMA_CH_AUTO, ///< Auto select DMA channel
};

/**
 * @headerfile <idfxx/spi/master>
 * @brief SPI bus capability and configuration flags.
 *
 * These flags serve two purposes:
 * - When passed to bus initialization, they specify required bus capabilities
 *   that the driver will verify (e.g., requiring certain pins to be present).
 * - After initialization, they indicate the actual capabilities of the bus.
 */
enum class bus_flags : uint32_t {
    /// Bus supports slave mode
    slave = SPICOMMON_BUSFLAG_SLAVE,
    /// Bus supports master mode
    master = SPICOMMON_BUSFLAG_MASTER,
    /// Bus uses IOMUX pins
    iomux_pins = SPICOMMON_BUSFLAG_IOMUX_PINS,
    /// Check that the SCLK pin exists. After initialization, indicates that the CLK line is
    /// initialized.
    sclk = SPICOMMON_BUSFLAG_SCLK,
    /// Check that the MISO pin exists. After initialization, indicates that the MISO line is
    /// initialized.
    miso = SPICOMMON_BUSFLAG_MISO,
    /// Check that the MOSI pin exists. After initialization, indicates that the MOSI line is
    /// initialized.
    mosi = SPICOMMON_BUSFLAG_MOSI,
    /// Check that the MOSI and MISO pins can output. After initialization, indicates that the bus
    /// can work in DIO mode.
    dual = SPICOMMON_BUSFLAG_DUAL,
    /// Check that the WP and HD pins exist. After initialization, indicates that the WP and HD
    /// pins are initialized.
    wphd = SPICOMMON_BUSFLAG_WPHD,
    /// Check that the MOSI/MISO/WP/HD pins exist and can output. After initialization, indicates
    /// that the bus can work in QIO mode.
    quad = SPICOMMON_BUSFLAG_QUAD,
    /// Check that the IO4~IO7 pins exist. After initialization, indicates that the IO4~IO7 pins
    /// are initialized.
    io4_io7 = SPICOMMON_BUSFLAG_IO4_IO7,
    /// Check that the MOSI/MISO/WP/HD/SPIIO4/SPIIO5/SPIIO6/SPIIO7 pins exist and can output. After
    /// initialization, indicates that the bus can work in octal mode.
    octal = SPICOMMON_BUSFLAG_OCTAL,
    /// Bus uses native pins
    native_pins = SPICOMMON_BUSFLAG_NATIVE_PINS,
    /// Allow the peripheral to be powered down during light sleep and restored automatically
    /// afterward.
    slp_allow_pd = SPICOMMON_BUSFLAG_SLP_ALLOW_PD,
};

/**
 * @headerfile <idfxx/spi/master>
 * @brief SPI device capability and configuration flags.
 *
 * These flags control the behavior of an SPI device, such as bit ordering,
 * CS polarity, and duplex mode.
 */
enum class device_flags : uint32_t {
    /// Transmit command/address/data LSB first.
    txbit_lsbfirst = SPI_DEVICE_TXBIT_LSBFIRST,
    /// Receive data LSB first.
    rxbit_lsbfirst = SPI_DEVICE_RXBIT_LSBFIRST,
    /// Transmit and receive LSB first.
    bit_lsbfirst = SPI_DEVICE_BIT_LSBFIRST,
    /// Use MOSI for both sending and receiving.
    three_wire = SPI_DEVICE_3WIRE,
    /// CS is active high during a transaction.
    positive_cs = SPI_DEVICE_POSITIVE_CS,
    /// Transmit data before receiving, not simultaneously.
    halfduplex = SPI_DEVICE_HALFDUPLEX,
    /// Output clock on CS line while CS is active.
    clk_as_cs = SPI_DEVICE_CLK_AS_CS,
    /// Disable automatic dummy bit insertion.
    no_dummy = SPI_DEVICE_NO_DUMMY,
    /// Use double data rate clocking.
    ddrclk = SPI_DEVICE_DDRCLK,
    /// Don't return descriptor on completion (use post_cb).
    no_return_result = SPI_DEVICE_NO_RETURN_RESULT,
};

/**
 * @headerfile <idfxx/spi/master>
 * @brief SPI transaction flags.
 *
 * Per-transaction flags that control data transfer mode, variable-length
 * command/address/dummy phases, and DMA buffer behavior.
 */
enum class trans_flags : uint32_t {
    /// Transmit/receive data in 2-bit mode.
    mode_dio = SPI_TRANS_MODE_DIO,
    /// Transmit/receive data in 4-bit mode.
    mode_qio = SPI_TRANS_MODE_QIO,
    /// Transmit/receive data in 8-bit mode.
    mode_oct = SPI_TRANS_MODE_OCT,
    /// Use multi-line mode for address phase.
    multiline_addr = SPI_TRANS_MULTILINE_ADDR,
    /// Use multi-line mode for command phase.
    multiline_cmd = SPI_TRANS_MULTILINE_CMD,
    /// Use per-transaction command_bits length.
    variable_cmd = SPI_TRANS_VARIABLE_CMD,
    /// Use per-transaction address_bits length.
    variable_addr = SPI_TRANS_VARIABLE_ADDR,
    /// Use per-transaction dummy_bits length.
    variable_dummy = SPI_TRANS_VARIABLE_DUMMY,
    /// Keep CS active after data transfer, so the next transaction continues the same CS cycle.
    /// The device must be locked (see master_device::lock()) across both transactions.
    cs_keep_active = SPI_TRANS_CS_KEEP_ACTIVE,
    /// Disable automatic DMA buffer re-alignment.
    dma_buffer_align_manual = SPI_TRANS_DMA_BUFFER_ALIGN_MANUAL,
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    /// Use PSRAM for DMA buffer directly. Requires ESP-IDF 6.0+.
    dma_use_psram = SPI_TRANS_DMA_USE_PSRAM,
#endif
};

} // namespace idfxx::spi

template<>
inline constexpr bool idfxx::enable_flags_operators<idfxx::spi::bus_flags> = true;

template<>
inline constexpr bool idfxx::enable_flags_operators<idfxx::spi::device_flags> = true;

template<>
inline constexpr bool idfxx::enable_flags_operators<idfxx::spi::trans_flags> = true;

namespace idfxx::spi {

/**
 * @headerfile <idfxx/spi/master>
 * @brief SPI transaction descriptor for full-control transactions.
 *
 * All length fields are in **bits**.
 *
 * A @c transaction is a value type: it can be freely copied, moved, and
 * stored in containers (e.g. @c std::vector). When passed to the async
 * queue API, the @c transaction value itself may be dropped or reused
 * once queue_trans() returns. Only the buffers referenced by
 * @c tx_buffer / @c rx_buffer must remain valid until the returned
 * @ref idfxx::future "future" signals completion.
 *
 * @note For simple byte-oriented transfers, prefer the simple API methods
 * (transmit/receive/transfer) which handle bit-length conversion automatically.
 */
struct transaction {
    /// Per-transaction flags.
    idfxx::flags<trans_flags> flags = {};
    /// Command data (length set by device config or variable_cmd).
    uint16_t cmd = 0;
    /// Address data (length set by device config or variable_addr).
    uint64_t addr = 0;
    /// Transmit buffer, or empty for no MOSI phase.
    idfxx::byte_view tx_buffer = {};
    /// Receive buffer, or empty for no MISO phase.
    idfxx::byte_span rx_buffer = {};
    /// Data length in bits, or std::nullopt to derive it from the buffers. The derived length is
    /// 8 × `tx_buffer.size()` bits. With no @c tx_buffer, it is 8 × `rx_buffer.size()` bits on a
    /// full-duplex device (a receive-only transfer) and 0 on a half-duplex device (no MOSI phase).
    /// On a half-duplex device the data length is the length of the MOSI phase only. An explicit
    /// value must not exceed 8 × `tx_buffer.size()` bits (when @c tx_buffer is set). It may be
    /// less, including lengths that are not a whole number of bytes.
    std::optional<size_t> length = std::nullopt;
    /// Receive length in bits, or std::nullopt to derive it. On a full-duplex device, the derived
    /// value is the data length, and an explicit 0 is rejected with `errc::invalid_arg`. On a
    /// half-duplex device, the receive length is the length of the MISO phase. The derived value
    /// is then 8 × `rx_buffer.size()` bits, or 0 (no MISO phase) without an @c rx_buffer. An
    /// explicit 0 also means no MISO phase. Must not exceed 8 × `rx_buffer.size()` bits (when
    /// @c rx_buffer is set).
    std::optional<size_t> rx_length = std::nullopt;
    /// Override clock speed for this transaction (0 = no override).
    quanta::frequency::hertz override_freq{0};
    /// Command length for variable_cmd flag.
    uint8_t command_bits = 0;
    /// Address length for variable_addr flag.
    uint8_t address_bits = 0;
    /// Dummy length for variable_dummy flag.
    uint8_t dummy_bits = 0;
};

class master_device;

/**
 * @headerfile <idfxx/spi/master>
 * @brief SPI bus configuration.
 *
 * @note For most SPI configurations, you should set mosi, miso, and sclk.
 * All pins default to gpio::nc() (not connected).
 *
 * @par Example:
 * @code
 * bus_config cfg{
 *     .mosi = gpio_18,
 *     .miso = gpio_19,
 *     .sclk = gpio_5,
 * };
 * @endcode
 */
struct bus_config {
    union {
        idfxx::gpio mosi = gpio::nc(); ///< GPIO pin for Master Out Slave In (=spi_d) signal.
        idfxx::gpio data0;             ///< GPIO pin for spi data0 signal in quad/octal mode.
    };
    union {
        idfxx::gpio miso = gpio::nc(); ///< GPIO pin for Master In Slave Out (=spi_q) signal.
        idfxx::gpio data1;             ///< GPIO pin for spi data1 signal in quad/octal mode.
    };
    /// GPIO pin for SPI Clock signal.
    idfxx::gpio sclk = gpio::nc();
    union {
        /// GPIO pin for WP (Write Protect) signal, or gpio::nc() if not used.
        idfxx::gpio quadwp = gpio::nc();
        /// GPIO pin for spi data2 signal in quad/octal mode, or gpio::nc() if not used.
        idfxx::gpio data2;
    };
    union {
        /// GPIO pin for HD (Hold) signal, or gpio::nc() if not used.
        idfxx::gpio quadhd = gpio::nc();
        /// GPIO pin for spi data3 signal in quad/octal mode, or gpio::nc() if not used.
        idfxx::gpio data3;
    };
    /// GPIO pin for spi data4 signal in octal mode, or gpio::nc() if not used.
    idfxx::gpio data4 = gpio::nc();
    /// GPIO pin for spi data5 signal in octal mode, or gpio::nc() if not used.
    idfxx::gpio data5 = gpio::nc();
    /// GPIO pin for spi data6 signal in octal mode, or gpio::nc() if not used.
    idfxx::gpio data6 = gpio::nc();
    /// GPIO pin for spi data7 signal in octal mode, or gpio::nc() if not used.
    idfxx::gpio data7 = gpio::nc();

    /// Data pin output level while no transaction is active.
    gpio::level data_idle_level = gpio::level::low;
    /// Maximum transfer size, in bytes (DMA only), or std::nullopt to let the driver choose. Larger
    /// values allocate more DMA descriptors. An explicit value of 0, or one larger than `INT_MAX`,
    /// is rejected with `errc::invalid_arg` when the bus is created. Ignored when DMA is disabled.
    /// The effective limit is then `SOC_SPI_MAXIMUM_BUFFER_SIZE`.
    std::optional<size_t> max_transfer_sz = std::nullopt;

    /// Bus capabilities for the driver to check.
    idfxx::flags<bus_flags> flags = {};

    /// Select cpu core to register SPI ISR.
    std::optional<idfxx::core_id> isr_cpu_id = std::nullopt;

    /// Interrupt priority levels to accept. Only the standard-priority levels (level 1, 2 and 3)
    /// are allowed. The driver rejects level 4, 5, 6 and `nmi` with `errc::invalid_arg`.
    idfxx::intr_levels intr_levels = {};

    /// Behavioral interrupt flags. `intr_flag::shared`, `intr_flag::edge` and `intr_flag::disabled`
    /// are not allowed and are rejected by the driver with `errc::invalid_arg`. `intr_flag::iram`
    /// is only allowed when `CONFIG_SPI_MASTER_ISR_IN_IRAM` is enabled. Otherwise it is rejected
    /// with `errc::invalid_arg`. When it is set, all callbacks must be placed in IRAM.
    idfxx::flags<idfxx::intr_flag> intr_flags = {};

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0) || defined(__DOXYGEN__)
    /// DMA burst size, in bytes, or std::nullopt to let the driver choose. When set, it must be one
    /// of the burst sizes supported by the chip's DMA controller. Otherwise bus creation fails with
    /// `errc::invalid_arg`. Only used when DMA is enabled, and ignored on chips whose DMA burst
    /// size is not configurable.
    /// @note Only available with ESP-IDF 6.1 or later.
    std::optional<uint32_t> dma_burst_size = std::nullopt;
#endif
};

/**
 * @headerfile <idfxx/spi/master>
 * @brief A SPI master bus.
 *
 * Represents a SPI bus operating in master mode. This type is non-copyable
 * and move-only. A moved-from
 * object must not be used: any operation other than destruction or
 * assignment is undefined behavior.
 */
class master_bus {
public:
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Constructs a new SPI master bus.
     *
     * @param host     SPI host device (e.g., SPI2_HOST).
     * @param dma_chan DMA channel, or idfxx::spi::dma_chan::disabled.
     * @param cfg      Bus configuration.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure. In particular, `errc::invalid_arg` if the driver
     * rejects `cfg.intr_flags` or `cfg.intr_levels` (see ::idfxx::spi::bus_config).
     */
    [[nodiscard]] explicit master_bus(
        enum host_device host,
        enum dma_chan dma_chan,
        struct bus_config cfg
    );
#endif

    /**
     * @brief Creates a new SPI master bus.
     *
     * @param host     SPI host device (e.g., SPI2_HOST).
     * @param dma_chan DMA channel, or idfxx::spi::dma_chan::disabled.
     * @param cfg      Bus configuration.
     *
     * @return The new bus, or an error.
     * @retval errc::invalid_arg The driver rejected the configuration, including interrupt flags or
     * levels that are not allowed (see `bus_config::intr_flags` and `bus_config::intr_levels`).
     */
    [[nodiscard]] static result<master_bus>
    make(enum host_device host, enum dma_chan dma_chan, struct bus_config cfg);

    ~master_bus();

    master_bus(const master_bus&) = delete;
    master_bus& operator=(const master_bus&) = delete;

    /** @brief Move constructor. Transfers bus ownership. */
    master_bus(master_bus&& other) noexcept;

    /** @brief Move assignment. Transfers bus ownership. */
    master_bus& operator=(master_bus&& other) noexcept;

    /** @brief Returns the host device ID that the bus is using. */
    [[nodiscard]] enum host_device host() const { return _host; }

    /**
     * @brief Returns the maximum transaction length for this bus.
     *
     * The value is fixed when the bus is created and does not depend on whether
     * any devices are attached. With DMA, it is the transfer size that the bus
     * was created for, capped at the hardware's maximum transaction length. That
     * transfer size is `bus_config::max_transfer_sz` rounded up to whole DMA
     * descriptors, or the driver default when it is unset. Without DMA, it is the
     * size of the hardware FIFO (`SOC_SPI_MAXIMUM_BUFFER_SIZE`, 64 bytes on most
     * chips).
     *
     * @return Maximum transaction length in bytes.
     */
    [[nodiscard]] size_t max_transaction_length() const;

private:
    explicit master_bus(enum host_device host);

    enum host_device _host;
    bool _initialized = true;
};

/**
 * @headerfile <idfxx/spi/master>
 * @brief A device on a SPI master bus.
 *
 * Represents a device attached to a SPI bus. Provides byte-oriented
 * transmit/receive helpers, a full-control transaction API, a polling
 * (busy-wait) variant for low-latency transfers, and an asynchronous queue
 * API for overlapping transfers with other work.
 *
 * All transaction APIs are thread-safe and may be called concurrently from
 * multiple tasks. A transaction waits to start while another task holds the
 * device lock or runs a polling transaction on this device. A blocking or
 * queued transaction also waits while config::queue_size transactions are in
 * flight. To keep a multi-transaction sequence atomic, hold the device lock
 * (e.g. via std::lock_guard) across the sequence.
 *
 * If ESP-IDF detects that the DMA transfer of a transaction failed, the call
 * or the future reports errc::invalid_state. This can happen when the DMA
 * controller reads or writes a buffer in PSRAM directly.
 *
 * Satisfies the Lockable named requirement, so it can be used directly with
 * std::lock_guard and similar standard RAII wrappers. Locking provides mutual
 * exclusion between threads sharing this device. While the lock is held, the
 * device also has exclusive access to the underlying bus. The lock is
 * recursive: a thread that already holds the lock may lock the device again.
 *
 * This type is non-copyable and move-only. The caller must ensure the parent
 * master_bus outlives this device. A moved-from
 * object must not be used: any operation other than destruction or
 * assignment is undefined behavior.
 */
class master_device {
public:
    /**
     * @headerfile <idfxx/spi/master>
     * @brief SPI device configuration.
     *
     * @par Example:
     * @code
     * spi::master_device device(bus, {
     *     .mode = 0,
     *     .clock_speed = 1_MHz,
     *     .cs = idfxx::gpio_5,
     *     .queue_size = 3,
     * });
     * @endcode
     */
    struct config {
        /// Default command phase length in bits (0-16).
        uint8_t command_bits = 0;
        /// Default address phase length in bits (0-64).
        uint8_t address_bits = 0;
        /// Dummy bits between address and data phase.
        uint8_t dummy_bits = 0;
        /// SPI mode (0-3): (CPOL, CPHA) pair.
        uint8_t mode = 0;
        /// Duty cycle of the positive clock, in 1/256 increments (128 = 50%), or std::nullopt to
        /// let the driver choose. An explicit value of 0 is rejected with `errc::invalid_arg` when
        /// the device is created.
        std::optional<uint16_t> duty_cycle_pos = std::nullopt;
        /// Number of SPI bit-cycles that CS is active before transmission (half-duplex only).
        uint16_t cs_ena_pretrans = 0;
        /// Number of SPI bit-cycles that CS stays active after transmission.
        uint8_t cs_ena_posttrans = 0;
        /// SPI clock speed in Hz.
        quanta::frequency::hertz clock_speed{0};
        /// Maximum data valid time of slave.
        std::chrono::nanoseconds input_delay{0};
        /// GPIO pin for chip select, or gpio::nc() if not used.
        idfxx::gpio cs = gpio::nc();
        /// Device capability flags.
        idfxx::flags<device_flags> flags = {};
        /// Largest number of blocking and queued transactions in flight at once, at least 1. A
        /// value of 0 is rejected with `errc::invalid_arg` when the device is created.
        uint16_t queue_size = 1;
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a new SPI device on the specified bus.
     *
     * Does not take ownership of @p bus. The caller must ensure that
     * this device does not outlive the bus.
     *
     * @param bus    The parent SPI master bus.
     * @param cfg Device configuration.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure. The error is `errc::invalid_arg` when
     *         `cfg.duty_cycle_pos` or `cfg.queue_size` is 0.
     *
     * @code
     * spi::master_device device(bus, {
     *     .mode = 0,
     *     .clock_speed = 1_MHz,
     *     .cs = idfxx::gpio_5,
     * });
     * @endcode
     */
    [[nodiscard]] explicit master_device(master_bus& bus, const config& cfg);
#endif

    /**
     * @brief Creates a new SPI device on the specified bus.
     *
     * Does not take ownership of @p bus. The caller must ensure that
     * this device does not outlive the bus.
     *
     * @param bus    The parent SPI master bus.
     * @param cfg Device configuration.
     *
     * @return The new master_device, or an error.
     * @retval invalid_arg `cfg.duty_cycle_pos` or `cfg.queue_size` is 0.
     *
     * @code
     * auto device = spi::master_device::make(bus, {
     *     .mode = 0,
     *     .clock_speed = 1_MHz,
     *     .cs = idfxx::gpio_5,
     * });
     * @endcode
     */
    [[nodiscard]] static result<master_device> make(master_bus& bus, const config& cfg);

    /**
     * @brief Destroys the device and removes it from the bus.
     *
     * The destructor waits for queued transactions to complete. If the calling thread holds the
     * device lock, the destructor releases the lock at every recursion level.
     *
     * Destroying the device while another thread holds its lock is undefined behavior.
     */
    ~master_device();

    master_device(const master_device&) = delete;
    master_device& operator=(const master_device&) = delete;
    master_device(master_device&& other) noexcept;
    master_device& operator=(master_device&& other) noexcept;

    // =========================================================================
    // Accessors
    // =========================================================================

    /**
     * @brief Returns the parent bus.
     * @pre The object has not been moved from.
     */
    [[nodiscard]] master_bus& bus() const {
        assert(_bus != nullptr);
        return *_bus;
    }

    /** @brief Returns the underlying ESP-IDF device handle. */
    [[nodiscard]] spi_device_handle_t idf_handle() const { return _handle; }

    /**
     * @brief Returns the actual clock frequency in use.
     *
     * The requested @c config::clock_speed may not always be exactly
     * achievable. This returns the frequency that the hardware is running at,
     * which is the closest achievable one.
     *
     * @return The actual frequency in Hz.
     */
    [[nodiscard]] quanta::frequency::hertz frequency() const;

    // =========================================================================
    // Simple API (byte-oriented, blocking)
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Transmits data to the device.
     *
     * @param tx_data Data to transmit.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * std::array<uint8_t, 4> data = {0x01, 0x02, 0x03, 0x04};
     * device.transmit(data);
     * @endcode
     */
    void transmit(idfxx::byte_view tx_data) { unwrap(try_transmit(tx_data)); }

    /**
     * @brief Transmits literal bytes to the device.
     *
     * @param tx_data Bytes to transmit.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * device.transmit({0x9F});
     * @endcode
     */
    void transmit(std::initializer_list<uint8_t> tx_data) { unwrap(try_transmit(tx_data)); }

    /**
     * @brief Receives data from the device, filling the whole buffer.
     *
     * @param rx_data Buffer to receive into. Every byte of it is written.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * std::array<uint8_t, 16> buf;
     * device.receive(buf);
     * @endcode
     */
    void receive(idfxx::byte_span rx_data) { unwrap(try_receive(rx_data)); }

    /**
     * @brief Receives a fixed number of bytes from the device.
     *
     * @tparam N Number of bytes to receive (at least 1).
     *
     * @return The received bytes.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * auto data = device.receive<4>();
     * @endcode
     */
    template<std::size_t N>
        requires(N > 0)
    [[nodiscard]] std::array<uint8_t, N> receive() {
        return unwrap(try_receive<N>());
    }

    /**
     * @brief Performs a full-duplex transfer.
     *
     * @param tx_data Data to transmit.
     * @param rx_data Buffer for received data (must be same size as tx_data). Every byte of it is
     *                written.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * std::array<uint8_t, 4> tx = {0x01, 0x02, 0x03, 0x04};
     * std::array<uint8_t, 4> rx;
     * device.transfer(tx, rx);
     * @endcode
     */
    void transfer(idfxx::byte_view tx_data, idfxx::byte_span rx_data) {
        unwrap(try_transfer(tx_data, rx_data));
    }

    /**
     * @brief Performs a full-duplex transfer of literal bytes.
     *
     * @param tx_data Bytes to transmit.
     * @param rx_data Buffer for received data (must be same size as tx_data). Every byte of it is
     *                written.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * std::array<uint8_t, 4> rx;
     * device.transfer({0x9F, 0x00, 0x00, 0x00}, rx);
     * @endcode
     */
    void transfer(std::initializer_list<uint8_t> tx_data, idfxx::byte_span rx_data) {
        unwrap(try_transfer(tx_data, rx_data));
    }
#endif

    /**
     * @brief Transmits data to the device.
     *
     * @param tx_data Data to transmit.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_transmit(idfxx::byte_view tx_data);

    /**
     * @brief Transmits literal bytes to the device.
     *
     * @param tx_data Bytes to transmit.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_transmit(std::initializer_list<uint8_t> tx_data) {
        return try_transmit(idfxx::byte_view(tx_data));
    }

    /**
     * @brief Receives data from the device, filling the whole buffer.
     *
     * @param rx_data Buffer to receive into. Every byte of it is written on success.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_receive(idfxx::byte_span rx_data);

    /**
     * @brief Receives a fixed number of bytes from the device.
     *
     * @tparam N Number of bytes to receive (at least 1).
     *
     * @return The received bytes, or an error.
     */
    template<std::size_t N>
        requires(N > 0)
    [[nodiscard]] result<std::array<uint8_t, N>> try_receive() {
        std::array<uint8_t, N> buf{};
        return try_receive(buf).transform([&]() { return buf; });
    }

    /**
     * @brief Performs a full-duplex transfer.
     *
     * @param tx_data Data to transmit.
     * @param rx_data Buffer for received data (must be same size as tx_data). Every byte of it is
     *                written on success.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_transfer(idfxx::byte_view tx_data, idfxx::byte_span rx_data);

    /**
     * @brief Performs a full-duplex transfer of literal bytes.
     *
     * @param tx_data Bytes to transmit.
     * @param rx_data Buffer for received data (must be same size as tx_data). Every byte of it is
     *                written on success.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void>
    try_transfer(std::initializer_list<uint8_t> tx_data, idfxx::byte_span rx_data) {
        return try_transfer(idfxx::byte_view(tx_data), rx_data);
    }

    // =========================================================================
    // Full transaction API (blocking)
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Executes a full-control transaction.
     *
     * @param trans Transaction descriptor (lengths in bits).
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void transmit(const transaction& trans) { unwrap(try_transmit(trans)); }
#endif

    /**
     * @brief Executes a full-control transaction.
     *
     * @param trans Transaction descriptor (lengths in bits).
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_transmit(const transaction& trans);

    // =========================================================================
    // Polling API (busy-wait)
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Transmits data using polling (busy-wait).
     *
     * @param tx_data Data to transmit.
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void polling_transmit(idfxx::byte_view tx_data) { unwrap(try_polling_transmit(tx_data)); }

    /**
     * @brief Transmits literal bytes using polling (busy-wait).
     *
     * @param tx_data Bytes to transmit.
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * device.polling_transmit({0x06});
     * @endcode
     */
    void polling_transmit(std::initializer_list<uint8_t> tx_data) {
        unwrap(try_polling_transmit(tx_data));
    }

    /**
     * @brief Receives data using polling (busy-wait), filling the whole buffer.
     *
     * @param rx_data Buffer to receive into. Every byte of it is written.
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void polling_receive(idfxx::byte_span rx_data) { unwrap(try_polling_receive(rx_data)); }

    /**
     * @brief Receives a fixed number of bytes using polling (busy-wait).
     *
     * @tparam N Number of bytes to receive (at least 1).
     *
     * @return The received bytes.
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * auto status = device.polling_receive<2>();
     * @endcode
     */
    template<std::size_t N>
        requires(N > 0)
    [[nodiscard]] std::array<uint8_t, N> polling_receive() {
        return unwrap(try_polling_receive<N>());
    }

    /**
     * @brief Performs a full-duplex transfer using polling (busy-wait).
     *
     * @param tx_data Data to transmit.
     * @param rx_data Buffer for received data (must be same size as tx_data). Every byte of it is
     *                written.
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void polling_transfer(idfxx::byte_view tx_data, idfxx::byte_span rx_data) {
        unwrap(try_polling_transfer(tx_data, rx_data));
    }

    /**
     * @brief Performs a full-duplex transfer of literal bytes using polling (busy-wait).
     *
     * @param tx_data Bytes to transmit.
     * @param rx_data Buffer for received data (must be same size as tx_data). Every byte of it is
     *                written.
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * std::array<uint8_t, 2> rx;
     * device.polling_transfer({0x05, 0x00}, rx);
     * @endcode
     */
    void polling_transfer(std::initializer_list<uint8_t> tx_data, idfxx::byte_span rx_data) {
        unwrap(try_polling_transfer(tx_data, rx_data));
    }

    /**
     * @brief Executes a full-control transaction using polling (busy-wait).
     *
     * @param trans Transaction descriptor (lengths in bits).
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void polling_transmit(const transaction& trans) { unwrap(try_polling_transmit(trans)); }
#endif

    /**
     * @brief Transmits data using polling (busy-wait).
     *
     * @param tx_data Data to transmit.
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_polling_transmit(idfxx::byte_view tx_data);

    /**
     * @brief Transmits literal bytes using polling (busy-wait).
     *
     * @param tx_data Bytes to transmit.
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_polling_transmit(std::initializer_list<uint8_t> tx_data) {
        return try_polling_transmit(idfxx::byte_view(tx_data));
    }

    /**
     * @brief Receives data using polling (busy-wait), filling the whole buffer.
     *
     * @param rx_data Buffer to receive into. Every byte of it is written on success.
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_polling_receive(idfxx::byte_span rx_data);

    /**
     * @brief Receives a fixed number of bytes using polling (busy-wait).
     *
     * @tparam N Number of bytes to receive (at least 1).
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     *
     * @return The received bytes, or an error.
     */
    template<std::size_t N>
        requires(N > 0)
    [[nodiscard]] result<std::array<uint8_t, N>> try_polling_receive() {
        std::array<uint8_t, N> buf{};
        return try_polling_receive(buf).transform([&]() { return buf; });
    }

    /**
     * @brief Performs a full-duplex transfer using polling (busy-wait).
     *
     * @param tx_data Data to transmit.
     * @param rx_data Buffer for received data (must be same size as tx_data). Every byte of it is
     *                written on success.
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void>
    try_polling_transfer(idfxx::byte_view tx_data, idfxx::byte_span rx_data);

    /**
     * @brief Performs a full-duplex transfer of literal bytes using polling (busy-wait).
     *
     * @param tx_data Bytes to transmit.
     * @param rx_data Buffer for received data (must be same size as tx_data). Every byte of it is
     *                written on success.
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void>
    try_polling_transfer(std::initializer_list<uint8_t> tx_data, idfxx::byte_span rx_data) {
        return try_polling_transfer(idfxx::byte_view(tx_data), rx_data);
    }

    /**
     * @brief Executes a full-control transaction using polling (busy-wait).
     *
     * @param trans Transaction descriptor (lengths in bits).
     *
     * @note Waits while another task starts a transaction on this device or holds
     * its lock. Hold the device lock across multi-transaction sequences that must
     * be atomic.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_polling_transmit(const transaction& trans);

    // =========================================================================
    // Async queue API
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Queues a transaction for asynchronous execution.
     *
     * Submits @p trans to the device and returns a future that signals
     * completion. If the transaction queue is full, the call waits until a
     * transaction finishes. The queue depth is set by @c config::queue_size.
     * The call also waits while another task holds the device lock or runs a
     * polling transaction on this device. The wait has no time limit.
     *
     * @param trans Transaction descriptor.
     *
     * @return A future tracking the queued transaction.
     *
     * @note The @ref transaction value itself may be dropped or reused once
     * this call returns. The buffers that it references must remain valid until
     * the returned future signals completion.
     * @note The parent master_device must outlive every future that it produces.
     * @note Dropping an in-flight future (without waiting) is safe. The
     * transaction still runs, and its place in the queue is free again once it
     * has finished. Its buffers must remain valid until the device is destroyed
     * or a transaction that was queued later on this device signals completion.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] idfxx::future<void> queue_trans(const transaction& trans) {
        return unwrap(try_queue_trans(trans));
    }

    /**
     * @brief Queues a transaction for asynchronous execution with timeout.
     *
     * @tparam Rep     Duration arithmetic type.
     * @tparam Period  Duration period type.
     * @param trans   Transaction descriptor.
     * @param timeout Maximum time to wait until the transaction can start. This
     * covers the wait for space in the transaction queue, and the wait for
     * other tasks to finish a polling transaction or release the device lock.
     *
     * @return A future tracking the queued transaction.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure or timeout.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] idfxx::future<void>
    queue_trans(const transaction& trans, const std::chrono::duration<Rep, Period>& timeout) {
        return unwrap(try_queue_trans(trans, timeout));
    }

#endif

    /**
     * @brief Queues a transaction for asynchronous execution.
     *
     * Submits @p trans to the device and returns a future that signals
     * completion. If the transaction queue is full, the call waits until a
     * transaction finishes. The queue depth is set by @c config::queue_size.
     * The call also waits while another task holds the device lock or runs a
     * polling transaction on this device. The wait has no time limit.
     *
     * @param trans Transaction descriptor.
     *
     * @return A future tracking the queued transaction, or an error.
     *
     * @note The @ref transaction value itself may be dropped or reused once
     * this call returns. The buffers that it references must remain valid until
     * the returned future signals completion.
     * @note The parent master_device must outlive every future that it produces.
     */
    [[nodiscard]] result<idfxx::future<void>> try_queue_trans(const transaction& trans);

    /**
     * @brief Queues a transaction for asynchronous execution with timeout.
     *
     * @tparam Rep     Duration arithmetic type.
     * @tparam Period  Duration period type.
     * @param trans   Transaction descriptor.
     * @param timeout Maximum time to wait until the transaction can start. This
     * covers the wait for space in the transaction queue, and the wait for
     * other tasks to finish a polling transaction or release the device lock.
     *
     * @return A future tracking the queued transaction, or an error.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<idfxx::future<void>>
    try_queue_trans(const transaction& trans, const std::chrono::duration<Rep, Period>& timeout) {
        return _try_queue_trans(trans, idfxx::chrono::detail::timeout_milliseconds(timeout));
    }

    // =========================================================================
    // Bus exclusivity (Lockable interface)
    // =========================================================================

    /**
     * @brief Acquires exclusive access to this device and its bus.
     *
     * Provides mutual exclusion against other threads that lock or start
     * transactions on this device. While the lock is held,
     * transactions to all other devices on the same bus are also deferred.
     * Blocks indefinitely until the device and bus are available.
     *
     * While a task holds the lock, it must not start transactions on other
     * devices of the same bus. Such a transaction cannot run until the lock is
     * released, and the call can wait for it forever. This also applies to
     * queue_trans().
     *
     * The lock is recursive: a thread that already holds the lock may lock the
     * device again.
     * Each lock() must be balanced by a matching unlock().
     *
     * @throws std::system_error if the driver rejects bus acquisition. This is
     * only possible when a polling transaction was started through the raw
     * idf_handle(), bypassing this API. When
     * CONFIG_COMPILER_CXX_EXCEPTIONS is disabled, this aborts instead.
     *
     * Each transaction is its own CS cycle. CS is released when the transaction completes, unless
     * the transaction sets trans_flags::cs_keep_active. That flag requires holding the lock.
     *
     * @code
     * std::array<uint8_t, 1> cmd = {0x9F};
     * std::array<uint8_t, 3> id;
     *
     * std::lock_guard lk(device);
     * // Keep CS asserted after the command so the reply is read in the same CS cycle
     * device.polling_transmit(spi::transaction{
     *     .flags = spi::trans_flags::cs_keep_active,
     *     .tx_buffer = cmd,
     * });
     * device.polling_receive(id);
     * @endcode
     */
    void lock() const;

    /**
     * @brief Tries to acquire exclusive access without waiting for the device.
     *
     * Returns false immediately if another thread holds the device lock or is
     * starting a transaction on this device. On success, exclusive bus access is also acquired.
     * This may block briefly while in-flight transactions of other devices on the bus complete.
     *
     * @return true if the device and bus were acquired, false otherwise.
     */
    [[nodiscard]] bool try_lock() const noexcept;

    /**
     * @brief Releases exclusive access acquired by lock() or try_lock().
     *
     * Bus access is released when the outermost recursive lock is unlocked.
     */
    void unlock() const;

private:
    // Opaque async state, defined in the .cpp. master_device keeps a single
    // unique_ptr to it. The class is then cheap to move, and the mutexes and
    // the slot pool keep a stable address for the device's lifetime.
    struct async_state;
    struct completion;

    explicit master_device(
        master_bus* bus,
        spi_device_handle_t handle,
        size_t queue_size,
        bool half_duplex
    );

    void _delete() noexcept;

    // Runs a prepared transaction and waits for it to finish.
    using _trans_fn = result<void> (*)(master_device& dev, spi_transaction_ext_t& trans);

    [[nodiscard]] static result<void>
    _run_blocking(master_device& dev, spi_transaction_ext_t& trans);
    [[nodiscard]] static result<void>
    _run_polling(master_device& dev, spi_transaction_ext_t& trans);

    [[nodiscard]] result<void>
    _simple_trans(idfxx::byte_view tx, idfxx::byte_span rx, _trans_fn fn);
    [[nodiscard]] result<void> _full_trans(const transaction& trans, _trans_fn fn);

    [[nodiscard]] result<idfxx::future<void>>
    _try_queue_trans(const transaction& trans, std::optional<std::chrono::milliseconds> timeout);
    [[nodiscard]] result<void>
    _try_wait_for(const completion& comp, std::optional<std::chrono::milliseconds> timeout);
    [[nodiscard]] bool _is_finished(const completion& comp) noexcept;

    [[nodiscard]] size_t _data_bits(const transaction& trans) const;
    [[nodiscard]] size_t _rx_bits(const transaction& trans) const;
    [[nodiscard]] result<void> _validate_trans(const transaction& trans) const;
    void _prepare_idf_trans(spi_transaction_t& idf_trans, const transaction& trans) const;
    void _prepare_idf_trans_ext(spi_transaction_ext_t& idf_ext, const transaction& trans) const;

    master_bus* _bus = nullptr;
    spi_device_handle_t _handle = nullptr;
    std::unique_ptr<async_state> _async;
};

} // namespace idfxx::spi

/** @} */ // end of idfxx_spi

namespace idfxx {

/**
 * @headerfile <idfxx/spi/master>
 * @brief Returns a string representation of an SPI host device.
 *
 * @param h The host device identifier to convert.
 * @return "SPI1", "SPI2", "SPI3" (when available), or "unknown(N)" for unrecognized values.
 */
[[nodiscard]] inline std::string to_string(spi::host_device h) {
    switch (h) {
    case spi::host_device::spi1:
        return "SPI1";
    case spi::host_device::spi2:
        return "SPI2";
#if SOC_SPI_PERIPH_NUM > 2
    case spi::host_device::spi3:
        return "SPI3";
#endif
    default:
        return "unknown(" + std::to_string(static_cast<int>(h)) + ")";
    }
}

} // namespace idfxx

#ifdef CONFIG_IDFXX_STD_FORMAT
/** @cond INTERNAL */
#include <algorithm>
#include <format>
namespace std {
template<>
struct formatter<idfxx::spi::host_device> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::spi::host_device h, FormatContext& ctx) const {
        auto s = idfxx::to_string(h);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
} // namespace std
/** @endcond */
#endif // CONFIG_IDFXX_STD_FORMAT

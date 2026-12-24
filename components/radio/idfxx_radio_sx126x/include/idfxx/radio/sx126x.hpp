// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/radio/sx126x>
 * @file sx126x.hpp
 * @brief Semtech SX126x family LoRa radio driver (SX1261/SX1262/SX1268).
 * @ingroup idfxx_radio
 */

#include "sdkconfig.h"

#include <idfxx/byte_view>
#include <idfxx/cpu>
#include <idfxx/error>
#include <idfxx/event>
#include <idfxx/flags>
#include <idfxx/future>
#include <idfxx/gpio>
#include <idfxx/radio/events.hpp>
#include <idfxx/radio/lora_transceiver.hpp>
#include <idfxx/radio/types.hpp>
#include <idfxx/required>
#include <idfxx/spi/master>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <quanta/decibel>
#include <quanta/electro>
#include <quanta/frequency>

namespace idfxx::radio {

/**
 * @headerfile <idfxx/radio/sx126x>
 * @brief SX126x IRQ-register bitfield.
 *
 * The chip's IRQ register is 16 bits wide. Each bit reflects an
 * underlying chip event (Semtech DS_SX1261-2_V2.2 §13.3, table 13-29
 * "IRQ Registers"). The driver normally translates these into
 * chip-agnostic events from `<idfxx/radio/events>`. Use these flags only
 * when you need direct register-level access. Accessible
 * as `sx126x::irq_flag` after the class definition.
 */
enum class sx126x_irq_flag : uint16_t {
    tx_done = 1 << 0,
    rx_done = 1 << 1,
    preamble_detected = 1 << 2,
    sync_word_valid = 1 << 3,
    header_valid = 1 << 4,
    header_err = 1 << 5,
    crc_err = 1 << 6,
    cad_done = 1 << 7,
    cad_detected = 1 << 8,
    timeout = 1 << 9,
};

/**
 * @headerfile <idfxx/radio/sx126x>
 * @brief SX126x device-error bitfield.
 *
 * Each bit reports an oscillator, calibration or power-amplifier error (Semtech
 * DS_SX1261-2_V2.2 §13.6.1, table 13-86). Accessible as `sx126x::device_error`
 * after the class definition.
 */
enum class sx126x_device_error : uint16_t {
    rc64k_calibration = 1 << 0, ///< The calibration of the 64 kHz RC oscillator failed.
    rc13m_calibration = 1 << 1, ///< The calibration of the 13 MHz RC oscillator failed.
    pll_calibration = 1 << 2,   ///< The calibration of the PLL failed.
    adc_calibration = 1 << 3,   ///< The calibration of the ADC failed.
    image_calibration = 1 << 4, ///< The calibration of the image rejection failed.
    xosc_start = 1 << 5,        ///< The crystal oscillator or the TCXO did not start.
    pll_lock = 1 << 6,          ///< The PLL did not lock.
    pa_ramp = 1 << 8,           ///< The power amplifier did not ramp up.
};

} // namespace idfxx::radio

template<>
inline constexpr bool idfxx::enable_flags_operators<idfxx::radio::sx126x_irq_flag> = true;

template<>
inline constexpr bool idfxx::enable_flags_operators<idfxx::radio::sx126x_device_error> = true;

namespace idfxx::radio {

/**
 * @headerfile <idfxx/radio/sx126x>
 * @brief Concrete LoRa radio driver for the Semtech SX126x family.
 *
 * Covers the SX1261 (sub-GHz, max +15 dBm), SX1262 (sub-GHz, max +22 dBm),
 * and SX1268 (sub-GHz, max +22 dBm, PA tuned for 410–810 MHz). The variant
 * is selected at construction via `config::variant`. The driver then picks
 * the correct PA-config table and validates output-power range.
 *
 * `set_frequency` accepts 150-960 MHz on the SX1261 and SX1262, and 410-810 MHz
 * on the SX1268. Any other frequency fails with `errc::invalid_arg`.
 *
 * The SX1261 allows +15 dBm only above 400 MHz, because its power amplifier can
 * be damaged at lower frequencies. At 400 MHz and below, `set_output_power`
 * rejects +15 dBm with `errc::invalid_arg`. If +15 dBm is already set,
 * `set_frequency` to such a frequency lowers the output power to +14 dBm. After
 * a warm start, set the frequency before an output power of +15 dBm, because the
 * driver does not know the frequency of the chip. It rejects +15 dBm until then.
 *
 * A cold start (the default) resets and configures the chip. It then
 * confirms that a chip is actually answering on the bus. If no chip answers,
 * construction fails with `errc::not_found`. `config::warm_start` skips that
 * check and the rest of bring-up. Use the inherited
 * @ref lora_transceiver::probe to run the check explicitly. The probe writes
 * the LoRa sync-word register, reads it back and restores it, so it is safe
 * at any point when the data path is idle. The probe wakes a sleeping chip
 * and leaves it in standby. On a warm-started driver whose chip may still be
 * listening autonomously, call @ref lora_transceiver::standby first, because
 * the probe's SPI traffic would end the listen.
 *
 * Move-only and non-copyable, like the rest of idfxx. The destructor
 * tears down the worker task, removes the DIO1 ISR, and puts the chip in
 * sleep mode. A chip that listens with @ref leave_pending keeps listening
 * instead. A warm-started driver leaves the chip as it is until the
 * application uses it (see `config::warm_start`).
 */
class sx126x final : public lora_transceiver {
public:
    /// IRQ-register bitfield enumeration. See @ref sx126x_irq_flag.
    using irq_flag = sx126x_irq_flag;

    /// Device-error bitfield enumeration. See @ref sx126x_device_error.
    using device_error = sx126x_device_error;

    /**
     * @headerfile <idfxx/radio/sx126x>
     * @brief SX126x family chip variant.
     *
     * Determines the PA configuration that the driver applies and the
     * output-power range that it accepts from `set_output_power`.
     */
    enum class chip_variant : uint8_t {
        sx1261, ///< Sub-GHz, low-power PA, max +15 dBm.
        sx1262, ///< Sub-GHz, high-power PA, max +22 dBm.
        sx1268, ///< Sub-GHz, high-power PA tuned for 410–810 MHz, max +22 dBm.
    };

    /**
     * @headerfile <idfxx/radio/sx126x>
     * @brief Voltage regulator selection.
     */
    enum class regulator : uint8_t {
        ldo = 0x00,   ///< LDO regulator (universally safe).
        dc_dc = 0x01, ///< DC-DC + LDO (requires board support).
    };

    /**
     * @headerfile <idfxx/radio/sx126x>
     * @brief Clock source kept running in standby mode.
     *
     * The chip-agnostic @ref lora_transceiver::standby uses the low-power RC oscillator.
     * The SX126x-specific @ref standby(standby_clock) overload selects the
     * crystal oscillator for a faster transition into transmit or receive.
     */
    enum class standby_clock : uint8_t {
        rc,   ///< 13 MHz RC oscillator (lowest standby current).
        xosc, ///< Crystal oscillator (faster TX/RX transitions, higher current).
    };

    /**
     * @headerfile <idfxx/radio/sx126x>
     * @brief Sleep-mode configuration retention.
     *
     * The chip-agnostic @ref lora_transceiver::sleep performs a warm sleep. The
     * SX126x-specific @ref sleep(sleep_mode) overload can request a cold
     * sleep. The chip loses its configuration in a cold sleep. The driver
     * restores its settings when the application next uses the chip, so that
     * call takes a few ms longer. Values that the application wrote with
     * @ref write_register or @ref write_command are lost.
     *
     * After either sleep, the first call that sends a command to the chip wakes
     * it. A setter, a status call or a register access then leaves the chip in
     * standby.
     */
    enum class sleep_mode : uint8_t {
        warm, ///< Retain register configuration for fast wake-up.
        cold, ///< Lowest-power sleep. The driver restores the settings on the next use.
    };

    /**
     * @headerfile <idfxx/radio/sx126x>
     * @brief TCXO configuration applied through DIO3.
     *
     * Set `config::tcxo` only if your board's reference is a TCXO driven
     * from the SX126x DIO3 pin. Otherwise leave it unset, and the chip
     * uses the crystal oscillator.
     */
    struct tcxo_config {
        /// TCXO supply voltage, from 1600 mV to 3300 mV. @ref make fails with
        /// idfxx::errc::invalid_arg for any other voltage. The chip supplies 1.6, 1.7, 1.8,
        /// 2.2, 2.4, 2.7, 3.0 or 3.3 V. The driver selects the highest of these that is
        /// not above this voltage.
        quanta::electro::millivolts voltage{1700};
        /// TCXO start-up time before the chip uses it.
        std::chrono::microseconds startup{5'000};

        /**
         * @brief Compares two TCXO configurations for equality.
         */
        [[nodiscard]] constexpr bool operator==(const tcxo_config&) const noexcept = default;
    };

    /**
     * @headerfile <idfxx/radio/sx126x>
     * @brief Number of symbols that a CAD (channel activity detection) operates on.
     *
     * The chip supports only these five values (DS_SX1261-2 §13.4.7,
     * table 13-72). The enumerator value is the `cadSymbolNum` register byte.
     */
    enum class cad_symbols : uint8_t {
        sym_1 = 0x00,  ///< CAD over 1 symbol (CAD_ON_1_SYMB).
        sym_2 = 0x01,  ///< CAD over 2 symbols (CAD_ON_2_SYMB).
        sym_4 = 0x02,  ///< CAD over 4 symbols (CAD_ON_4_SYMB).
        sym_8 = 0x03,  ///< CAD over 8 symbols (CAD_ON_8_SYMB).
        sym_16 = 0x04, ///< CAD over 16 symbols (CAD_ON_16_SYMB).
    };

    /// @cond INTERNAL
    // The type of `leave_pending`, selecting the start_listening() overload that leaves a received
    // packet in the chip.
    struct leave_pending_t {
        explicit leave_pending_t() = default;
    };
    /// @endcond

    /**
     * @brief Tag requesting a listen that leaves a received packet pending in the chip:
     *        `radio.start_listening(cycle, sx126x::leave_pending)`.
     */
    static constexpr leave_pending_t leave_pending{};

    /**
     * @headerfile <idfxx/radio/sx126x>
     * @brief SX126x-specific channel-activity-detection parameters.
     *
     * @ref lora_transceiver::try_start_channel_scan and @ref lora_transceiver::try_scan_channel
     * scan with these parameters. Use @ref try_set_cad_params or @ref set_cad_params to
     * change them.
     */
    struct cad_params {
        /// Number of symbols that CAD listens on.
        cad_symbols symbols = cad_symbols::sym_2;
        /// Detector peak threshold. Leave unset for the value that Semtech recommends
        /// for the spreading factor, the bandwidth and @ref symbols. That value
        /// follows each change of the modulation. After a warm start, the chip keeps the
        /// values that it has until the application sets these parameters. For bandwidths below 125
        /// kHz, Semtech gives no values, and the driver uses the values for 125 kHz.
        std::optional<uint8_t> det_peak = std::nullopt;
        /// Detector minimum threshold. Leave unset for the value that Semtech
        /// recommends (10).
        std::optional<uint8_t> det_min = std::nullopt;

        /**
         * @brief Compares two CAD parameter sets for equality.
         */
        [[nodiscard]] constexpr bool operator==(const cad_params&) const noexcept = default;
    };

    /**
     * @headerfile <idfxx/radio/sx126x>
     * @brief Configuration for an SX126x driver instance.
     *
     * Every field other than the cs, busy, and dio1 GPIO pins has a sensible
     * default. nreset is strongly recommended. Without it, the chip is not
     * reset at construction and is assumed to be in its power-on state.
     */
    struct config {
        /// Chip family member.
        chip_variant variant = chip_variant::sx1262;
        /// SPI chip-select pin.
        idfxx::required<idfxx::gpio> cs;
        /// BUSY input from chip.
        idfxx::required<idfxx::gpio> busy;
        /// DIO1 IRQ input from chip.
        idfxx::required<idfxx::gpio> dio1;
        /// Active-low reset to chip. nc() skips the hardware reset.
        idfxx::gpio nreset = gpio::nc();
        /// SPI clock. The datasheet maximum is 16 MHz.
        quanta::frequency::hertz clock_speed{10'000'000};
        /// Use DIO2 as the antenna T/R switch.
        bool dio2_as_rf_switch = true;
        /// Optional external RF-switch RX-enable pin, or nc() if unused. The
        /// driver drives it high while the chip receives or scans, and low
        /// otherwise. See @ref txen for how the driver holds the pin.
        idfxx::gpio rxen = gpio::nc();
        /// Optional external RF-switch TX-enable pin, or nc() if unused. The
        /// driver drives it high while the chip transmits, and low otherwise.
        ///
        /// The driver holds the rxen and txen pins at their levels in every
        /// mode except transmit. As a result, the pins keep their levels when
        /// the host enters deep sleep. For example, a chip that listens with
        /// @ref lora_transceiver::start_listening keeps its RF path while the
        /// host sleeps. On targets where a digital pad keeps its hold through
        /// deep sleep only with the deep-sleep hold of digital pads enabled
        /// (esp32, esp32s2, esp32s3, esp32c3), the driver calls
        /// gpio::deep_sleep_hold_enable() and does not disable it. That
        /// setting applies only to pads that are held. The destructor parks
        /// the switch and releases the pins, unless the chip listens with
        /// @ref leave_pending.
        idfxx::gpio txen = gpio::nc();
        /// Optional TCXO. Leave unset for a crystal.
        std::optional<tcxo_config> tcxo = std::nullopt;
        /// Voltage regulator selection.
        enum regulator regulator = regulator::ldo;
        /// Use boosted-RX gain (more sensitive, higher current).
        bool rx_boost = false;
        /// Max wait for BUSY to go low.
        std::chrono::milliseconds busy_timeout{100};
        /// IRQ flags that raise DIO1. Leave unset for the driver default
        /// (tx_done, rx_done, preamble_detected, crc_err, header_err, cad_done,
        /// cad_detected).
        ///
        /// The chip records every IRQ that the driver handles, whether or not
        /// it is in this mask. An IRQ that is not in the mask raises no DIO1
        /// edge. The driver finds it at the next DIO1 edge or at its poll,
        /// which runs once a second. As a result, the driver can report
        /// @ref lora_transceiver::reception_state and complete operations with
        /// any mask. The driver posts the preamble_detected event only when
        /// preamble_detected is in this mask. It posts the crc_error event for
        /// a header or CRC error without rx_done only when that error is in
        /// this mask.
        ///
        /// In a listen that is started with @ref leave_pending, only rx_done
        /// raises DIO1, whatever this mask holds. Without sleep windows,
        /// header_err raises it too.
        std::optional<flags<sx126x_irq_flag>> dio1_mask = std::nullopt;
        /// Longest preamble, in symbols, of a packet that this node receives.
        /// Leave unset to use the preamble length of the packet params.
        ///
        /// The chip raises no IRQ when a preamble that it detected is noise.
        /// As a result, @ref lora_transceiver::reception_state returns to
        /// `reception::none` when no header follows a detected preamble within
        /// the time of the longest preamble and the header. For a fixed-length
        /// header, the time is that of the whole packet. The driver uses the
        /// longer of this value and the preamble length of the packet params.
        /// It times a detected preamble only after
        /// @ref lora_transceiver::set_modulation.
        ///
        /// The chip receives a preamble that is longer than the preamble length
        /// of its packet params. Set this value when the node listens with a
        /// shorter preamble length than the packets that it receives. Otherwise
        /// @ref lora_transceiver::reception_state can report `reception::none`
        /// while a long preamble is still arriving.
        std::optional<uint16_t> longest_preamble = std::nullopt;
        /// Attach to an already configured chip instead of resetting and
        /// reconfiguring it. No reset pulse and no configuration command is
        /// issued at construction. The chip is assumed to keep the
        /// configuration that a previous (cold-started) driver instance
        /// applied. For example, the chip may have been duty-cycle listening
        /// while the host was in deep sleep. Use @ref try_adopt_pending after
        /// construction to recover a packet that the chip received while no
        /// driver was running. The rxen and txen pins keep the levels that the
        /// previous driver held through the deep sleep until the first mode
        /// change.
        ///
        /// A warm-started driver leaves the chip alone, as in a
        /// @ref leave_pending listen. It reads no packet and posts no events
        /// until one of these calls:
        /// - @ref try_adopt_pending, if it finds a packet. If it finds none,
        ///   the chip keeps listening, and the host can sleep again.
        /// - A start of a listen, receive, transmit or channel scan. A pending
        ///   packet then goes into the receive FIFO.
        /// - A setter, such as @ref lora_transceiver::set_modulation. It ends the
        ///   listen, and a pending packet goes into the receive FIFO.
        /// - @ref lora_transceiver::standby or @ref lora_transceiver::sleep.
        ///   Both discard a pending packet.
        ///
        /// Before such a call, the destructor also leaves the chip as it is.
        /// Any other command, such as @ref lora_transceiver::probe, wakes a chip
        /// that sleeps. If that chip does not listen and holds no packet, the
        /// destructor puts it to sleep again.
        ///
        /// A warm-started driver does not know whether the chip is listening,
        /// so @ref lora_transceiver::reception_state reports `reception::none`
        /// until the driver starts a receive.
        ///
        /// A warm-started driver does not know the modulation and the packet
        /// params. Set both before the driver starts a receive or a transmit:
        /// every receive and transmit writes the packet params that the driver
        /// holds.
        bool warm_start = false;
        /// Event loop to post radio events on. nullptr disables posting.
        event_loop* loop = nullptr;
        /// Worker task priority.
        task_priority worker_priority{18};
        /// Worker task stack size in bytes. Must be at least `configMINIMAL_STACK_SIZE`, or
        /// @ref make fails with idfxx::errc::invalid_arg.
        size_t worker_stack_size = 4096;
        /// Worker task core affinity. Must name a core FreeRTOS runs on (not `core_1` when
        /// CONFIG_FREERTOS_UNICORE is set), or @ref make fails with idfxx::errc::invalid_arg.
        std::optional<core_id> worker_core = std::nullopt;
    };

    // =========================================================================
    // Construction / lifetime
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Constructs a new SX126x driver on the given SPI bus.
     *
     * Does not take ownership of @p bus. The caller must ensure the bus
     * outlives this driver. The bus must be able to transfer 260 bytes at once,
     * so do not disable its DMA. Install the GPIO ISR service first, with
     * @ref idfxx::gpio::install_isr_service.
     *
     * @param bus    Parent SPI master bus.
     * @param cfg    Driver configuration.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including the errors that @ref make lists.
     */
    [[nodiscard]] explicit sx126x(spi::master_bus& bus, config cfg);
#endif

    /**
     * @brief Creates a new SX126x driver on the given SPI bus.
     *
     * Does not take ownership of @p bus. The caller must ensure the bus
     * outlives this driver. The bus must be able to transfer 260 bytes at once,
     * so do not disable its DMA. Install the GPIO ISR service first, with
     * @ref idfxx::gpio::try_install_isr_service.
     *
     * @param bus    Parent SPI master bus.
     * @param cfg    Driver configuration.
     * @return The new driver, or an error.
     * @retval invalid_arg A required pin (`cs`, `busy`, `dio1`) is not set, a configuration
     *         value is out of range, including `tcxo`, `worker_stack_size` and `worker_core`,
     *         or the bus cannot transfer 260 bytes at once.
     * @retval invalid_state The GPIO ISR service is not installed.
     * @retval not_found No chip answered on the bus. A warm start does not check this.
     * @retval timeout The chip held BUSY high for longer than `busy_timeout`.
     */
    [[nodiscard]] static result<sx126x> make(spi::master_bus& bus, config cfg);

    ~sx126x() override;

    sx126x(const sx126x&) = delete;
    sx126x& operator=(const sx126x&) = delete;
    sx126x(sx126x&& other) noexcept;
    sx126x& operator=(sx126x&& other) noexcept;

    // =========================================================================
    // Accessors
    // =========================================================================

    /**
     * @brief Returns the configured chip variant.
     * @return The chip variant.
     */
    [[nodiscard]] chip_variant variant() const noexcept;

    /**
     * @brief Returns the raw 16-bit LoRa sync word.
     *
     * @return The sync word, or `std::nullopt` after a warm start until the
     *         application sets it.
     */
    [[nodiscard]] std::optional<uint16_t> sync_word() const noexcept;

    /**
     * @brief Returns the CAD detection parameters.
     *
     * @return The parameters as they were set, or the defaults (`cad_params{}`).
     *         `std::nullopt` after a warm start until the application sets them.
     */
    [[nodiscard]] std::optional<cad_params> current_cad_params() const noexcept;

    /**
     * @brief Returns the underlying SPI device for advanced/diagnostic use.
     * @pre The driver has not been moved from.
     */
    [[nodiscard]] spi::master_device& spi() noexcept;

    // =========================================================================
    // SX126x-specific mode control
    //
    // The chip-agnostic mode-control methods (standby, sleep, start_listening,
    // start_channel_scan, ...) are inherited from radio::lora_transceiver. The overloads
    // here expose SX126x-specific refinements of the same operations.
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    using lora_transceiver::sleep;
    using lora_transceiver::standby;
    using lora_transceiver::start_listening;
#endif
    using lora_transceiver::try_sleep;
    using lora_transceiver::try_standby;
    using lora_transceiver::try_start_listening;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Puts the radio in standby mode with the selected clock source.
     *
     * The inherited @ref lora_transceiver::standby uses the low-power RC oscillator.
     * Select @ref standby_clock::xosc to keep the crystal oscillator running
     * for faster transitions into transmit or receive.
     *
     * @param clock Clock source to keep running in standby.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void standby(standby_clock clock) { unwrap(try_standby(clock)); }

    /**
     * @brief Puts the radio in sleep mode with the selected retention.
     *
     * The inherited @ref lora_transceiver::sleep performs a warm sleep (configuration
     * retained). Select @ref sleep_mode::cold for the lowest-power sleep, after
     * which the driver restores the settings on the next use. Both modes stop
     * any in-progress transmit, receive or channel scan.
     *
     * @param mode Configuration-retention mode.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void sleep(sleep_mode mode) { unwrap(try_sleep(mode)); }

    /**
     * @brief Starts a duty-cycled listen that leaves a received packet pending in the chip.
     *
     * Use this overload when the host does more work and then sleeps while the
     * chip listens. From this call on, the driver does not read a received
     * packet and posts no events. The packet stays pending in the chip and
     * holds DIO1 high, so that the host wakes, or does not go to sleep. Collect
     * the packet with @ref adopt_pending, after a warm start (see
     * `config::warm_start`) or on this driver.
     *
     * The driver services the chip again after one of these calls:
     * - @ref adopt_pending, if it finds a packet. If it finds none, the
     *   chip keeps listening and a later packet stays pending.
     * - Another `start_listening` overload.
     * - @ref lora_transceiver::standby or @ref lora_transceiver::sleep. Both discard a
     *   pending packet.
     *
     * Destroying the driver in this state leaves the chip listening. It also
     * holds the CS pin high, and keeps the rxen and txen pins held, until a new
     * driver is constructed. Destroy the driver before a deep sleep, so that
     * the CS pin does not float while the host sleeps.
     *
     * A warm-started driver starts in this state.
     *
     * A packet that the chip received before this call goes into the receive
     * FIFO as usual. Its event can arrive after this call returns. Call
     * @ref lora_transceiver::read_received after this call and before the host
     * sleeps, because a deep sleep loses the FIFO.
     *
     * During this listen, only `rx_done` raises DIO1, whatever
     * `config::dio1_mask` holds. As a result, DIO1 rises only for a complete
     * packet, which can have a CRC error. A packet with a corrupt header can end a
     * duty-cycled listen without raising DIO1. Wake the host by a timer too, so
     * that it can call @ref adopt_pending and listen again.
     *
     * @param cycle Listen/sleep windows for each cycle.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` for a
     *         listen window that is shorter than 16 us or a sleep window that is
     *         too short for the chip (see @ref try_start_listening), and
     *         `errc::invalid_state` when a transmit, channel scan or single-shot
     *         receive is in progress.
     *
     * @code
     * radio.start_listening(cycle, idfxx::radio::sx126x::leave_pending);
     * save_state();        // a packet that arrives here stays pending
     * enter_deep_sleep();  // DIO1 is high, so the host wakes at once
     * @endcode
     */
    void start_listening(rx_duty_cycle cycle, leave_pending_t) {
        unwrap(try_start_listening(cycle, leave_pending));
    }

    /**
     * @brief Starts a duty-cycled listen that leaves a received packet pending in the chip, or
     *        a listen without sleep windows.
     *
     * Accepts the result of @ref lora_transceiver::rx_duty_cycle_for directly. When @p cycle
     * holds windows, this call is the same as @ref start_listening(rx_duty_cycle, leave_pending_t).
     * Otherwise it is the same as @ref start_listening(leave_pending_t).
     *
     * @param cycle Listen/sleep windows, or `std::nullopt` to listen without sleep windows.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, as for the other two overloads.
     *
     * @code
     * radio.start_listening(radio.rx_duty_cycle_for(), idfxx::radio::sx126x::leave_pending);
     * @endcode
     */
    void start_listening(const std::optional<rx_duty_cycle>& cycle, leave_pending_t) {
        unwrap(try_start_listening(cycle, leave_pending));
    }

    /**
     * @brief Starts a listen without sleep windows that leaves a received packet pending in the
     *        chip.
     *
     * The radio receives until its first packet, and then stops. A packet with a corrupt header
     * also raises DIO1, because it can stop the radio. Everything else is as for
     * @ref start_listening(rx_duty_cycle, leave_pending_t). Use this overload when the senders'
     * preamble is too short for a duty-cycled listen. The radio then uses more power.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state` when a transmit,
     *         channel scan or single-shot receive is in progress.
     */
    void start_listening(leave_pending_t) { unwrap(try_start_listening(leave_pending)); }
#endif

    /**
     * @brief Puts the radio in standby mode with the selected clock source.
     * @param clock Clock source to keep running in standby.
     * @return Success, or an error.
     */
    result<void> try_standby(standby_clock clock);

    /**
     * @brief Puts the radio in sleep mode with the selected retention.
     *
     * Both modes stop any in-progress transmit, receive or channel scan.
     *
     * @param mode Configuration-retention mode.
     * @return Success, or an error.
     */
    result<void> try_sleep(sleep_mode mode);

    /**
     * @brief Starts a duty-cycled listen that leaves a received packet pending in the chip.
     *
     * Use this overload when the host does more work and then sleeps while the
     * chip listens. From this call on, the driver does not read a received
     * packet and posts no events. The packet stays pending in the chip and
     * holds DIO1 high, so that the host wakes, or does not go to sleep. Collect
     * the packet with @ref try_adopt_pending, after a warm start (see
     * `config::warm_start`) or on this driver.
     *
     * The driver services the chip again after one of these calls:
     * - @ref try_adopt_pending, if it finds a packet. If it finds none, the
     *   chip keeps listening and a later packet stays pending.
     * - Another `start_listening` overload.
     * - @ref lora_transceiver::standby or @ref lora_transceiver::sleep. Both discard a
     *   pending packet.
     *
     * Destroying the driver in this state leaves the chip listening. It also
     * holds the CS pin high, and keeps the rxen and txen pins held, until a new
     * driver is constructed. Destroy the driver before a deep sleep, so that
     * the CS pin does not float while the host sleeps.
     *
     * A warm-started driver starts in this state.
     *
     * A packet that the chip received before this call goes into the receive
     * FIFO as usual. Its event can arrive after this call returns. Call
     * @ref lora_transceiver::read_received after this call and before the host
     * sleeps, because a deep sleep loses the FIFO.
     *
     * During this listen, only `rx_done` raises DIO1, whatever
     * `config::dio1_mask` holds. As a result, DIO1 rises only for a complete
     * packet, which can have a CRC error. A packet with a corrupt header can end a
     * duty-cycled listen without raising DIO1. Wake the host by a timer too, so
     * that it can call @ref try_adopt_pending and listen again.
     *
     * @param cycle Listen/sleep windows for each cycle.
     * @return Success, or an error. After an SPI or BUSY error, the radio is in standby,
     *         or still asleep if it did not wake.
     * @retval invalid_arg The listen window of @p cycle is shorter than 16 us, or the sleep
     *         window is shorter than 1016 us plus the TCXO start-up time.
     * @retval invalid_state A transmit, channel scan or single-shot receive is in progress.
     */
    [[nodiscard]] result<void> try_start_listening(rx_duty_cycle cycle, leave_pending_t);

    /**
     * @brief Starts a duty-cycled listen that leaves a received packet pending in the chip, or
     *        a listen without sleep windows.
     *
     * Accepts the result of @ref lora_transceiver::rx_duty_cycle_for directly. When @p cycle
     * holds windows, this call is the same as
     * @ref try_start_listening(rx_duty_cycle, leave_pending_t). Otherwise it is the same as
     * @ref try_start_listening(leave_pending_t).
     *
     * @param cycle Listen/sleep windows, or `std::nullopt` to listen without sleep windows.
     * @return Success, or an error, as for the other two overloads.
     */
    [[nodiscard]] result<void>
    try_start_listening(const std::optional<rx_duty_cycle>& cycle, leave_pending_t);

    /**
     * @brief Starts a listen without sleep windows that leaves a received packet pending in the
     *        chip.
     *
     * The radio receives until its first packet, and then stops. A packet with a corrupt header
     * also raises DIO1, because it can stop the radio. Everything else is as for
     * @ref try_start_listening(rx_duty_cycle, leave_pending_t). Use this overload when the
     * senders' preamble is too short for a duty-cycled listen. The radio then uses more power.
     *
     * @return Success, or an error. After an SPI or BUSY error, the radio is in standby,
     *         or still asleep if it did not wake.
     * @retval invalid_state A transmit, channel scan or single-shot receive is in progress.
     */
    [[nodiscard]] result<void> try_start_listening(leave_pending_t);

    // =========================================================================
    // SX126x-specific API
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    using lora_transceiver::set_sync_word;
#endif
    using lora_transceiver::try_set_sync_word;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sets a raw 16-bit LoRa sync word.
     *
     * For interoperating with networks that use a non-standard sync word.
     * The inherited @ref lora_transceiver::set_sync_word overload selects the
     * standard public/private network values.
     *
     * @param sync_word Raw sync-word register value (MSB first).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state` while an operation
     *         or a listen is in progress.
     */
    void set_sync_word(uint16_t sync_word) { unwrap(try_set_sync_word(sync_word)); }

    /**
     * @brief Sets CAD detection parameters.
     *
     * Every later channel scan uses them.
     *
     * @param params CAD detection parameters.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state` while an operation
     *         or a listen is in progress.
     */
    void set_cad_params(cad_params params) { unwrap(try_set_cad_params(params)); }

    /**
     * @brief Drains an IRQ that the chip latched while no driver serviced it.
     *
     * Intended for use immediately after a warm start (see
     * `config::warm_start`), or during a listen that was started with
     * @ref leave_pending. A packet that the chip received while the host
     * slept leaves `rx_done` latched and DIO1 high, but the driver's interrupt
     * handler never saw the edge. This call reads and clears the pending IRQ
     * status. For a latched `rx_done`, it also reads the packet out of the
     * chip into the receive FIFO, where @ref lora_transceiver::read_received
     * returns it. The driver cannot tell when the packet ended, so its
     * @ref rx_info::received_at is empty.
     *
     * If it finds no packet, the chip keeps listening, and a later packet stays
     * pending. If the chip neither listens nor holds a packet, the call fails with
     * `idfxx::errc::invalid_crc`, because a corrupt header can end a listen.
     *
     * The call cannot tell a chip in sleep mode from a chip in a sleep window of a
     * duty-cycled listen, and returns `std::nullopt` for both. Put the host in deep
     * sleep only after the listen has started without an error.
     *
     * In any other state, the driver services the chip itself. The call then
     * changes nothing and returns `std::nullopt`, also when a packet has just
     * arrived. The driver reads that packet.
     *
     * @return The received packet's info if one was adopted, or `std::nullopt`
     *         if no packet was pending.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure. `idfxx::errc::invalid_crc` means that a
     *         corrupt packet or header has ended the listen, and `idfxx::errc::fail` that
     *         the packet could not be read and is lost. After both, start a new listen
     *         before the host sleeps. After any other error, call it again.
     *
     * @code
     * // After waking from deep sleep with the chip left duty-cycle listening:
     * idfxx::radio::sx126x radio(bus, {..., .nreset = idfxx::gpio::nc(), .warm_start = true});
     * if (auto pkt = radio.adopt_pending()) {
     *     std::array<uint8_t, 255> buf;
     *     auto info = radio.read_received(buf);
     *     // handle buf[0..info.length)
     * }
     * @endcode
     */
    [[nodiscard]] std::optional<rx_info> adopt_pending() { return unwrap(try_adopt_pending()); }

    /**
     * @brief Returns the current IRQ-register status.
     *
     * The register holds every IRQ that the chip records, including IRQs that are not in
     * `config::dio1_mask`. The driver's worker clears the register as it handles the IRQs.
     *
     * @return Bitfield of pending IRQs.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] flags<irq_flag> irq_status() { return unwrap(try_irq_status()); }

    /**
     * @brief Clears the specified IRQ bits.
     * @param mask Bits to clear.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void clear_irq_status(flags<irq_flag> mask) { unwrap(try_clear_irq_status(mask)); }

    /**
     * @brief Returns the errors that the chip has recorded.
     *
     * Read them when an operation fails without another cause, such as a transmit that times
     * out. `device_error::xosc_start` often means that `config::tcxo` does not match the
     * board. A cold start logs a warning if the chip reports an error.
     *
     * @return Bitfield of errors. It is empty if there are none.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] flags<device_error> device_errors() { return unwrap(try_device_errors()); }

    /**
     * @brief Clears all the errors that the chip has recorded.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void clear_device_errors() { unwrap(try_clear_device_errors()); }
#endif

    /**
     * @brief Drains an IRQ that the chip latched while no driver serviced it.
     *
     * Result variant of @ref adopt_pending. See @ref adopt_pending for the
     * recovery flow that this call supports.
     *
     * @return The received packet's info if one was adopted, `std::nullopt`
     *         if no packet was pending, or an error.
     * @retval idfxx::errc::invalid_crc A packet failed the CRC check of its
     *         payload or header. The IRQ has been cleared. The listen has ended,
     *         so start a new listen before the host sleeps.
     * @retval idfxx::errc::fail The packet could not be read from the chip and is
     *         lost. The listen has ended.
     */
    [[nodiscard]] result<std::optional<rx_info>> try_adopt_pending();

    /**
     * @brief Sets a raw 16-bit LoRa sync word.
     *
     * For interoperating with networks that use a non-standard sync word.
     * The inherited @ref lora_transceiver::try_set_sync_word overload selects the
     * standard public/private network values.
     *
     * @param sync_word Raw sync-word register value (MSB first).
     * @return Success, or an error.
     * @retval invalid_state An operation or a listen is in progress.
     */
    [[nodiscard]] result<void> try_set_sync_word(uint16_t sync_word);

    /**
     * @brief Sets CAD detection parameters.
     *
     * Every later channel scan uses them.
     *
     * @param params CAD detection parameters.
     * @return Success, or an error.
     * @retval invalid_state An operation or a listen is in progress.
     */
    [[nodiscard]] result<void> try_set_cad_params(cad_params params);

    /**
     * @brief Returns the current IRQ-register status.
     *
     * The register holds every IRQ that the chip records, including IRQs that are not in
     * `config::dio1_mask`. The driver's worker clears the register as it handles the IRQs.
     *
     * @return Bitfield of pending IRQs, or an error.
     */
    [[nodiscard]] result<flags<irq_flag>> try_irq_status();

    /**
     * @brief Clears the specified IRQ bits.
     * @param mask Bits to clear.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_clear_irq_status(flags<irq_flag> mask);

    /**
     * @brief Returns the errors that the chip has recorded.
     *
     * Read them when an operation fails without another cause, such as a transmit that times
     * out. `device_error::xosc_start` often means that `config::tcxo` does not match the
     * board. A cold start logs a warning if the chip reports an error.
     *
     * @return Bitfield of errors, or an error. The bitfield is empty if there are none.
     */
    [[nodiscard]] result<flags<device_error>> try_device_errors();

    /**
     * @brief Clears all the errors that the chip has recorded.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_clear_device_errors();

    // =========================================================================
    // Low-level opcode access
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sends a command opcode with parameter bytes.
     *
     * @param opcode Command opcode.
     * @param params Parameter bytes to send after the opcode (at most 259).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` if @p params is too
     *         long for one frame.
     */
    void write_command(uint8_t opcode, byte_view params) {
        unwrap(try_write_command(opcode, params));
    }

    /**
     * @brief Sends a command opcode with literal parameter bytes.
     *
     * @param opcode Command opcode.
     * @param params Parameter bytes to send after the opcode (at most 259).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` if @p params is too
     *         long for one frame.
     *
     * @code
     * radio.write_command(0x8F, {0x00, 0x00}); // SetBufferBaseAddress(tx = 0, rx = 0)
     * @endcode
     */
    void write_command(uint8_t opcode, std::initializer_list<uint8_t> params) {
        unwrap(try_write_command(opcode, params));
    }

    /**
     * @brief Sends a command opcode and reads the response bytes.
     *
     * Always fills the whole of @p response.
     *
     * @param opcode   Command opcode.
     * @param response Buffer to receive the response bytes into (at most 259). Its size is the
     *                 number of bytes read.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` if @p response is too
     *         long for one frame.
     */
    void read_command(uint8_t opcode, byte_span response) {
        unwrap(try_read_command(opcode, response));
    }

    /**
     * @brief Sends a command opcode and reads a fixed number of response bytes.
     *
     * @tparam N Number of response bytes to read. Must be between 1 and 259.
     * @param opcode Command opcode.
     * @return The response bytes.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * auto irq = radio.read_command<2>(0x12); // GetIrqStatus
     * @endcode
     */
    template<size_t N>
        requires(N > 0 && N <= 259)
    [[nodiscard]] std::array<uint8_t, N> read_command(uint8_t opcode) {
        return unwrap(try_read_command<N>(opcode));
    }

    /**
     * @brief Writes one or more consecutive chip registers.
     *
     * @param addr 16-bit address of the first register.
     * @param data Bytes to write (at most 257).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` if @p data is too long
     *         for one frame.
     */
    void write_register(uint16_t addr, byte_view data) { unwrap(try_write_register(addr, data)); }

    /**
     * @brief Writes literal bytes to one or more consecutive chip registers.
     *
     * @param addr 16-bit address of the first register.
     * @param data Bytes to write (at most 257).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` if @p data is too long
     *         for one frame.
     *
     * @code
     * radio.write_register(0x0740, {0x34, 0x44}); // LoRa sync word (public network)
     * @endcode
     */
    void write_register(uint16_t addr, std::initializer_list<uint8_t> data) {
        unwrap(try_write_register(addr, data));
    }

    /**
     * @brief Writes a single chip register.
     *
     * @param addr  16-bit register address.
     * @param value Byte to write.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * radio.write_register(0x08AC, 0x96); // boosted RX gain
     * @endcode
     */
    void write_register(uint16_t addr, uint8_t value) { unwrap(try_write_register(addr, value)); }

    /**
     * @brief Reads one or more consecutive chip registers.
     *
     * Always fills the whole of @p data.
     *
     * @param addr 16-bit address of the first register.
     * @param data Buffer to receive the register values into (at most 256 bytes). Its size is
     *             the number of registers read.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` if @p data is too long
     *         for one frame.
     */
    void read_register(uint16_t addr, byte_span data) { unwrap(try_read_register(addr, data)); }

    /**
     * @brief Reads a fixed number of consecutive chip registers.
     *
     * @tparam N Number of registers to read. Must be between 1 and 256.
     * @param addr 16-bit address of the first register.
     * @return The register values.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * auto sync = radio.read_register<2>(0x0740); // LoRa sync word
     * @endcode
     */
    template<size_t N>
        requires(N > 0 && N <= 256)
    [[nodiscard]] std::array<uint8_t, N> read_register(uint16_t addr) {
        return unwrap(try_read_register<N>(addr));
    }

    /**
     * @brief Reads a single chip register.
     *
     * @param addr 16-bit register address.
     * @return The register value.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] uint8_t read_register(uint16_t addr) { return unwrap(try_read_register(addr)); }

    /**
     * @brief Writes the chip's data buffer at the specified offset.
     *
     * An access that runs past the end of the 256-byte buffer is not rejected. Only the size of
     * @p data is limited.
     *
     * @param offset Byte offset within the 256-byte chip buffer.
     * @param data   Bytes to write (at most 256).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` if @p data is larger
     *         than 256 bytes.
     */
    void write_buffer(uint8_t offset, byte_view data) { unwrap(try_write_buffer(offset, data)); }

    /**
     * @brief Reads the chip's data buffer at the specified offset.
     *
     * Always fills the whole of @p data. An access that runs past the end of the 256-byte
     * buffer is not rejected. Only the size of @p data is limited.
     *
     * @param offset Byte offset within the 256-byte chip buffer.
     * @param data   Buffer to receive into (at most 256 bytes). Its size is the number of bytes
     *               read.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` if @p data is larger
     *         than 256 bytes.
     */
    void read_buffer(uint8_t offset, byte_span data) { unwrap(try_read_buffer(offset, data)); }
#endif

    /**
     * @brief Sends a command opcode with parameter bytes.
     *
     * @param opcode Command opcode.
     * @param params Parameter bytes to send after the opcode (at most 259).
     * @return Success, or an error.
     * @retval invalid_arg @p params is too long for one frame.
     */
    [[nodiscard]] result<void> try_write_command(uint8_t opcode, byte_view params);

    /**
     * @brief Sends a command opcode with literal parameter bytes.
     *
     * @param opcode Command opcode.
     * @param params Parameter bytes to send after the opcode (at most 259).
     * @return Success, or an error.
     * @retval invalid_arg @p params is too long for one frame.
     */
    [[nodiscard]] result<void>
    try_write_command(uint8_t opcode, std::initializer_list<uint8_t> params) {
        return try_write_command(opcode, byte_view(params.begin(), params.size()));
    }

    /**
     * @brief Sends a command opcode and reads the response bytes.
     *
     * Always fills the whole of @p response.
     *
     * @param opcode   Command opcode.
     * @param response Buffer to receive the response bytes into (at most 259). Its size is the
     *                 number of bytes read.
     * @return Success, or an error.
     * @retval invalid_arg @p response is too long for one frame.
     */
    [[nodiscard]] result<void> try_read_command(uint8_t opcode, byte_span response);

    /**
     * @brief Sends a command opcode and reads a fixed number of response bytes.
     *
     * @tparam N Number of response bytes to read. Must be between 1 and 259.
     * @param opcode Command opcode.
     * @return The response bytes, or an error.
     */
    template<size_t N>
        requires(N > 0 && N <= 259)
    [[nodiscard]] result<std::array<uint8_t, N>> try_read_command(uint8_t opcode) {
        std::array<uint8_t, N> response{};
        return try_read_command(opcode, response).transform([&] { return response; });
    }

    /**
     * @brief Writes one or more consecutive chip registers.
     *
     * @param addr 16-bit address of the first register.
     * @param data Bytes to write (at most 257).
     * @return Success, or an error.
     * @retval invalid_arg @p data is too long for one frame.
     */
    [[nodiscard]] result<void> try_write_register(uint16_t addr, byte_view data);

    /**
     * @brief Writes literal bytes to one or more consecutive chip registers.
     *
     * @param addr 16-bit address of the first register.
     * @param data Bytes to write (at most 257).
     * @return Success, or an error.
     * @retval invalid_arg @p data is too long for one frame.
     */
    [[nodiscard]] result<void>
    try_write_register(uint16_t addr, std::initializer_list<uint8_t> data) {
        return try_write_register(addr, byte_view(data.begin(), data.size()));
    }

    /**
     * @brief Writes a single chip register.
     *
     * @param addr  16-bit register address.
     * @param value Byte to write.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_write_register(uint16_t addr, uint8_t value) {
        return try_write_register(addr, byte_view{&value, 1});
    }

    /**
     * @brief Reads one or more consecutive chip registers.
     *
     * Always fills the whole of @p data.
     *
     * @param addr 16-bit address of the first register.
     * @param data Buffer to receive the register values into (at most 256 bytes). Its size is
     *             the number of registers read.
     * @return Success, or an error.
     * @retval invalid_arg @p data is too long for one frame.
     */
    [[nodiscard]] result<void> try_read_register(uint16_t addr, byte_span data);

    /**
     * @brief Reads a fixed number of consecutive chip registers.
     *
     * @tparam N Number of registers to read. Must be between 1 and 256.
     * @param addr 16-bit address of the first register.
     * @return The register values, or an error.
     */
    template<size_t N>
        requires(N > 0 && N <= 256)
    [[nodiscard]] result<std::array<uint8_t, N>> try_read_register(uint16_t addr) {
        std::array<uint8_t, N> values{};
        return try_read_register(addr, values).transform([&] { return values; });
    }

    /**
     * @brief Reads a single chip register.
     *
     * @param addr 16-bit register address.
     * @return The register value, or an error.
     */
    [[nodiscard]] result<uint8_t> try_read_register(uint16_t addr) {
        uint8_t value = 0;
        return try_read_register(addr, byte_span{&value, 1}).transform([&] { return value; });
    }

    /**
     * @brief Writes the chip's data buffer at the specified offset.
     *
     * An access that runs past the end of the 256-byte buffer is not rejected. Only the size of
     * @p data is limited.
     *
     * @param offset Byte offset within the 256-byte chip buffer.
     * @param data   Bytes to write (at most 256).
     * @return Success, or an error.
     * @retval invalid_arg @p data is larger than 256 bytes.
     */
    [[nodiscard]] result<void> try_write_buffer(uint8_t offset, byte_view data);

    /**
     * @brief Reads the chip's data buffer at the specified offset.
     *
     * Always fills the whole of @p data. An access that runs past the end of the 256-byte
     * buffer is not rejected. Only the size of @p data is limited.
     *
     * @param offset Byte offset within the 256-byte chip buffer.
     * @param data   Buffer to receive into (at most 256 bytes). Its size is the number of bytes
     *               read.
     * @return Success, or an error.
     * @retval invalid_arg @p data is larger than 256 bytes.
     */
    [[nodiscard]] result<void> try_read_buffer(uint8_t offset, byte_span data);

    /// @cond INTERNAL
    struct state;
    /// @endcond

private:
    explicit sx126x(std::unique_ptr<state> s) noexcept;

    // radio::lora_transceiver customization hooks.
    [[nodiscard]] chip_mode do_current_mode() const noexcept override;
    [[nodiscard]] std::optional<quanta::electro::dbm> do_output_power() const noexcept override;
    [[nodiscard]] std::optional<lora_network> do_network() const noexcept override;
    [[nodiscard]] result<void> do_standby() override;
    [[nodiscard]] result<void> do_sleep() override;
    [[nodiscard]] result<void> do_start_listening() override;
    [[nodiscard]] result<void> do_start_listening(
        std::chrono::microseconds rx_period,
        std::chrono::microseconds sleep_period
    ) override;
    [[nodiscard]] result<idfxx::future<rx_info>> do_start_receive(byte_span buffer) override;
    [[nodiscard]] result<idfxx::future<cad_info>> do_start_channel_scan() override;
    [[nodiscard]] result<void> do_set_frequency(quanta::frequency::hertz hz) override;
    [[nodiscard]] result<void>
    do_set_output_power(quanta::electro::dbm power, ramp_time ramp) override;
    [[nodiscard]] result<void> do_set_modulation(lora_modulation mod) override;
    [[nodiscard]] result<void> do_set_packet_params(lora_packet_params params) override;
    [[nodiscard]] result<void> do_set_sync_word(lora_network network) override;
    [[nodiscard]] result<idfxx::future<void>> do_start_transmit(byte_view data) override;
    [[nodiscard]] result<rx_info> do_read_received(byte_span buffer) override;
    [[nodiscard]] result<void> do_probe() override;
    [[nodiscard]] result<packet_status> do_last_packet_status() override;
    [[nodiscard]] result<quanta::electro::centi_dbm> do_current_rssi() override;
    [[nodiscard]] result<reception> do_reception_state() override;
    [[nodiscard]] std::chrono::microseconds do_rx_duty_cycle_min_sleep() const noexcept override;

    std::unique_ptr<state> _state;
};

} // namespace idfxx::radio

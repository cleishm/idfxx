// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

// Private SX126x driver internals: opcodes, register addresses, per-variant
// PA-config tables, and the out-of-line driver state. Not part of the public
// API and not installed. Pure register encoders are in sx126x_codec.hpp.

#include "sx126x_codec.hpp"

#include <idfxx/event>
#include <idfxx/event_group>
#include <idfxx/flags>
#include <idfxx/gpio>
#include <idfxx/radio/sx126x.hpp>
#include <idfxx/spi/master>
#include <idfxx/task>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

namespace idfxx::radio::sx126x_internal {

// =============================================================================
// Opcodes
//
// Opcodes are listed in the DS_SX1261-2_V2.2 command tables (§11, tables
// 11-1..11-5) and each command is detailed in §13. The trailing reference on
// each line points at the command's subsection in §13.
// =============================================================================

// §13.1 Operational-mode commands.
inline constexpr uint8_t op_get_status = 0xC0;         // §13.5.1 GetStatus
inline constexpr uint8_t op_set_sleep = 0x84;          // §13.1.1 SetSleep
inline constexpr uint8_t op_set_standby = 0x80;        // §13.1.2 SetStandby
inline constexpr uint8_t op_set_tx = 0x83;             // §13.1.4 SetTx
inline constexpr uint8_t op_set_rx = 0x82;             // §13.1.5 SetRx
inline constexpr uint8_t op_set_rx_duty_cycle = 0x94;  // §13.1.7 SetRxDutyCycle
inline constexpr uint8_t op_set_cad = 0xC5;            // §13.1.8 SetCAD
inline constexpr uint8_t op_set_regulator_mode = 0x96; // §13.1.11 SetRegulatorMode
inline constexpr uint8_t op_calibrate = 0x89;          // §13.1.12 Calibrate
inline constexpr uint8_t op_calibrate_image = 0x98;    // §13.1.13 CalibrateImage
inline constexpr uint8_t op_set_pa_config = 0x95;      // §13.1.14 SetPaConfig

// §13.2 Register and buffer access.
inline constexpr uint8_t op_write_register = 0x0D; // §13.2.1 WriteRegister
inline constexpr uint8_t op_read_register = 0x1D;  // §13.2.2 ReadRegister
inline constexpr uint8_t op_write_buffer = 0x0E;   // §13.2.3 WriteBuffer
inline constexpr uint8_t op_read_buffer = 0x1E;    // §13.2.4 ReadBuffer

// §13.3 DIO and IRQ control.
inline constexpr uint8_t op_set_dio_irq_params = 0x08;    // §13.3.1 SetDioIrqParams
inline constexpr uint8_t op_get_irq_status = 0x12;        // §13.3.3 GetIrqStatus
inline constexpr uint8_t op_clear_irq_status = 0x02;      // §13.3.4 ClearIrqStatus
inline constexpr uint8_t op_get_device_errors = 0x17;     // §13.6.1 GetDeviceErrors
inline constexpr uint8_t op_clear_device_errors = 0x07;   // §13.6.2 ClearDeviceErrors
inline constexpr uint8_t op_set_dio2_as_rf_switch = 0x9D; // §13.3.5 SetDIO2AsRfSwitchCtrl
inline constexpr uint8_t op_set_dio3_as_tcxo_ctrl = 0x97; // §13.3.6 SetDIO3AsTCXOCtrl

// §13.4 RF, modulation and packet commands.
inline constexpr uint8_t op_set_rf_frequency = 0x86;     // §13.4.1 SetRfFrequency
inline constexpr uint8_t op_set_packet_type = 0x8A;      // §13.4.2 SetPacketType
inline constexpr uint8_t op_set_tx_params = 0x8E;        // §13.4.4 SetTxParams
inline constexpr uint8_t op_set_mod_params = 0x8B;       // §13.4.5 SetModulationParams
inline constexpr uint8_t op_set_packet_params = 0x8C;    // §13.4.6 SetPacketParams
inline constexpr uint8_t op_set_cad_params = 0x88;       // §13.4.7 SetCadParams
inline constexpr uint8_t op_set_buffer_base_addr = 0x8F; // §13.4.8 SetBufferBaseAddress

// §13.5 Communication status.
inline constexpr uint8_t op_get_rx_buffer_status = 0x13; // §13.5.2 GetRxBufferStatus
inline constexpr uint8_t op_get_packet_status = 0x14;    // §13.5.3 GetPacketStatus
inline constexpr uint8_t op_get_rssi_inst = 0x15;        // §13.5.4 GetRssiInst

// Packet type (§13.4.2 SetPacketType, table 13-38).
inline constexpr uint8_t packet_type_lora = 0x01;

// Standby clock source (§13.1.2 SetStandby, table 13-4).
inline constexpr uint8_t stdby_rc = 0x00;
inline constexpr uint8_t stdby_xosc = 0x01;

// Sleep config bits (§13.1.1 SetSleep, table 13-2).
inline constexpr uint8_t sleep_warm_start = 0b0000'0100; // bit 2: retain config

// Calibrate all blocks: RC64k, RC13M, PLL, ADC ×3, image (§13.1.12, table 13-18).
inline constexpr uint8_t calibrate_all = 0x7F;

// =============================================================================
// Register addresses (DS_SX1261-2_V2.2, §12 table 12-1; errata §15)
// =============================================================================

// LoRa sync-word register address (16-bit value, MSB first; table 12-1).
inline constexpr uint16_t reg_lora_sync_word_msb = 0x0740;

// Errata / tuning registers (addresses from table 12-1; the errata bit
// definitions are in §15).
inline constexpr uint16_t reg_retention_list = 0x029F;  // registers kept in warm sleep (§9.6)
inline constexpr uint16_t reg_rtc_control = 0x0902;     // §15.3 stops the receive timer
inline constexpr uint16_t reg_event_mask = 0x0944;      // §15.3 clears the timeout event
inline constexpr uint16_t reg_iq_polarity = 0x0736;     // §15.4 inverted-IQ optimization
inline constexpr uint16_t reg_tx_modulation = 0x0889;   // §15.1 BW500 modulation quality
inline constexpr uint16_t reg_rx_gain = 0x08AC;         // Rx gain (§9.6, table 9-3)
inline constexpr uint16_t reg_tx_clamp_config = 0x08D8; // §15.2 antenna-mismatch Tx clamp

inline constexpr uint8_t event_mask_timeout_bit = 0x02;  // §15.3: bit 1 of reg_event_mask
inline constexpr uint8_t iq_polarity_bit = 0x04;         // §15.4: bit 2 of reg_iq_polarity
inline constexpr uint8_t tx_modulation_bw500_bit = 0x04; // §15.1: bit 2 of reg_tx_modulation
inline constexpr uint8_t rx_gain_boosted = 0x96; // table 9-3: Rx boosted gain (best sensitivity)
inline constexpr uint8_t tx_clamp_bits = 0x1E;   // §15.2: bits 4..1 of reg_tx_clamp_config

// =============================================================================
// PA-config table (one row per chip variant)
// =============================================================================

// The four SetPaConfig parameter bytes (DS §13.1.14, table 13-20).
struct pa_config_row {
    uint8_t pa_duty_cycle;
    uint8_t hp_max;
    uint8_t device_sel; // 0 = SX1262/SX1268 (high-power PA), 1 = SX1261 (low-power PA)
    uint8_t pa_lut;     // reserved, always 0x01
};

/// Output-power limits for a chip variant (DS §13.4.4 SetTxParams). The
/// SX1261's +15 dBm is reached via the table 13-21 PA row, not a SetTxParams
/// byte (see tx_power_config_for).
struct power_limits {
    int8_t min_dbm;
    int8_t max_dbm;
};

[[nodiscard]] constexpr power_limits power_limits_for(sx126x::chip_variant v) noexcept {
    if (v == sx126x::chip_variant::sx1261) {
        return {.min_dbm = -17, .max_dbm = 15};
    }
    return {.min_dbm = -9, .max_dbm = 22}; // SX1262 / SX1268
}

/// Returns whether the chip variant can tune to a frequency. The synthesizer of
/// the SX1261 and SX1262 covers 150-960 MHz (table 3-7). The SX1268 covers
/// 410-810 MHz.
[[nodiscard]] constexpr bool frequency_supported(sx126x::chip_variant v, uint64_t hz) noexcept {
    if (v == sx126x::chip_variant::sx1268) {
        return hz >= 410'000'000 && hz <= 810'000'000;
    }
    return hz >= 150'000'000 && hz <= 960'000'000;
}

/// Highest output power for which the SX1261 needs no more than the PA duty
/// cycle that is safe at every frequency.
inline constexpr int8_t sx1261_max_dbm_any_frequency = 14;

/// Returns whether the SX1261 can use the PA duty cycle of +15 dBm at a
/// frequency. Below 400 MHz, a duty cycle above 0x04 can damage the chip
/// (§13.1.14). The datasheet does not name a limit for 400 MHz itself.
[[nodiscard]] constexpr bool allows_high_pa_duty(uint64_t hz) noexcept {
    return hz > 400'000'000;
}

/// PA config plus the SetTxParams power byte that produces a requested output
/// power. The dBm must already be validated against power_limits_for().
struct tx_power_config {
    pa_config_row pa;
    int8_t power_byte;
};

/// Returns the PA configuration and SetTxParams power byte for a requested
/// output power (DS §13.1.14.1, table 13-21 "PA Operating Modes with Optimal
/// Settings"). The SX1262/SX1268 high-power PA uses its maximum-power row and
/// trims via SetTxParams. The SX1261's SetTxParams accepts only -17..+14
/// (§13.4.4); +15 dBm requires the high-duty-cycle PA row with a +14 power byte.
[[nodiscard]] constexpr tx_power_config
tx_power_config_for(sx126x::chip_variant v, int8_t dbm) noexcept {
    if (v == sx126x::chip_variant::sx1261) {
        if (dbm >= 15) {
            return {
                .pa = {.pa_duty_cycle = 0x06, .hp_max = 0x00, .device_sel = 0x01, .pa_lut = 0x01},
                .power_byte = 14
            };
        }
        return {
            .pa = {.pa_duty_cycle = 0x04, .hp_max = 0x00, .device_sel = 0x01, .pa_lut = 0x01},
            .power_byte = dbm
        };
    }
    // SX1262 / SX1268 high-power PA, +22 dBm row.
    return {
        .pa = {.pa_duty_cycle = 0x04, .hp_max = 0x07, .device_sel = 0x00, .pa_lut = 0x01},
        .power_byte = dbm
    };
}

/// True for the high-power PA variants (SX1262/SX1268) that the §15.2 Tx-clamp
/// errata workaround targets.
[[nodiscard]] constexpr bool is_high_power(sx126x::chip_variant v) noexcept {
    return v != sx126x::chip_variant::sx1261;
}

// =============================================================================
// IRQ masks (SetDioIrqParams, §13.3.1)
// =============================================================================

/// Default IRQ mask routed to DIO1, used when config::dio1_mask is unset. The
/// chip `timeout` IRQ is intentionally excluded: the driver manages tx/rx
/// timeouts in software (SetTx/SetRx are always issued with no chip timeout),
/// so it never fires.
inline constexpr irq_flags default_irq_mask = irq_flag::tx_done | irq_flag::rx_done |
    irq_flag::preamble_detected | irq_flag::crc_err | irq_flag::header_err | irq_flag::cad_done |
    irq_flag::cad_detected;

/// IRQs that the chip records whatever config::dio1_mask routes to DIO1: every
/// IRQ that the driver handles, plus header_valid for the reception state. The
/// worker's poll finds a recorded IRQ that is not on DIO1, so operations
/// complete and reception_state() stays correct with any DIO1 mask.
inline constexpr irq_flags recorded_irq_mask = default_irq_mask | irq_flag::header_valid;

/// Longest BUSY pulse of a chip that is receiving, such as its handling of an
/// internal IRQ. observe_irqs() waits this long while `mu` is held, and
/// reception_state() waits this long before it reads the chip.
inline constexpr std::chrono::microseconds observe_busy_limit{500};

/// BUSY that stays high longer than this after observe_irqs() reads the IRQ
/// register means that the read reached a chip in a sleep window, and that the
/// reply holds no valid bits. An awake chip answers a read without a long BUSY
/// pulse.
inline constexpr std::chrono::microseconds sleeping_reply_limit{50};

// =============================================================================
// Driver state
// =============================================================================

/// Largest SPI frame that the driver stages: 4-byte register header + 256-byte
/// payload. Every transfer buffer has this size, so reads/writes are never
/// silently truncated.
inline constexpr size_t max_frame = 260;

/// Size of the chip's data buffer. This is the most that a single
/// WriteBuffer/ReadBuffer may transfer.
inline constexpr size_t data_buffer_size = 256;

/// High-level driver activity, distinct from the chip's hardware mode.
enum class driver_activity : uint8_t {
    idle,
    tx_in_flight,
    rx_single,
    rx_continuous,
    cad_scan, ///< Blocking channel scan. The worker completes a waiter on cad_done.
};

/// Single-bit event group used to signal async-operation completion from the
/// worker task.
enum class completion_bit : uint32_t {
    done = 1u << 0,
};

} // namespace idfxx::radio::sx126x_internal

template<>
inline constexpr bool idfxx::enable_flags_operators<idfxx::radio::sx126x_internal::completion_bit> =
    true;

namespace idfxx::radio::sx126x_internal {

/// An event that waits for the worker to post it.
struct pending_event {
    enum class kind : uint8_t { tx_done, rx_done, crc_error, cad_done, preamble_detected };
    kind what;
    rx_info received{};        ///< Only for rx_done.
    bool cad_detected = false; ///< Only for cad_done.
};

/// Completion latch for one async data-path operation (transmit, single-shot
/// receive, or channel scan). It is heap-allocated per operation. The driver
/// state holds it while the operation is in flight, and every future given to
/// the caller shares it. A future that outlives the operation, or the driver
/// itself, therefore still observes the result. The event group wakes every
/// future copy. `done` is a cheap completion check for futures that does not
/// consume the event.
struct op_latch {
    idfxx::event_group<completion_bit> eg;
    std::atomic<bool> done{false};
    std::error_code error{};   ///< Operation error, empty on success (written before `done`).
    rx_info rx{};              ///< Receive result (written before `done`, read after).
    bool cad_detected = false; ///< Channel-scan result (written before `done`, read after).
    byte_span rx_target{};     ///< Caller's buffer (single-shot receive only). Cleared on cancel.

    /// Publishes the operation result and wakes every waiter. The result
    /// fields (`rx`, `cad_detected`) must be written before this is called.
    /// Callers serialize completion under the driver state's mutex.
    void complete(std::error_code ec = {}) noexcept {
        error = ec;
        done.store(true, std::memory_order_release);
        eg.set(completion_bit::done);
    }
};

} // namespace idfxx::radio::sx126x_internal

namespace idfxx::radio {

/// Out-of-line driver state. One per sx126x instance. It is allocated on the
/// heap, so the public type stays cheap to move and the worker task and DIO1
/// ISR see a stable address.
struct sx126x::state {
    sx126x::config cfg;
    spi::master_device device;

    // Declared before `worker` so that, even absent the explicit teardown in
    // ~state, the ISR is removed before the worker is joined.
    gpio::unique_isr_handle dio1_isr;
    std::optional<task> worker;

    std::mutex mu;

    // Serializes raw chip SPI access (the BUSY wait + transfer sequence in
    // transfer()/transmit()) between API callers and the worker task. It is a
    // dedicated leaf-level mutex. `mu` cannot be used, because the worker's
    // drain path holds it across read_buffer(). spi_device_acquire_bus() cannot
    // be used either. It does not provide mutual exclusion between threads that
    // share one device handle: it returns an error, and a polling transaction
    // in flight on the same device makes it fail.
    std::mutex spi_mu;

    // IRQs that a caller of observe_irqs() handled but could not clear.
    // Guarded by `spi_mu`. observe_irqs() leaves them out of the bits that it
    // reports as new, and every clear of a bit removes it.
    sx126x_internal::irq_flags uncleared;

    // Held across a whole start of an operation or a listen, and across every
    // other call that sends a command to the chip, so that none of them can come
    // between the commands of another. Taken before `service_mu` and `mu`. The worker never takes
    // it.
    std::mutex mode_mu;

    // Held by the worker from its read of the IRQs until it has handled them,
    // and has queued their events in order. Standby and sleep hold it too, so
    // that the worker sends no command between or after theirs for IRQs that it
    // read before.
    // Taken after `mode_mu` and before `mu`.
    std::mutex service_mu;

    // Whether the worker leaves the chip alone, so that a received packet
    // stays pending in the chip with DIO1 high. Set under `service_mu` by
    // sx126x_stop_servicing(), and by make() for a warm start. Cleared by
    // resume_servicing().
    std::atomic<bool> leave_pending{false};

    // Whether the destructor has started, so that the DIO1 interrupt stays
    // disabled once its handler is removed. Guarded by `service_mu`.
    bool closing = false;

    // Whether the chip raises DIO1 only for the IRQs in `pending_irqs`, as in a
    // leave_pending listen, rather than for the IRQs in dio1_mask(). Written
    // under `mode_mu`. The worker and reception_state() read it without the
    // mutex.
    std::atomic<bool> dio1_narrowed{false};
    std::atomic<uint16_t> pending_irqs{
        idfxx::to_underlying(sx126x_internal::irq_flags{sx126x_internal::irq_flag::rx_done})
    };

    // Whether wait_busy_waking() has woken the chip since the warm start, since
    // the leave_pending listen started, or since the last SetSleep. The
    // destructor then checks whether the chip still listens, or puts it to
    // sleep again.
    std::atomic<bool> woke_chip{false};

    // Events that the worker has not posted yet, oldest first. Guarded by `mu`.
    // The worker does not wait while the event queue is full: it must complete
    // operations, and it must stop when the task that empties the queue destroys
    // the driver. The limit is larger than the receive FIFO, so the rx_done
    // events of the packets in the FIFO are normally kept.
    static constexpr size_t max_pending_events = 8;
    std::vector<sx126x_internal::pending_event> pending_events;
    // Whether the driver has logged that it dropped an event. It logs this once
    // until it has posted all the queued events. Guarded by `mu`.
    bool event_drop_logged = false;

    /// Makes DIO1 a digital input. A wake from sleep can leave the pad routed
    /// to the RTC controller, and held. Its level and edges then do not reach
    /// the digital GPIO.
    [[nodiscard]] result<void> route_dio1();

    /// Enables the DIO1 interrupt, which the ISR disables each time that it runs.
    /// Returns false, and leaves the interrupt disabled, while DIO1 is high: the
    /// IRQs must be cleared first. No-op while the worker leaves the chip alone.
    /// Requires `service_mu` held.
    [[nodiscard]] bool enable_dio1_interrupt();

    /// Lets the worker service the chip again after sx126x_stop_servicing().
    /// No-op if servicing has not stopped. Notifies the worker, because an IRQ
    /// that is already on DIO1 raises no new edge.
    void resume_servicing();

    // Read lock-free by current_mode(). Written only by set_mode().
    std::atomic<chip_mode> mode{chip_mode::stdby};
    sx126x_internal::driver_activity driver_state = sx126x_internal::driver_activity::idle;

    // How far the reception of an arriving packet has progressed. Guarded by
    // `mu`. Valid only while `mode` is rx: every start of a receive resets it.
    // observe_irqs() updates it, for the worker and for reception_state().
    sx126x_internal::reception_progress rx_progress{};

    /// Records the chip mode and drives the RF-switch pins to match it. Requires
    /// `mu` held.
    void set_mode(chip_mode new_mode) noexcept;

    /// Records that no operation or listen is in progress, with the chip in
    /// `parked`. Requires `mu` held. The caller detaches `active_op`.
    void set_idle(chip_mode parked) noexcept;

    /// Start-up time of the TCXO, or zero without one.
    [[nodiscard]] std::chrono::microseconds tcxo_startup() const noexcept {
        return cfg.tcxo ? cfg.tcxo->startup : std::chrono::microseconds{0};
    }

    /// IRQs that raise DIO1: config::dio1_mask, or the driver default. The
    /// worker posts the preamble_detected event only when that IRQ is in this
    /// mask.
    [[nodiscard]] sx126x_internal::irq_flags dio1_mask() const noexcept {
        return cfg.dio1_mask.value_or(sx126x_internal::default_irq_mask);
    }

    /// IRQs that raise DIO1 now: `pending_irqs` in a leave_pending listen, and
    /// otherwise the IRQs in dio1_mask().
    [[nodiscard]] sx126x_internal::irq_flags routed_dio1_mask() const noexcept {
        return dio1_narrowed ? sx126x_internal::irq_flags{pending_irqs.load()} : dio1_mask();
    }

    // Time of the latest DIO1 rising edge since the IRQs on DIO1 were last
    // reset, in esp_timer microseconds, or no_edge. The DIO1 ISR writes it,
    // and forget_dio1_edge() resets it. observe_irqs() reports it, to find
    // the time at which a received packet ended.
    std::atomic<int64_t> dio1_edge_us{sx126x_internal::no_edge};

    /// Forgets the DIO1 edge time when the IRQs on DIO1 are reset: by a clear,
    /// by a sleep, or when the ISR is installed. An edge before the reset was
    /// raised by an IRQ that a later read does not hold. Requires `spi_mu`
    /// held, so that no reset comes between observe_irqs()'s load of the edge
    /// and its read.
    void forget_dio1_edge() noexcept { dio1_edge_us.store(sx126x_internal::no_edge); }

    // Sleep window of the duty-cycled receive that this driver armed, in us. It
    // is 0 when none is armed. Written under `mu`. Read lock-free by
    // wait_busy_waking().
    std::atomic<uint32_t> duty_sleep_us{0};

    // Whether a cold sleep has lost the chip's configuration. wake_chip() then
    // restores it. Guarded by `mode_mu`.
    bool config_lost = false;

    // Whether the receive timer of a duty-cycled listen can still run in the
    // chip. The chip does not stop it when a packet ends the listen (errata
    // §15.3), and it could end a later operation. Guarded by `mode_mu`.
    bool rx_timer_may_run = false;

    // Whether the chip is in standby with the crystal oscillator. Written under
    // `mode_mu`.
    bool standby_xosc = false;

    // SX1261 only: whether the PA can have the duty cycle of +15 dBm, and
    // whether the frequency forbids that duty cycle, or is unknown. Guarded by `mode_mu`.
    bool high_pa_duty = false;
    bool high_pa_duty_forbidden = false;

    // Whether the connected RF-switch pins support pad hold. Set once by make()
    // before the worker starts. When it is false, sx126x_set_rf_switch() only
    // drives the levels.
    bool rf_hold = false;

    // Most-recent packet params written via set_packet_params. Transmit
    // re-issues these with an updated payload length, so it never overwrites
    // the caller's header/CRC/IQ choices. Written under both `mode_mu` and `mu`,
    // and read under either of them. The worker reads it under `mu` for the time
    // of a preamble stage.
    lora_packet_params last_packet_params{};

    // Most-recent modulation written. A warm start keeps the modulation that the
    // chip already has, so it is std::nullopt until set_modulation. Written under
    // both `mode_mu` and `mu`, and read under either of them. The worker reads it
    // under `mu` for the receive time of a packet.
    std::optional<lora_modulation> last_modulation;

    // The other settings that the driver has written, as last_modulation. After a
    // cold sleep, apply_config() writes them again. The carrier frequency is in
    // Hz, and only `mode_mu` guards it.
    struct tx_power {
        int8_t level;
        ramp_time ramp;
    };
    std::optional<uint64_t> frequency;
    std::optional<tx_power> output_power;
    std::optional<uint16_t> sync_word;
    std::optional<sx126x::cad_params> cad;

    /// Updates `rx_progress` after a read of the IRQ register that found the
    /// bits `irqs` set and cleared the bits `cleared`. Requires `mu` held.
    void advance_reception(sx126x_internal::irq_flags irqs, sx126x_internal::irq_flags cleared);

    // Band of the most recent CalibrateImage, so retuning within the same band
    // (e.g. frequency hopping) skips the redundant recalibration. Cleared on
    // cold sleep, which loses the chip's calibration.
    std::optional<sx126x_internal::image_cal_band> cal_band;

    // Received-packet FIFO. The worker fills it on rx_done, and read_received
    // drains it, oldest first. It holds only packets that arrive while
    // listening, or that the chip received on its own (adopt_pending). A
    // single-shot receive delivers straight into the caller's buffer and never
    // queues. CRC-failed packets are discarded. The FIFO is a small ring rather
    // than a single cache, because the consumer runs on the event loop. A slow
    // handler elsewhere on that loop must delay delivery, not lose packets.
    // LoRa airtime limits the arrival rate, so a few slots can hold the packets
    // that arrive during a consumer stall of several packet times. On overflow,
    // the oldest packet is dropped, because the newest is the one still worth
    // acting on. `mu` guards the ring.
    struct rx_slot {
        rx_info info{};
        std::array<std::byte, 256> buf{};
    };
    static constexpr size_t rx_ring_slots = 4;
    std::array<rx_slot, rx_ring_slots> rx_ring{};
    size_t rx_ring_head = 0;  ///< Oldest undelivered slot.
    size_t rx_ring_count = 0; ///< Filled slots.

    // Latch for the in-flight async data-path operation (transmit, single-shot
    // receive, or channel scan). It is null when none is in flight. `mu`
    // guards it together with driver_state. The code that starts the operation
    // installs the latch. Exactly one of these detaches and completes it: the
    // worker (on the completion IRQ) or a cancellation path (standby, sleep,
    // teardown). Futures keep the latch alive through their own shared_ptr
    // copies.
    std::shared_ptr<sx126x_internal::op_latch> active_op;

    explicit state(spi::master_device dev, sx126x::config c)
        : cfg(std::move(c))
        , device(std::move(dev)) {}

    ~state();

    state(const state&) = delete;
    state& operator=(const state&) = delete;

    // =========================================================================
    // SPI I/O. These methods are the only implementation of the BUSY-wait +
    // transfer sequence, apart from observe_irqs(), which sends no frame while
    // BUSY is high. They are shared by the public API (sx126x.cpp) and the
    // worker (sx126x_isr.cpp). Each method takes `spi_mu` first, then waits BUSY
    // low, then transfers, so the BUSY check and the transaction are atomic with
    // respect to the lock.
    // =========================================================================

    /// Waits for BUSY to go low. Must be called with `spi_mu` held by the
    /// transfer primitives. Safe to call on its own after reset, where no
    /// transfer immediately follows.
    [[nodiscard]] result<void> wait_busy();

    /// wait_busy(), but first wakes the chip if it is asleep. In SLEEP mode,
    /// including the sleep phases of a duty-cycled receive, BUSY idles high
    /// and only an NSS falling edge wakes the chip. A bare BUSY wait can
    /// therefore never succeed. If BUSY is still high after the longest
    /// processing time, the chip is taken as "asleep", without a warning. The
    /// longest processing time is Calibrate plus any TCXO start-up, plus the
    /// sleep window of a duty cycle that this driver armed, capped at
    /// `busy_timeout`. A GetStatus frame is then clocked to provide the NSS
    /// edge (a sleeping chip ignores its content). Then wait_busy() runs with
    /// the full timeout and logs only if that fails. Requires `spi_mu` held.
    [[nodiscard]] result<void> wait_busy_waking();

    /// Full-duplex transfer of equal-length tx/rx buffers.
    [[nodiscard]] result<void> transfer(byte_view tx, byte_span rx);
    /// Half-duplex transmit.
    [[nodiscard]] result<void> transmit(byte_view tx);

    /// Single-opcode command, no parameters.
    [[nodiscard]] result<void> command(uint8_t opcode);
    /// Opcode + one parameter byte.
    [[nodiscard]] result<void> command1(uint8_t opcode, uint8_t param);
    /// Opcode + parameter bytes.
    [[nodiscard]] result<void> write_command(uint8_t opcode, byte_view params);
    /// Opcode + 1-byte turnaround, then reads `response` bytes.
    [[nodiscard]] result<void> read_command(uint8_t opcode, byte_span response);
    /// Writes bytes to a 16-bit register address.
    [[nodiscard]] result<void> write_register(uint16_t addr, byte_view data);
    /// Reads bytes from a 16-bit register address.
    [[nodiscard]] result<void> read_register(uint16_t addr, byte_span data);
    /// Writes bytes to the chip's data buffer at an offset.
    [[nodiscard]] result<void> write_buffer(uint8_t offset, byte_view data);
    /// Reads bytes from the chip's data buffer at an offset.
    [[nodiscard]] result<void> read_buffer(uint8_t offset, byte_span data);

    /// read_command() without the BUSY wait. Requires `spi_mu` held and BUSY
    /// low.
    [[nodiscard]] result<void> read_command_ready(uint8_t opcode, byte_span response);
    /// read_command_ready() without taking the bus. Requires `spi_mu` held,
    /// the bus held (`std::lock_guard bus(device)`) and BUSY low. Returns the
    /// status byte that the chip sends after the opcode.
    [[nodiscard]] result<uint8_t> read_command_held(uint8_t opcode, byte_span response);

    /// Clears the given chip IRQ bits.
    [[nodiscard]] result<void> clear_irq_status(sx126x_internal::irq_flags mask);
    /// Longest time that an awake chip holds BUSY high: the longest processing
    /// time plus any TCXO start-up. BUSY that stays high longer means that
    /// the chip is asleep.
    [[nodiscard]] std::chrono::microseconds awake_busy_limit() const noexcept;

    /// Waits at most `limit` for BUSY low, without waking the chip. Returns
    /// false when BUSY stays high: the chip is asleep, for example in a sleep
    /// window of a duty-cycled listen, or still busy. Call it without `mu`
    /// held, so that the wait does not block other callers.
    [[nodiscard]] bool wait_awake(std::chrono::microseconds limit);

    /// The result of observe_irqs().
    struct irq_observation {
        /// The IRQ bits that the chip recorded and that no earlier caller
        /// handled: the bits read without the bits in `uncleared`.
        sx126x_internal::irq_flags fresh;
        /// Whether bits that a caller handled are still set, because their
        /// clear did not happen. The caller tries again later.
        bool clear_pending = false;
        /// Time of the DIO1 edge that rx_done raised, or no_edge if rx_done
        /// is not set or did not raise the latest edge.
        int64_t rx_edge_us = sx126x_internal::no_edge;
    };

    /// Reads the IRQ register for the reception state, without waking the
    /// chip. Requires `mu` held. Waits at most `limit` for BUSY low, and
    /// returns std::nullopt without a change if BUSY stays high. Otherwise
    /// reads the IRQ register, clears the bits read that are in `clear_mask`
    /// in the same hold of `spi_mu`, and updates `rx_progress` from the bits
    /// read. The update can expire a preamble stage. The bits in `clear_mask`
    /// count as handled by the caller: a bit whose clear does not happen goes
    /// into `uncleared`. If the read reaches a chip that has just gone to sleep
    /// in a duty-cycled listen, the reply holds no valid bits: the call
    /// discards them and returns std::nullopt.
    [[nodiscard]] result<std::optional<irq_observation>>
    observe_irqs(sx126x_internal::irq_flags clear_mask, std::chrono::microseconds limit);

    /// Whether the chip has started a receive: BUSY stays high for longer than
    /// awake_busy_limit() (a sleep window of a duty-cycled listen), or the
    /// status byte reports RX. A read that fails also counts as receiving.
    /// Requires `mu` held. Does not wake the chip.
    [[nodiscard]] bool chip_listening();

    /// As chip_listening(), but returns the error of a read that fails.
    [[nodiscard]] result<bool> try_chip_listening();
};

// External-linkage helpers that sx126x.cpp and sx126x_isr.cpp share.

// Drives the external RF-switch GPIOs (config rxen/txen) to match the requested
// chip mode, as sx126x_internal::rf_switch_for() describes, and holds or
// releases them. No-op on unconnected pins. Defined in sx126x.cpp.
void sx126x_set_rf_switch(sx126x::state& s, chip_mode mode) noexcept;

// The body of the worker task. Defined in sx126x_isr.cpp.
void sx126x_worker_fn(task::self& self, sx126x::state& s);

// The DIO1 interrupt handler. `arg` is the driver state. Defined in
// sx126x_isr.cpp.
void sx126x_dio1_isr_thunk(void* arg);

// Reads one received packet out of the chip. Defined in sx126x_isr.cpp.
[[nodiscard]] result<rx_info>
sx126x_drain_received(sx126x::state& s, bool crc_failed, int64_t edge_us);

// Stops the worker's servicing of the chip, until state::resume_servicing().
// Waits for the worker to handle the IRQs that it has read, then handles the
// IRQs that are still set. The worker posts their events. Requires the chip in
// standby, and `mode_mu` held. When it fails, servicing has stopped, and the
// caller resumes it. Defined in sx126x_isr.cpp.
[[nodiscard]] result<void> sx126x_stop_servicing(sx126x::state& s);

} // namespace idfxx::radio

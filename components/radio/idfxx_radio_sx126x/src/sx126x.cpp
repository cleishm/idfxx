// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "sx126x_internal.hpp"

#include <idfxx/future>
#include <idfxx/radio/sx126x>
#include <idfxx/sched>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <driver/rtc_io.h>
#include <esp_log.h>
#include <memory>
#include <mutex>
#include <optional>
#include <soc/gpio_struct.h>
#include <tuple>
#include <utility>

using namespace std::chrono_literals;

namespace idfxx::radio {

namespace internal = sx126x_internal;

namespace {

constexpr const char* TAG = "idfxx::radio::sx126x";

using internal::recorded_irq_mask;

// The codec's raw IRQ bits must match the public flag values.
static_assert(internal::irq_bit_rx_done == std::to_underlying(sx126x::irq_flag::rx_done));
static_assert(
    internal::irq_bit_preamble_detected == std::to_underlying(sx126x::irq_flag::preamble_detected)
);
static_assert(internal::irq_bit_header_valid == std::to_underlying(sx126x::irq_flag::header_valid));
static_assert(internal::irq_bit_header_err == std::to_underlying(sx126x::irq_flag::header_err));
static_assert(internal::irq_bit_crc_err == std::to_underlying(sx126x::irq_flag::crc_err));
static_assert(internal::irq_bit_timeout == std::to_underlying(sx126x::irq_flag::timeout));

// SX126x sync-word register values for the standard LoRa networks.
constexpr uint16_t sync_word_public = 0x3444;
constexpr uint16_t sync_word_private = 0x1424;

// Completes and detaches the in-flight async-op latch (if any) with
// `std::errc::operation_canceled`. It first drops the reference to the
// caller's receive buffer, so that the worker can never write to it afterward.
// Must be called with s.mu held.
void cancel_active_op(sx126x::state& s) {
    if (auto latch = std::move(s.active_op)) {
        latch->rx_target = {};
        latch->complete(std::make_error_code(std::errc::operation_canceled));
    }
}

// Sets the driver activity to idle and parks the chip-mode bookkeeping and RF
// switch in `parked`. Cancels the operation that is in flight, if any.
// Must be called with s.mu held.
void park_idle(sx126x::state& s, chip_mode parked) {
    s.driver_state = internal::driver_activity::idle;
    s.set_mode(parked);
    s.duty_sleep_us = 0;
    cancel_active_op(s);
}

// Unwinds a one-shot operation that failed to start. Requires `mode_mu` held
// since claim_data_path(), so that no other operation has started. The worker
// services the chip while a one-shot operation is in flight, so there is no
// servicing to resume.
void abandon_op(sx126x::state& s) {
    std::lock_guard g(s.mu);
    park_idle(s, chip_mode::stdby);
}

// SetDioIrqParams (§13.3.1). The chip records every IRQ that the driver
// handles and raises DIO1 only for the IRQs in `dio1`. An IRQ raises DIO1 only
// if the chip also records it (§13.3.2.1), so the chip also records the IRQs in
// the configured DIO1 mask.
result<void> write_irq_params(sx126x::state& s, uint16_t dio1) {
    return s.write_command(
        internal::op_set_dio_irq_params,
        internal::pack_dio_irq_params(recorded_irq_mask | s.dio1_mask(), dio1)
    );
}

// Routes the IRQs of the configured mask to DIO1 again after a leave_pending
// listen, which routes only rx_done. Requires `mode_mu` held, and the chip in
// standby. After a failure, the next call tries again.
result<void> restore_dio1_mask(sx126x::state& s) {
    if (!s.dio1_rx_done_only) {
        return {};
    }
    auto r = write_irq_params(s, s.dio1_mask());
    if (r) {
        s.dio1_rx_done_only = false;
    }
    return r;
}

// Writes the boosted-RX gain register (reg_rx_gain, table 9-3) before a
// receive, if requested. The chip keeps it in warm sleep and in the sleep
// windows of a duty-cycled listen only while the register is in the retention
// list, which a cold start writes. A chip that an older driver configured does
// not have it there, so refresh the gain before every SetRx.
result<void> apply_rx_boost(sx126x::state& s) {
    if (!s.cfg.rx_boost) {
        return {};
    }
    std::array<uint8_t, 1> gain{internal::rx_gain_boosted};
    return s.write_register(internal::reg_rx_gain, gain);
}

result<void> apply_default_config(sx126x::state& s);

// Wakes a chip that the driver has put to sleep, before a command that needs it
// awake, and records that it is in standby. After a cold sleep, it also writes
// the driver's defaults again. No-op for a chip that does not sleep. Requires
// `mode_mu` held.
result<void> wake_chip(sx126x::state& s) {
    if (s.mode != chip_mode::sleep && !s.config_lost) {
        return {};
    }
    auto r = s.config_lost ? apply_default_config(s)
                           : s.command1(internal::op_set_standby, internal::stdby_rc);
    if (!r) {
        return r;
    }
    s.config_lost = false;
    std::lock_guard g(s.mu);
    s.set_mode(chip_mode::stdby);
    return {};
}

// Prepares the chip for an operation that is not a listen, when the chip can
// still raise DIO1 only for rx_done. This is the case after a warm start, or
// after an earlier restore of the DIO1 mask failed. The chip can still listen,
// so stop it. A packet that it holds goes into the receive FIFO, because the new
// operation would overwrite it in the chip. No-op in a leave_pending listen that
// this driver started: the operation then fails, as in any listen. Requires
// `mode_mu` held.
result<void> take_over_chip(sx126x::state& s) {
    if (!s.dio1_rx_done_only) {
        return {};
    }
    {
        std::lock_guard g(s.mu);
        if (s.driver_state != internal::driver_activity::idle) {
            return {};
        }
    }
    auto r = s.command1(internal::op_set_standby, internal::stdby_rc);
    if (r) {
        r = sx126x_stop_servicing(s);
    }
    if (r) {
        r = restore_dio1_mask(s);
    }
    s.resume_servicing();
    return r;
}

// Stops the receive timer of an earlier duty-cycled listen (errata §15.3). The
// chip does not stop it when a packet ends the listen, and the timer could then
// end the next operation. §15.3 names only packets without a header, but Semtech's
// driver does this after every receive with a timer. The pseudo-code in §15.3
// gives another address for the RTC register. Its text and table 12-1 give the
// address that is used here. Requires `mode_mu` held, and the chip in standby.
result<void> stop_rx_timer(sx126x::state& s) {
    if (!s.rx_timer_may_run) {
        return {};
    }
    std::array<uint8_t, 1> value{0x00};
    if (auto e = s.write_register(internal::reg_rtc_control, value); !e) {
        return e;
    }
    if (auto e = s.read_register(internal::reg_event_mask, value); !e) {
        return e;
    }
    value[0] |= internal::event_mask_timeout_bit;
    if (auto e = s.write_register(internal::reg_event_mask, value); !e) {
        return e;
    }
    s.rx_timer_may_run = false;
    return {};
}

// Claims the data path for a new one-shot operation (idle -> `activity`) and
// arms the operation latch, in a single critical section. When the caller
// supplies a receive buffer, the latch records it. The single critical section
// keeps the invariant that ties active_op, driver_state, and mode together
// true at every observable point. Requires `mode_mu` held. The caller holds it
// until the command that starts the operation has been sent, so that a standby
// or sleep waits for the start.
result<std::shared_ptr<internal::op_latch>> claim_data_path(
    sx126x::state& s,
    internal::driver_activity activity,
    chip_mode mode,
    byte_span rx_target = {}
) {
    if (auto e = take_over_chip(s); !e) {
        return error(e.error());
    }
    if (auto e = wake_chip(s); !e) {
        return error(e.error());
    }
    auto latch = std::make_shared<internal::op_latch>();
    latch->rx_target = rx_target;
    {
        std::lock_guard g(s.mu);
        if (s.driver_state != internal::driver_activity::idle) {
            return error(errc::invalid_state);
        }
        s.active_op = latch;
        s.driver_state = activity;
        s.set_mode(mode);
    }
    if (auto e = stop_rx_timer(s); !e) {
        abandon_op(s);
        return error(e.error());
    }
    return latch;
}

// Restores the caller's packet params (SetPacketParams, §13.4.6) before a
// receive. Transmit re-issues them with payload_length set to that packet's
// size. Without this step, the chip receives with the payload length of the
// last transmit. §13.4.6 (table 13-68) defines payload_length as the maximum
// that the receiver accepts, and a fixed-length header receives exactly that
// length.
result<void> write_rx_packet_params(sx126x::state& s) {
    lora_packet_params params;
    {
        std::lock_guard g(s.mu);
        params = s.last_packet_params;
    }
    return s.write_command(internal::op_set_packet_params, internal::pack_packet_params(params));
}

// The IRQs that only the reception state uses.
constexpr uint16_t reception_irqs =
    internal::irq_bit_preamble_detected | internal::irq_bit_header_valid;

// Clears the IRQs in `mask` and resets the reception state, before a receive
// command. `mask` holds at least the preamble and header IRQs. A previous
// listen can leave these IRQs set: the chip keeps them across a sleep, and the
// worker does not clear an IRQ that is not on DIO1 until its poll reads it. The
// chip is not receiving, so it records no new IRQ before the receive command.
// Holding `mu` keeps the worker from reading the old IRQs after the reset.
result<void> reset_reception(sx126x::state& s, uint16_t mask) {
    std::lock_guard g(s.mu);
    s.rx_progress = {};
    return s.clear_irq_status(mask);
}

// Arms a stream receive (continuous or duty-cycled) with the given SetRx /
// SetRxDutyCycle command. It refreshes the boosted-RX gain, points the RF
// switch at the receiver, issues the command, and records the rx bookkeeping.
// Duty-cycled receive also uses rx_continuous. For rx_continuous, the worker
// posts rx_done and never completes a blocking waiter, which is exactly the
// duty-cycle behavior.
// `sleep_period` is the duty cycle's sleep window (zero for continuous).
// With `leave_pending`, the worker stops servicing the chip before the listen
// starts, so that a packet that arrives at once also stays in the chip.
result<void> arm_stream_receive(
    sx126x::state& s,
    uint8_t opcode,
    byte_view params,
    std::chrono::microseconds sleep_period,
    bool leave_pending = false
) {
    // Held until the receive command has been sent, so that a standby or sleep
    // waits for it.
    std::lock_guard mode_lock(s.mode_mu);
    if (auto e = wake_chip(s); !e) {
        return e;
    }
    // Claim the data path, as claim_data_path() does for a one-shot
    // operation. A stream receive starts from idle, or replaces the listen
    // that is active.
    bool rearm = false;
    {
        std::lock_guard g(s.mu);
        if (s.driver_state != internal::driver_activity::idle &&
            s.driver_state != internal::driver_activity::rx_continuous) {
            return error(errc::invalid_state);
        }
        rearm = s.driver_state == internal::driver_activity::rx_continuous;
        s.driver_state = internal::driver_activity::rx_continuous;
        // The previous duty cycle ends here. Commands from now on wake the
        // chip at once rather than wait for its next receive window.
        s.duty_sleep_us = 0;
    }
    auto fail = [&](std::error_code ec) -> result<void> {
        if (auto e = restore_dio1_mask(s); !e) {
            ESP_LOGW(TAG, "DIO1 mask not restored: %s", e.error().message().c_str());
        }
        {
            // Wait until the worker has handled the IRQs that it has read, so
            // that a packet of the replaced listen cannot end the next
            // operation.
            std::lock_guard service(s.service_mu);
            std::lock_guard g(s.mu);
            park_idle(s, chip_mode::stdby);
        }
        s.resume_servicing();
        return error(ec);
    };
    // A re-arm stops the previous listen first, so that it records no IRQ
    // after the reset below. A chip whose servicing stops, or had stopped, must
    // be in standby. It can be asleep, or can still listen after a warm start.
    const bool drain = leave_pending || s.leave_pending;
    if (rearm || drain) {
        if (auto e = s.command1(internal::op_set_standby, internal::stdby_rc); !e) {
            return fail(e.error());
        }
    }
    uint16_t stale_irqs = reception_irqs;
    if (drain) {
        // A pending packet goes into the receive FIFO, because the new listen
        // would overwrite it in the chip.
        if (auto e = sx126x_stop_servicing(s); !e) {
            return fail(e.error());
        }
        // An IRQ that stays set would hold DIO1 high and wake the host.
        stale_irqs = 0xFFFF;
    }
    if (leave_pending) {
        // Only a packet may wake the host. An IRQ of a chip that then goes back
        // to a sleep window would hold DIO1 high, and nothing would clear it.
        s.dio1_rx_done_only = true;
        if (auto e = write_irq_params(s, internal::irq_bit_rx_done); !e) {
            return fail(e.error());
        }
    } else {
        if (auto e = restore_dio1_mask(s); !e) {
            return fail(e.error());
        }
        s.resume_servicing();
    }
    if (auto e = stop_rx_timer(s); !e) {
        return fail(e.error());
    }
    if (auto e = apply_rx_boost(s); !e) {
        return fail(e.error());
    }
    if (auto e = write_rx_packet_params(s); !e) {
        return fail(e.error());
    }
    // Reset the receive write pointer (SetBufferBaseAddress, §13.4.8). SetRx
    // does not reset it. In continuous mode it advances with every packet
    // received. A packet that crosses the end of the 256-byte buffer continues
    // at the start of the buffer. ReadBuffer wraps in the same way, so the
    // packet reads back intact. The reset makes the first packet of each
    // listen start at offset 0.
    std::array<uint8_t, 2> bases{0x00, 0x00};
    if (auto e = s.write_command(internal::op_set_buffer_base_addr, bases); !e) {
        return fail(e.error());
    }
    if (auto e = reset_reception(s, stale_irqs); !e) {
        return fail(e.error());
    }
    result<void> started;
    {
        // Held until the receive command has been sent. When the worker drains a
        // packet and finds an armed duty cycle, the chip has then received the
        // command. The worker can tell whether that listen is still active.
        std::lock_guard g(s.mu);
        s.set_mode(chip_mode::rx);
        // Set before the receive command, so that a command from another task
        // that follows it waits for a receive window.
        s.duty_sleep_us = static_cast<uint32_t>(
            std::min<std::chrono::microseconds::rep>(sleep_period.count(), UINT32_MAX)
        );
        s.woke_chip = false;
        s.rx_timer_may_run = sleep_period.count() != 0;
        started = s.write_command(opcode, params);
    }
    if (!started) {
        return fail(started.error());
    }
    return {};
}

// Starts a duty-cycled listen (SetRxDutyCycle, §13.1.7): the chip alternates
// receive and sleep windows.
result<void> arm_duty_cycle(
    sx126x::state& s,
    std::chrono::microseconds rx_period,
    std::chrono::microseconds sleep_period,
    bool leave_pending
) {
    const auto windows = internal::duty_cycle_windows(
        rx_period, sleep_period, s.cfg.tcxo ? s.cfg.tcxo->startup : std::chrono::microseconds{0}
    );
    // The chip counts in steps of 15.625 us. A shorter window would be zero.
    if (internal::duty_cycle_steps(rx_period) == 0 ||
        internal::duty_cycle_steps(windows.sleep_period) == 0) {
        return error(errc::invalid_arg);
    }
    auto params = internal::pack_rx_duty_cycle(windows.rx_period, windows.sleep_period);
    return arm_stream_receive(
        s, internal::op_set_rx_duty_cycle, params, sleep_period, leave_pending
    );
}

// SetCadParams (§13.4.7, table 13-71): 7 bytes. They are cadSymbolNum (table
// 13-72), cadDetPeak, cadDetMin, cadExitMode (0x00 = CAD_ONLY, table 13-73),
// and a 3-byte cadTimeout (unused). Shared by the default-config path and the
// public set_cad_params. The chip retains the values, so user tuning persists
// across scans.
result<void> write_cad_params(sx126x::state& s, sx126x::cad_params params) {
    std::array<uint8_t, 7> p{
        std::to_underlying(params.symbols), // cadSymbolNum (table 13-72)
        params.det_peak,
        params.det_min,
        0x00, // CAD_ONLY exit mode
        0x00,
        0x00,
        0x00, // no timeout
    };
    return s.write_command(internal::op_set_cad_params, p);
}

// SetPaConfig (§13.1.14).
result<void> write_pa_config(sx126x::state& s, const internal::pa_config_row& pa) {
    std::array<uint8_t, 4> params{pa.pa_duty_cycle, pa.hp_max, pa.device_sel, pa.pa_lut};
    return s.write_command(internal::op_set_pa_config, params);
}

result<void> apply_default_config(sx126x::state& s) {
    // Standby, RC clock (SetStandby, §13.1.2).
    if (auto e = s.command1(internal::op_set_standby, internal::stdby_rc); !e) {
        return e;
    }

    // Optional TCXO via DIO3 (SetDIO3AsTCXOCtrl, §13.3.6), followed by a full
    // calibration. Once the chip runs from a TCXO it must be (re)calibrated
    // before use (DS §9.2.1 / §13.1.12).
    if (s.cfg.tcxo) {
        auto params = internal::pack_tcxo_params(s.cfg.tcxo->voltage, s.cfg.tcxo->startup);
        if (auto e = s.write_command(internal::op_set_dio3_as_tcxo_ctrl, params); !e) {
            return e;
        }
        // Calibrate all blocks (§13.1.12). Calibration holds BUSY high (~3.5 ms).
        if (auto e = s.command1(internal::op_calibrate, internal::calibrate_all); !e) {
            return e;
        }
        if (auto e = s.wait_busy(); !e) {
            return e;
        }
    }

    // Regulator (SetRegulatorMode, §13.1.11).
    if (auto e = s.command1(internal::op_set_regulator_mode, std::to_underlying(s.cfg.regulator));
        !e) {
        return e;
    }

    // DIO2 as RF switch (SetDIO2AsRfSwitchCtrl, §13.3.5).
    if (s.cfg.dio2_as_rf_switch) {
        if (auto e = s.command1(internal::op_set_dio2_as_rf_switch, 0x01); !e) {
            return e;
        }
    }

    // Packet type = LoRa (SetPacketType, §13.4.2).
    if (auto e = s.command1(internal::op_set_packet_type, internal::packet_type_lora); !e) {
        return e;
    }

    // PA config (SetPaConfig, §13.1.14) that is safe at every frequency.
    // set_output_power re-issues it with SetTxParams for the requested power.
    auto pa =
        internal::tx_power_config_for(s.cfg.variant, internal::sx1261_max_dbm_any_frequency).pa;
    if (auto e = write_pa_config(s, pa); !e) {
        return e;
    }
    s.high_pa_duty = false;

    // Errata §15.2: for the high-power PA (SX1262/SX1268), set the Tx-clamp bits
    // (reg_tx_clamp_config bits 4..1 = 1111) to improve resistance to antenna
    // mismatch.
    if (internal::is_high_power(s.cfg.variant)) {
        std::array<uint8_t, 1> clamp{};
        if (auto e = s.read_register(internal::reg_tx_clamp_config, clamp); !e) {
            return e;
        }
        clamp[0] |= internal::tx_clamp_bits;
        if (auto e = s.write_register(internal::reg_tx_clamp_config, clamp); !e) {
            return e;
        }
    }

    // The IRQs that the chip records and raises DIO1 for.
    if (auto e = write_irq_params(s, s.dio1_mask()); !e) {
        return e;
    }

    // Buffer base addresses TX=0, RX=0 (SetBufferBaseAddress, §13.4.8).
    std::array<uint8_t, 2> bases{0x00, 0x00};
    if (auto e = s.write_command(internal::op_set_buffer_base_addr, bases); !e) {
        return e;
    }

    // Registers that the chip keeps in warm sleep and in the sleep windows of a
    // duty-cycled listen, in addition to its configuration (§9.6): a count,
    // then the addresses. They are the registers that Semtech's driver retains.
    constexpr auto msb = [](uint16_t addr) { return static_cast<uint8_t>(addr >> 8); };
    constexpr auto lsb = [](uint16_t addr) { return static_cast<uint8_t>(addr); };
    const std::array<uint8_t, 7> retained{
        3,
        msb(internal::reg_rx_gain),
        lsb(internal::reg_rx_gain),
        msb(internal::reg_tx_modulation),
        lsb(internal::reg_tx_modulation),
        msb(internal::reg_iq_polarity),
        lsb(internal::reg_iq_polarity),
    };
    if (auto e = s.write_register(internal::reg_retention_list, retained); !e) {
        return e;
    }

    // Default LoRa sync word = public network (0x3444; reg 0x0740, table 12-1).
    auto sync = internal::pack_sync_word(sync_word_public);
    if (auto e = s.write_register(internal::reg_lora_sync_word_msb, sync); !e) {
        return e;
    }

    // Default CAD parameters.
    if (auto e = write_cad_params(s, sx126x::cad_params{}); !e) {
        return e;
    }

    return {};
}

// Confirms that a chip is answering by writing the LoRa sync-word register and
// reading it back (reg 0x0740, table 12-1). It writes whichever standard sync
// word differs from the current contents, reads it back, then restores the
// original value. An absent chip returns the bus's idle level (or, with MISO
// looped back to MOSI, the NOPs) whichever value was written, so no fixed bus
// state can produce a matching echo. Both values are ones that the driver
// already writes, so nothing is assumed about undocumented bits.
result<void> probe_chip(sx126x::state& s) {
    std::array<uint8_t, 2> saved{};
    if (auto e = s.read_register(internal::reg_lora_sync_word_msb, saved); !e) {
        return e;
    }
    const auto pattern = internal::pack_sync_word(
        saved == internal::pack_sync_word(sync_word_public) ? sync_word_private : sync_word_public
    );
    if (auto e = s.write_register(internal::reg_lora_sync_word_msb, pattern); !e) {
        return e;
    }
    std::array<uint8_t, 2> echo{};
    auto read = s.read_register(internal::reg_lora_sync_word_msb, echo);
    // Restore before reporting so the caller's sync word survives a failed probe.
    auto restore = s.write_register(internal::reg_lora_sync_word_msb, saved);
    if (!read) {
        return read;
    }
    if (!restore) {
        return restore;
    }
    return echo == pattern ? result<void>{} : error(errc::not_found);
}

// Hardware reset via the active-low NRESET pin (DS §8.1 Reset): drive it low
// briefly, release, then wait for the chip to finish booting (BUSY low).
result<void> reset_chip(sx126x::state& s) {
    if (!s.cfg.nreset.is_connected()) {
        return {};
    }
    auto reset_pin = s.cfg.nreset;
    if (auto e = reset_pin.try_set_direction(gpio::mode::output); !e) {
        return e;
    }
    reset_pin.set_level(gpio::level::low);
    idfxx::delay(2ms);
    reset_pin.set_level(gpio::level::high);
    idfxx::delay(5ms);
    return s.wait_busy();
}

// On these targets, a digital pad keeps its hold through a deep sleep only when
// the deep-sleep hold of digital pads is also enabled. It applies only to pads
// that are held.
void enable_deep_sleep_hold() {
#if !SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP && !CONFIG_IDF_TARGET_ESP32P4
    gpio::deep_sleep_hold_enable();
#endif
}

// Configures any connected external RF-switch control pins as outputs and
// holds them. Unconnected (nc()) pins are skipped. A cold start parks the
// switch (both pins low). A warm start does not change the pad levels. A pin
// that the previous driver held through a deep sleep keeps its level until the
// first mode change, so that a chip that still listens keeps its RF path.
result<void> setup_rf_switch_pins(sx126x::state& s) {
    if (!s.cfg.rxen.is_connected() && !s.cfg.txen.is_connected()) {
        return {};
    }
    // Set before the pins are held, so that ~state releases them if make()
    // fails.
    s.rf_hold = true;
    bool hold = true;
    for (auto pin : {s.cfg.rxen, s.cfg.txen}) {
        if (!pin.is_connected()) {
            continue;
        }
        // A held pad keeps its level while its configuration changes.
        if (auto e = pin.try_set_direction(gpio::mode::output); !e) {
            return e;
        }
        // For a pad that is already held, this changes nothing. Otherwise it
        // holds the level that the pad drives now.
        if (!pin.try_hold_enable()) {
            hold = false;
        }
    }
    if (hold) {
        enable_deep_sleep_hold();
    } else {
        ESP_LOGW(
            TAG, "RF-switch pins do not support hold, so they lose their levels in deep sleep"
        );
        for (auto pin : {s.cfg.rxen, s.cfg.txen}) {
            if (pin.is_connected()) {
                pin.try_hold_disable();
            }
        }
        s.rf_hold = false;
    }
    if (!s.cfg.warm_start) {
        sx126x_set_rf_switch(s, chip_mode::stdby);
    }
    return {};
}

result<gpio::unique_isr_handle> setup_dio1_isr(sx126x::state& s) {
    auto dio1 = s.cfg.dio1.get();
    if (auto e = s.route_dio1(); !e) {
        return error(e.error());
    }
    // The chip holds DIO1 high until its IRQs are cleared, so the interrupt is
    // level-triggered. A GPIO wake from light sleep uses the same type.
    dio1.set_intr_type(gpio::intr_type::high_level);
    auto h = dio1.try_isr_handler_add(&sx126x_dio1_isr_thunk, &s);
    if (!h) {
        return error(h.error());
    }
    return gpio::unique_isr_handle{*h};
}

// Builds the caller-facing future for an armed operation latch. The waiter
// blocks on the latch alone (never on driver state), so futures have no
// lifetime dependency on the sx126x object beyond the latch's shared_ptr.
// Teardown only completes the latch. `extract` gets the typed result from a
// completed latch. The release/acquire pair on `done` makes the result fields
// that were written before complete() visible here.
template<typename T, typename Extract>
idfxx::future<T> make_op_future(std::shared_ptr<internal::op_latch> latch, Extract extract) {
    auto waiter = [latch, extract](std::optional<std::chrono::milliseconds> timeout) -> result<T> {
        if (timeout) {
            // clear_on_exit=false: every future copy sharing this latch must
            // observe the (one-shot) completion bit.
            std::ignore = latch->eg.try_wait(
                internal::completion_bit::done, *timeout, /*clear_on_exit=*/false
            );
        } else {
            while (!latch->done.load(std::memory_order_acquire)) {
                latch->eg.try_wait(
                    internal::completion_bit::done, wait_mode::all, /*clear_on_exit=*/false
                );
            }
        }
        if (!latch->done.load(std::memory_order_acquire)) {
            return error(errc::timeout);
        }
        if (latch->error) {
            return error(latch->error);
        }
        return extract(*latch);
    };
    auto done_check = [latch]() noexcept { return latch->done.load(std::memory_order_acquire); };
    return idfxx::future<T>(std::move(waiter), std::move(done_check));
}

} // namespace

void sx126x::state::set_mode(chip_mode new_mode) noexcept {
    mode = new_mode;
    sx126x_set_rf_switch(*this, new_mode);
}

void sx126x_set_rf_switch(sx126x::state& s, chip_mode mode) noexcept {
    const auto sw = internal::rf_switch_for(mode);
    auto drive = [&](gpio pin, bool on) {
        if (!pin.is_connected()) {
            return;
        }
        // The level is written first. A held pad keeps its old level until the
        // hold is released, and then goes straight to the new level.
        pin.set_level(on ? gpio::level::high : gpio::level::low);
        if (s.rf_hold) {
            pin.try_hold_disable();
            if (sw.hold) {
                pin.try_hold_enable();
            }
        }
    };
    drive(s.cfg.rxen, sw.rxen);
    drive(s.cfg.txen, sw.txen);
}

result<void> sx126x::state::route_dio1() {
    auto dio1 = cfg.dio1.get();
#if SOC_RTCIO_PIN_COUNT > 0
    const auto num = static_cast<gpio_num_t>(dio1.num());
    if (rtc_gpio_is_valid_gpio(num)) {
#if SOC_RTCIO_HOLD_SUPPORTED
        rtc_gpio_hold_dis(num);
#endif
        // rtc_gpio_deinit() also disables the pulls of the pad on some targets.
        // Keep the pulls that the application has set.
        const auto pad = dio1.get_state();
        const bool wake_armed = GPIO.pin[num].wakeup_enable;
        if (auto e = wrap(rtc_gpio_deinit(num)); !e) {
            return e;
        }
        // It also turns off a clock that a GPIO wake uses on some targets. Keep
        // a wake that the application has armed.
        if (wake_armed) {
            if (auto e = dio1.try_wakeup_enable(gpio::intr_type::high_level); !e) {
                return e;
            }
        }
        const auto pull = pad.pullup_enabled && pad.pulldown_enabled
            ? gpio::pull_mode::pullup_pulldown
            : pad.pullup_enabled   ? gpio::pull_mode::pullup
            : pad.pulldown_enabled ? gpio::pull_mode::pulldown
                                   : gpio::pull_mode::floating;
        if (auto e = dio1.try_set_pull_mode(pull); !e) {
            return e;
        }
    }
#endif
    return dio1.try_set_direction(gpio::mode::input);
}

bool sx126x::state::enable_dio1_interrupt() {
    if (leave_pending || closing) {
        return true;
    }
    if (cfg.dio1->get_level() == gpio::level::high) {
        return false;
    }
    cfg.dio1->intr_enable();
    return true;
}

void sx126x::state::resume_servicing() {
    if (!leave_pending.exchange(false)) {
        return;
    }
    {
        std::lock_guard service(service_mu);
        // While DIO1 is high, the worker enables the interrupt after it has
        // cleared the IRQs.
        std::ignore = enable_dio1_interrupt();
    }
    worker->try_notify();
}

// =============================================================================
// SPI I/O (shared by the public API and the worker task)
//
// Command framing follows the SPI command sequence in DS §10 (table 10-1).
// The register/buffer-access helpers implement WriteRegister/ReadRegister/
// WriteBuffer/ReadBuffer (§13.2.1..13.2.4).
// =============================================================================

namespace {

// Polls BUSY until it goes low, and gives up after `limit`. Returns whether it
// went low. BUSY high means the chip is still processing a command (DS §8.3.1
// BUSY Control Line).
bool busy_clears_within(const gpio& busy, std::chrono::microseconds limit) {
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + limit;
    // Normal command turnaround is ~1 us, so spin-yield first. Switch to a
    // tick sleep for the rare long waits (e.g. ~3.5 ms after Calibrate) so
    // that they don't monopolize the CPU.
    constexpr auto spin_limit = std::chrono::microseconds(500);
    while (busy.get_level() == gpio::level::high) {
        auto now = std::chrono::steady_clock::now();
        if (now > deadline) {
            // Another task can run between the read of BUSY and the deadline
            // check, so a short pulse can have ended since. Read BUSY again.
            return busy.get_level() == gpio::level::low;
        }
        if (now - start < spin_limit) {
            idfxx::yield();
        } else {
            idfxx::delay(idfxx::next_tick);
        }
    }
    return true;
}

} // namespace

result<void> sx126x::state::wait_busy() {
    if (!busy_clears_within(cfg.busy.get(), cfg.busy_timeout)) {
        ESP_LOGW(TAG, "BUSY timeout");
        return error(errc::timeout);
    }
    return {};
}

// Frames at or below this length use polling transactions (cheaper than the
// interrupt/context-switch overhead). Longer frames (payload buffer reads and
// writes) use interrupt transactions, so that the CPU does not busy-wait for
// the duration of the transfer.
constexpr size_t polling_frame_max = 32;

// Longest time that the chip holds BUSY high while processing rather than
// asleep, excluding TCXO start-up. Calibrate holds BUSY ~3.5 ms (§13.1.12).
// The value adds margin for the PLL lock and mode transitions around it.
constexpr auto max_processing_busy = std::chrono::milliseconds(10);

std::chrono::microseconds sx126x::state::awake_busy_limit() const noexcept {
    // Every start of the chip's oscillator (a move to TX/RX/FS, Calibrate, or
    // a wake from a duty-cycle sleep window) also waits for the TCXO start-up
    // with BUSY high (§13.3.6).
    std::chrono::microseconds limit = max_processing_busy;
    if (cfg.tcxo) {
        limit += cfg.tcxo->startup;
    }
    return limit;
}

result<void> sx126x::state::wait_busy_waking() {
    std::chrono::microseconds probe = awake_busy_limit();
    // Waking the chip mid-way through a duty-cycle sleep window ends the
    // autonomous listen. When this driver armed the duty cycle, wait instead
    // until the window ends and the next receive phase starts (still capped by
    // busy_timeout). A warm-started driver doesn't know the period and wakes
    // the chip promptly.
    probe += std::chrono::microseconds(duty_sleep_us.load(std::memory_order_relaxed));
    if (busy_clears_within(
            cfg.busy.get(), std::min<std::chrono::microseconds>(probe, cfg.busy_timeout)
        )) {
        return {};
    }
    // BUSY held high past any processing time: the chip is asleep (e.g. the
    // sleep phase of a duty-cycled receive) and needs an NSS edge before it
    // can respond (DS §9.3: in Sleep, BUSY is held high and an NSS falling edge
    // wakes the chip. §8.2.2 gives the SPI timing when leaving Sleep). GetStatus
    // changes no chip state and clears no IRQ. The wake is its only effect, and
    // any frame that reaches a sleeping chip wakes it, whichever command the
    // frame carries.
    ESP_LOGD(TAG, "BUSY held high — waking chip with an NSS edge");
    const std::array<uint8_t, 2> get_status{internal::op_get_status, 0x00};
    std::ignore = device.try_polling_transmit(get_status);
    woke_chip = true;
    return wait_busy();
}

result<void> sx126x::state::transfer(byte_view tx, byte_span rx) {
    std::lock_guard guard(spi_mu);
    if (auto e = wait_busy_waking(); !e) {
        return e;
    }
    if (tx.size() > polling_frame_max) {
        return device.try_transfer(tx, rx);
    }
    return device.try_polling_transfer(tx, rx);
}

result<void> sx126x::state::transmit(byte_view tx) {
    std::lock_guard guard(spi_mu);
    if (auto e = wait_busy_waking(); !e) {
        return e;
    }
    if (tx.size() > polling_frame_max) {
        return device.try_transmit(tx);
    }
    return device.try_polling_transmit(tx);
}

namespace {

// Stages `header` followed by `data` into a single frame and transmits it.
// The staging buffer is deliberately left uninitialized: every transmitted
// byte is written below.
result<void> write_framed(sx126x::state& s, byte_view header, byte_view data) {
    std::array<std::byte, internal::max_frame> buf;
    const size_t total = header.size() + data.size();
    if (total > buf.size()) {
        return error(errc::invalid_arg);
    }
    auto it = std::ranges::copy(header, buf.begin()).out;
    std::ranges::copy(data, it);
    return s.transmit(byte_view{buf.data(), total});
}

// Transmits `header` (which includes the NOP turnaround byte), clocking out
// one NOP per response byte, and copies the response into `out`.
result<void> read_framed(sx126x::state& s, byte_view header, byte_span out) {
    std::array<std::byte, internal::max_frame> tx_buf;
    std::array<std::byte, internal::max_frame> rx_buf;
    const size_t total = header.size() + out.size();
    if (total > tx_buf.size()) {
        return error(errc::invalid_arg);
    }
    auto it = std::ranges::copy(header, tx_buf.begin()).out;
    std::fill_n(it, out.size(), std::byte{0}); // NOPs clocked while the chip answers
    const byte_view tx{tx_buf.data(), total};
    const byte_span rx{rx_buf.data(), total};
    if (auto e = s.transfer(tx, rx); !e) {
        return e;
    }
    std::copy_n(rx_buf.data() + header.size(), out.size(), out.data());
    return {};
}

} // namespace

result<void> sx126x::state::command(uint8_t opcode) {
    return transmit(byte_view{&opcode, 1});
}

result<void> sx126x::state::command1(uint8_t opcode, uint8_t param) {
    std::array<uint8_t, 2> buf{opcode, param};
    return transmit(buf);
}

result<void> sx126x::state::write_command(uint8_t opcode, byte_view params) {
    std::array<uint8_t, 1> header{opcode};
    return write_framed(*this, header, params);
}

result<void> sx126x::state::read_command(uint8_t opcode, byte_span response) {
    std::lock_guard guard(spi_mu);
    if (auto e = wait_busy_waking(); !e) {
        return e;
    }
    return read_command_ready(opcode, response);
}

result<void> sx126x::state::read_command_ready(uint8_t opcode, byte_span response) {
    std::lock_guard bus(device); // cs_keep_active requires exclusive bus access
    if (auto status = read_command_held(opcode, response); !status) {
        return error(status.error());
    }
    return {};
}

result<uint8_t> sx126x::state::read_command_held(uint8_t opcode, byte_span response) {
    // The chip fetches each MISO byte about one byte-time before shifting it
    // out, so in a contiguous frame the first response byte (after the status
    // byte) is fetched as soon as the opcode has been clocked in. In STBY_RC,
    // at 10 MHz and above, the chip can need longer than a byte-time to
    // prepare the reply. A stale byte is then sent in its place, and the
    // response arrives one byte late. Ending the first transaction after the
    // opcode, with CS held, gives the chip the inter-transaction gap (a few us)
    // to prepare the reply. Register and buffer reads have address/offset
    // bytes ahead of their data and keep the single-frame path.
    std::array<std::byte, internal::max_frame> tx_buf;
    std::array<std::byte, internal::max_frame> rx_buf;
    const size_t total = 1 + response.size(); // NOP turnaround + response
    if (total > tx_buf.size()) {
        return error(errc::invalid_arg);
    }
    std::fill_n(tx_buf.begin(), total, std::byte{0}); // NOPs clocked while the chip answers

    const spi::transaction op{
        .flags = spi::trans_flags::cs_keep_active,
        .tx_buffer = {&opcode, 1},
        .length = 8,
    };
    if (auto e = device.try_polling_transmit(op); !e) {
        return error(e.error());
    }
    const byte_view tx{tx_buf.data(), total};
    const byte_span rx{rx_buf.data(), total};
    if (auto e = device.try_polling_transfer(tx, rx); !e) {
        return error(e.error());
    }
    std::copy_n(rx_buf.data() + 1, response.size(), response.data());
    return std::to_integer<uint8_t>(rx_buf[0]);
}

result<void> sx126x::state::write_register(uint16_t addr, byte_view data) {
    std::array<uint8_t, 3> header{
        internal::op_write_register, static_cast<uint8_t>(addr >> 8), static_cast<uint8_t>(addr)
    };
    return write_framed(*this, header, data);
}

result<void> sx126x::state::read_register(uint16_t addr, byte_span data) {
    std::array<uint8_t, 4> header{
        internal::op_read_register,
        static_cast<uint8_t>(addr >> 8),
        static_cast<uint8_t>(addr),
        0x00
    }; // trailing NOP turnaround
    return read_framed(*this, header, data);
}

result<void> sx126x::state::write_buffer(uint8_t offset, byte_view data) {
    if (data.size() > internal::data_buffer_size) {
        return error(errc::invalid_arg);
    }
    std::array<uint8_t, 2> header{internal::op_write_buffer, offset};
    return write_framed(*this, header, data);
}

result<void> sx126x::state::read_buffer(uint8_t offset, byte_span data) {
    if (data.size() > internal::data_buffer_size) {
        return error(errc::invalid_arg);
    }
    std::array<uint8_t, 3> header{
        internal::op_read_buffer, offset, 0x00
    }; // trailing NOP turnaround
    return read_framed(*this, header, data);
}

namespace {

// GetIrqStatus (§13.3.3): the 16-bit IRQ register (table 13-29). Requires
// `spi_mu` held and BUSY low.
result<uint16_t> read_irq_ready(sx126x::state& s) {
    std::array<uint8_t, 2> r{};
    if (auto e = s.read_command_ready(internal::op_get_irq_status, r); !e) {
        return error(e.error());
    }
    return internal::decode_irq_status(r);
}

// read_command_held() that never wakes the chip. Returns the status byte, or
// std::nullopt if the chip is busy or asleep. Requires `spi_mu` held, and a wait
// for BUSY low before the call.
result<std::optional<uint8_t>>
read_command_if_awake(sx126x::state& s, uint8_t opcode, byte_span response) {
    result<uint8_t> status = 0;
    {
        std::lock_guard bus(s.device);
        // Check BUSY again once the bus is held, and send no frame if it is
        // high: the chip went to sleep or started to process an IRQ after the
        // caller's wait. The wait for the bus is the longest part of the time
        // between that wait and the frame.
        if (s.cfg.busy->get_level() == gpio::level::high) {
            return std::optional<uint8_t>{};
        }
        status = s.read_command_held(opcode, response);
    }
    if (!status) {
        return error(status.error());
    }
    // A duty-cycled chip goes to sleep at the end of a receive window without
    // an IRQ. When it does so between the check of BUSY and the frame, the
    // frame reaches a sleeping chip, and the reply holds no valid bits: often
    // 0x0000, sometimes 0xFFFF. BUSY stays high after such a frame, and an
    // awake chip has no long BUSY pulse after a read. Discard the reply.
    if (!s.wait_awake(internal::sleeping_reply_limit)) {
        return std::optional<uint8_t>{};
    }
    return std::optional<uint8_t>{*status};
}

// ClearIrqStatus (§13.3.4). Requires `spi_mu` held and BUSY low. A clear of
// IRQs that are on DIO1 forgets the DIO1 edge time.
result<void> clear_irq_ready(sx126x::state& s, uint16_t mask) {
    const std::array<uint8_t, 3> frame{
        internal::op_clear_irq_status, static_cast<uint8_t>(mask >> 8), static_cast<uint8_t>(mask)
    };
    auto r = s.device.try_polling_transmit(frame);
    if (r) {
        s.uncleared &= ~mask;
        if ((mask & s.dio1_mask()) != 0) {
            s.forget_dio1_edge();
        }
    }
    return r;
}

} // namespace

result<void> sx126x::state::clear_irq_status(uint16_t mask) {
    std::lock_guard guard(spi_mu);
    if (auto e = wait_busy_waking(); !e) {
        return e;
    }
    return clear_irq_ready(*this, mask);
}

bool sx126x::state::wait_awake(std::chrono::microseconds limit) {
    return busy_clears_within(cfg.busy.get(), limit);
}

result<std::optional<sx126x::state::irq_observation>>
sx126x::state::observe_irqs(uint16_t clear_mask, std::chrono::microseconds limit) {
    std::unique_lock spi(spi_mu);
    if (!wait_awake(limit)) {
        return std::optional<irq_observation>{};
    }
    // Load the edge before the read, so that an IRQ that the read holds raised
    // it. Every reset of the edge holds `spi_mu`, so none comes between.
    const int64_t edge_us = dio1_edge_us.load();
    std::array<uint8_t, 2> reply{};
    auto read = read_command_if_awake(*this, internal::op_get_irq_status, reply);
    if (!read) {
        return error(read.error());
    }
    if (!*read) {
        // Nothing is cleared. The chip keeps its IRQs, and a later read in a
        // receive window finds them.
        return std::optional<irq_observation>{};
    }
    const uint16_t bits = internal::decode_irq_status(reply);
    irq_observation seen{.fresh = static_cast<uint16_t>(bits & ~uncleared)};
    if (internal::edge_ends_packet(edge_us, bits, dio1_mask())) {
        seen.rx_edge_us = edge_us;
    }

    // Clear in the same hold of `spi_mu`, so that no other command comes
    // between the read and the clear.
    const uint16_t handled = bits & clear_mask;
    uint16_t cleared = 0;
    if (handled != 0) {
        if (!wait_awake(internal::observe_busy_limit)) {
            ESP_LOGD(TAG, "IRQ clear skipped: BUSY high");
        } else if (auto e = clear_irq_ready(*this, handled); !e) {
            ESP_LOGW(TAG, "IRQ clear failed: %s", e.error().message().c_str());
        } else {
            cleared = handled;
        }
    }
    // A bit that an earlier caller handled stays in `uncleared` while it is
    // still set. A bit that this caller handled goes in if its clear did not
    // happen.
    uncleared = (uncleared & bits & ~clear_mask) | (handled & ~cleared);
    seen.clear_pending = uncleared != 0;
    spi.unlock();
    advance_reception(bits, cleared);
    return std::optional<irq_observation>{seen};
}

void sx126x::state::advance_reception(uint16_t bits, uint16_t cleared) {
    // Until the driver sets the modulation, a preamble stage does not expire.
    std::optional<std::chrono::microseconds> window;
    if (last_modulation) {
        window = internal::preamble_window(
            *last_modulation, last_packet_params, cfg.longest_preamble.value_or(0)
        );
    }
    rx_progress = internal::next_reception_progress(
        rx_progress, bits, cleared, std::chrono::steady_clock::now(), window
    );
}

bool sx126x::state::chip_listening() {
    std::lock_guard spi(spi_mu);
    // An earlier command of another task can hold BUSY high, but not for longer
    // than this limit.
    if (!wait_awake(awake_busy_limit())) {
        return true;
    }
    auto status = read_command_if_awake(*this, internal::op_get_status, {});
    return !status || !*status || internal::status_is_rx(**status);
}

// =============================================================================
// state teardown
// =============================================================================

sx126x::state::~state() {
    // Remove the DIO1 ISR first, so that a stale GPIO edge can't wake the
    // worker during shutdown. Then stop and join the worker, then put the chip
    // to sleep. This code runs here rather than in ~sx126x, so move-assignment,
    // which destroys the replaced state via unique_ptr, also tears down
    // cleanly.
    {
        std::lock_guard service(service_mu);
        closing = true;
    }
    dio1_isr = gpio::unique_isr_handle{};
    worker.reset();
    // With the worker joined, nothing can complete an in-flight operation any
    // more. Cancel it so that outstanding futures can't hang. The latch itself
    // stays alive through the futures' shared_ptr copies.
    {
        std::lock_guard g(mu);
        cancel_active_op(*this);
    }
    // A command can have woken a chip that was asleep, for example a probe after
    // a warm start. If that chip neither listens nor holds a packet, it needs no
    // host, so put it to sleep again. chip_listening() comes first, because the
    // chip raises DIO1 when a packet ends its listen.
    const auto still_in_use = [this] {
        std::lock_guard g(mu);
        return chip_listening() || cfg.dio1->get_level() == gpio::level::high;
    };
    if (leave_pending && (!woke_chip || still_in_use())) {
        // The chip keeps listening for a host that sleeps, and the RF-switch
        // pins stay held. The SPI driver stops driving CS when `device` is
        // destroyed, and a falling edge on CS could wake the chip in a sleep
        // window. CS is high here, so hold it, also through a deep sleep.
        // make() releases it.
        if (cfg.cs->try_hold_enable()) {
            enable_deep_sleep_hold();
        } else {
            cfg.cs->try_set_pull_mode(gpio::pull_mode::pullup);
        }
        return;
    }
    // SetSleep (§13.1.1) is valid only in standby. The chip can still transmit
    // or receive here, so stop it first. Do not wake a chip that already sleeps:
    // it would lose the lower current of a cold sleep.
    if (mode != chip_mode::sleep || woke_chip) {
        duty_sleep_us = 0; // as in stop_chip()
        std::ignore = command1(internal::op_set_standby, internal::stdby_rc);
        std::ignore = command1(internal::op_set_sleep, internal::sleep_warm_start);
    }
    // Park the RF switch and release the pins. The driver no longer controls
    // them, so it must not leave them held.
    sx126x_set_rf_switch(*this, chip_mode::sleep);
    if (rf_hold) {
        for (auto pin : {cfg.rxen, cfg.txen}) {
            if (pin.is_connected()) {
                pin.try_hold_disable();
            }
        }
    }
}

// =============================================================================
// Lifecycle
// =============================================================================

sx126x::sx126x(std::unique_ptr<state> s) noexcept
    : _state(std::move(s)) {}

result<sx126x> sx126x::make(spi::master_bus& bus, config cfg) {
    // Validate required pins. The driver relies on them being connected.
    if (!cfg.cs->is_connected() || !cfg.busy->is_connected() || !cfg.dio1->is_connected()) {
        ESP_LOGE(TAG, "cs/busy/dio1 must all be set");
        return error(errc::invalid_arg);
    }

    // Construct SPI device for the chip.
    spi::master_device::config dev_cfg{
        .mode = 0,
        .clock_speed = cfg.clock_speed,
        .cs = cfg.cs,
        .queue_size = 4,
    };
    auto dev = spi::master_device::make(bus, dev_cfg);
    if (!dev) {
        return error(dev.error());
    }

    // A previous driver can have left CS held high (see ~state). The SPI driver
    // now drives it high, so the release causes no edge. It fails only on a pin
    // that has no hold, and then nothing holds the pin.
    cfg.cs->try_hold_disable();

    // Allocate state on the heap.
    auto s = std::make_unique<state>(std::move(*dev), std::move(cfg));

    // By default, ESP-IDF turns off every pad in a light sleep on most targets. Keep
    // the outputs driven. A falling edge on a floating CS would wake a chip that
    // sleeps, and would end a duty-cycled listen.
    for (auto pin : {s->cfg.cs.get(), s->cfg.nreset, s->cfg.rxen, s->cfg.txen}) {
        pin.sleep_sel_disable();
    }

    // BUSY input pin direction (no pull, because the chip drives it).
    if (auto e = s->cfg.busy->try_set_direction(gpio::mode::input); !e) {
        return error(e.error());
    }

    // External RF-switch control pins (if any) as outputs, parked low.
    if (auto e = setup_rf_switch_pins(*s); !e) {
        return error(e.error());
    }

    // Warm start attaches to a chip that already has its configuration (e.g.
    // left duty-cycle listening across a host deep sleep). It sends no reset
    // pulse and no configuration commands. Either would destroy the chip state
    // (SetStandby ends an in-flight receive) or clear a latched IRQ that the
    // caller wants to adopt via try_adopt_pending().
    if (!s->cfg.warm_start) {
        // Reset chip.
        if (auto e = reset_chip(*s); !e) {
            return error(e.error());
        }

        // Apply default chip configuration.
        if (auto e = apply_default_config(*s); !e) {
            return error(e.error());
        }

        // Bring-up can succeed even though no chip is attached, when BUSY
        // reads ready. Confirm that a chip actually answered before returning
        // the driver.
        if (auto e = probe_chip(*s); !e) {
            if (e.error() == errc::not_found) {
                ESP_LOGE(TAG, "no SX126x answered on the SPI bus");
            }
            return error(e.error());
        }
    }

    // The chip can hold a packet, or still listen for a host that sleeps again.
    // Leave it alone until the application uses it.
    s->leave_pending = s->cfg.warm_start;
    // The previous driver can have left only rx_done on DIO1.
    s->dio1_rx_done_only = s->cfg.warm_start;
    // The previous driver can have started a duty-cycled listen, or have set
    // +15 dBm.
    s->rx_timer_may_run = s->cfg.warm_start;
    s->high_pa_duty = s->cfg.warm_start && s->cfg.variant == chip_variant::sx1261;
    // Its frequency is unknown, so do not allow +15 dBm until it is set.
    s->high_pa_duty_forbidden = s->high_pa_duty;

    // Spawn the worker task. The task body is in sx126x_isr.cpp.
    task::config tcfg{
        .name = "radio_wkr",
        .stack_size = s->cfg.worker_stack_size,
        .priority = s->cfg.worker_priority,
        .core_affinity = s->cfg.worker_core,
    };
    state* state_ptr = s.get();
    auto worker =
        task::make(tcfg, [state_ptr](task::self& self) { sx126x_worker_fn(self, *state_ptr); });
    if (!worker) {
        return error(worker.error());
    }
    s->worker.emplace(std::move(*worker));

    // Install DIO1 ISR last (worker must exist when an event might arrive).
    auto isr = setup_dio1_isr(*s);
    if (!isr) {
        return error(isr.error());
    }
    s->dio1_isr = std::move(*isr);
    if (s->leave_pending) {
        s->cfg.dio1->intr_disable(); // resume_servicing() enables it
    }
    // The ISR runs at once if DIO1 is already high, for example for a packet that
    // the chip received before a warm start. Forget that time, because it is not
    // the receive time.
    {
        std::lock_guard spi(s->spi_mu);
        s->forget_dio1_edge();
    }

    return sx126x{std::move(s)};
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
sx126x::sx126x(spi::master_bus& bus, config cfg)
    : sx126x(unwrap(make(bus, std::move(cfg)))) {}
#endif

sx126x::sx126x(sx126x&& other) noexcept = default;
sx126x& sx126x::operator=(sx126x&& other) noexcept = default;
sx126x::~sx126x() = default;

// =============================================================================
// Accessors
// =============================================================================

sx126x::chip_variant sx126x::variant() const noexcept {
    return _state ? _state->cfg.variant : chip_variant::sx1262;
}

spi::master_device& sx126x::spi() noexcept {
    return _state->device;
}

chip_mode sx126x::do_current_mode() const noexcept {
    if (!_state) {
        return chip_mode::sleep;
    }
    return _state->mode.load(std::memory_order_relaxed);
}

// =============================================================================
// Mode control
// =============================================================================

namespace {

// Puts the chip in standby (SetStandby, §13.1.2) with the given clock, which
// stops a transmit, receive or scan that is in progress. Requires `mode_mu`
// and `service_mu` held. The caller resets the driver-side state.
result<void> stop_chip(sx126x::state& s, uint8_t clock) {
    {
        // The duty cycle ends here. Wake the chip at once rather than wait for
        // its next receive window.
        std::lock_guard g(s.mu);
        s.duty_sleep_us = 0;
    }
    auto cmd = s.command1(internal::op_set_standby, clock);
    if (cmd) {
        // Clear all chip IRQs (ClearIrqStatus, §13.3.4) so that an operation
        // canceled while in flight can't leave a stale DIO1 edge for the next
        // operation to misread.
        cmd = s.clear_irq_status(0xFFFF);
        auto restored = restore_dio1_mask(s);
        if (cmd) {
            cmd = restored;
        }
    }
    return cmd;
}

} // namespace

result<void> sx126x::do_standby() {
    return try_standby(standby_clock::rc);
}

result<void> sx126x::try_standby(standby_clock clock) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    // Waits for a start of an operation that is in progress.
    std::lock_guard mode_lock(_state->mode_mu);
    // Waits until the worker has handled the IRQs that it has read. Otherwise an
    // IRQ of the operation that ends here could complete the next operation.
    std::unique_lock service(_state->service_mu);
    uint8_t cfg = clock == standby_clock::xosc ? internal::stdby_xosc : internal::stdby_rc;
    auto configured = _state->config_lost ? wake_chip(*_state) : result<void>{};
    auto cmd = stop_chip(*_state, cfg);
    // Reset the driver-side state and cancel any in-flight async operation
    // even when the standby command failed. Callers, including the base
    // class's blocking-timeout recovery, rely on standby to detach the
    // operation, so that its receive buffer is never written after this
    // returns.
    {
        std::lock_guard g(_state->mu);
        park_idle(*_state, chip_mode::stdby);
    }
    service.unlock();
    _state->resume_servicing();
    return configured ? cmd : configured;
}

result<void> sx126x::do_sleep() {
    return try_sleep(sleep_mode::warm);
}

result<void> sx126x::try_sleep(sleep_mode mode) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    // Waits for a start of an operation that is in progress.
    std::lock_guard mode_lock(_state->mode_mu);
    // Waits until the worker has handled the IRQs that it has read, as in
    // try_standby. Otherwise the worker's next command could wake the chip.
    std::unique_lock service(_state->service_mu);
    // SetSleep (§13.1.1) is valid only in standby. Send it even when the
    // standby command failed, because the chip can already be in standby.
    auto stopped = stop_chip(*_state, internal::stdby_rc);
    uint8_t cfg = mode == sleep_mode::warm ? internal::sleep_warm_start : 0x00;
    auto cmd = _state->command1(internal::op_set_sleep, cfg);
    // After a failure, the chip can be awake, so the destructor must not skip
    // its SetSleep.
    _state->woke_chip = !cmd.has_value();
    // The chip can lose its IRQs in a sleep, without ClearIrqStatus. Forget
    // the DIO1 edge, as a clear does, so that it gives no receive time to a
    // later packet.
    {
        std::lock_guard spi(_state->spi_mu);
        _state->forget_dio1_edge();
    }
    if (mode == sleep_mode::cold) {
        // Cold sleep loses the chip's calibration along with the rest of its
        // configuration. The next command writes the driver's defaults again,
        // and the next set_frequency must recalibrate.
        _state->config_lost = true;
        _state->cal_band.reset();
        if (cmd) {
            // After a failure, the chip can still have its frequency.
            _state->high_pa_duty_forbidden = false;
        }
        std::lock_guard g(_state->mu);
        _state->last_packet_params = {};
        _state->last_modulation.reset();
    }
    // As in try_standby: reset and cancel even on command failure, so that an
    // in-flight async operation can never leave its waiters blocked or write a
    // caller's buffer after this returns.
    {
        std::lock_guard g(_state->mu);
        park_idle(*_state, chip_mode::sleep);
    }
    service.unlock();
    _state->resume_servicing();
    return stopped ? cmd : stopped;
}

result<void> sx126x::do_start_listening() {
    if (!_state) {
        return error(errc::invalid_state);
    }
    // SetRx (§13.1.5) with timeout = 0xFFFFFF = continuous mode (table 13-9).
    std::array<uint8_t, 3> params{0xFF, 0xFF, 0xFF};
    return arm_stream_receive(*_state, internal::op_set_rx, params, {});
}

result<void> sx126x::do_start_listening(
    std::chrono::microseconds rx_period,
    std::chrono::microseconds sleep_period
) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    return arm_duty_cycle(*_state, rx_period, sleep_period, /*leave_pending=*/false);
}

result<void> sx126x::try_start_listening(rx_duty_cycle cycle, leave_pending_t) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    return arm_duty_cycle(*_state, cycle.rx_period, cycle.sleep_period, /*leave_pending=*/true);
}

std::chrono::microseconds sx126x::do_rx_duty_cycle_min_sleep() const noexcept {
    // The chip restarts its TCXO (when configured) on every wake from a
    // duty-cycle sleep window. That start-up time does not save power, so it
    // is added to the shortest worthwhile sleep.
    auto min_sleep = default_min_rx_sleep;
    if (_state && _state->cfg.tcxo) {
        min_sleep += _state->cfg.tcxo->startup;
    }
    return min_sleep;
}

result<idfxx::future<cad_info>> sx126x::do_start_channel_scan() {
    if (!_state) {
        return error(errc::invalid_state);
    }
    auto& s = *_state;

    // Held until the start command has been sent, so that a standby or sleep
    // waits for it.
    std::lock_guard mode_lock(s.mode_mu);
    // Claim the data path (idle -> cad_scan) and arm the latch, so that the
    // worker completes the future on cad_done when it posts the event.
    auto latch = claim_data_path(s, internal::driver_activity::cad_scan, chip_mode::cad);
    if (!latch) {
        return error(latch.error());
    }

    // Start CAD (SetCad, §13.1.8). The chip's CAD parameters were set at
    // construction (and possibly tuned via set_cad_params). They persist across
    // scans.
    if (auto e = s.command(internal::op_set_cad); !e) {
        abandon_op(s);
        return error(e.error());
    }

    return make_op_future<cad_info>(
        std::move(*latch), [](internal::op_latch& l) -> result<cad_info> {
            return cad_info{.detected = l.cad_detected};
        }
    );
}

// =============================================================================
// Configuration
// =============================================================================

result<void> sx126x::do_set_frequency(quanta::frequency::hertz hz) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    auto& s = *_state;
    const auto carrier = static_cast<uint64_t>(hz.count());
    if (hz.count() < 0 || !internal::frequency_supported(s.cfg.variant, carrier)) {
        ESP_LOGW(TAG, "frequency outside the range of the chip variant");
        return error(errc::invalid_arg);
    }
    // Waits for a start of an operation that is in progress, so that the setting
    // does not change between its commands.
    std::lock_guard mode_lock(s.mode_mu);
    if (auto e = wake_chip(s); !e) {
        return e;
    }
    const bool forbidden =
        s.cfg.variant == chip_variant::sx1261 && !internal::allows_high_pa_duty(carrier);
    if (forbidden) {
        // Lower the PA duty cycle of +15 dBm before the chip tunes to a
        // frequency at which it can damage the PA.
        if (s.high_pa_duty) {
            ESP_LOGW(TAG, "output power limited to +14 dBm at 400 MHz and below");
            auto safe = internal::tx_power_config_for(
                s.cfg.variant, internal::sx1261_max_dbm_any_frequency
            );
            if (auto e = write_pa_config(s, safe.pa); !e) {
                return e;
            }
            s.high_pa_duty = false;
        }
        s.high_pa_duty_forbidden = true;
    }
    // Calibrate the image rejection for this frequency's band before tuning
    // (CalibrateImage, §13.1.13 / §9.2.1, band bytes from table 9-2), unless the
    // band is already calibrated. Frequency hops within one band then go
    // straight to SetRfFrequency.
    auto band = internal::calibrate_image_bytes(carrier);
    if (s.cal_band != band) {
        std::array<uint8_t, 2> img{band.f1, band.f2};
        if (auto e = s.write_command(internal::op_calibrate_image, img); !e) {
            return e;
        }
        s.cal_band = band;
    }
    // SetRfFrequency (§13.4.1): the 32-bit PLL word, MSB first.
    uint32_t reg = internal::freq_to_register(carrier);
    std::array<uint8_t, 4> params{
        static_cast<uint8_t>(reg >> 24),
        static_cast<uint8_t>(reg >> 16),
        static_cast<uint8_t>(reg >> 8),
        static_cast<uint8_t>(reg),
    };
    if (auto e = s.write_command(internal::op_set_rf_frequency, params); !e) {
        return e;
    }
    s.high_pa_duty_forbidden = forbidden;
    return {};
}

result<void> sx126x::do_set_output_power(quanta::electro::dbm power, ramp_time ramp) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    auto limits = internal::power_limits_for(_state->cfg.variant);
    if (power.count() < limits.min_dbm || power.count() > limits.max_dbm) {
        ESP_LOGW(
            TAG,
            "output power %d dBm outside variant range %d..%d dBm",
            static_cast<int>(power.count()),
            limits.min_dbm,
            limits.max_dbm
        );
        return error(errc::invalid_arg);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_set_frequency()
    if (auto e = wake_chip(*_state); !e) {
        return e;
    }
    const bool high_pa_duty = _state->cfg.variant == chip_variant::sx1261 &&
        power.count() > internal::sx1261_max_dbm_any_frequency;
    if (high_pa_duty && _state->high_pa_duty_forbidden) {
        ESP_LOGW(TAG, "+15 dBm needs a frequency above 400 MHz");
        return error(errc::invalid_arg);
    }
    // SetPaConfig (§13.1.14) for the requested power (the SX1261's +15 dBm needs
    // a different PA duty cycle and a +14 SetTxParams byte), then SetTxParams
    // (§13.4.4).
    auto txp =
        internal::tx_power_config_for(_state->cfg.variant, static_cast<int8_t>(power.count()));
    // Record the higher duty cycle before the write, which can reach the chip even
    // if it reports an error.
    _state->high_pa_duty = _state->high_pa_duty || high_pa_duty;
    if (auto e = write_pa_config(*_state, txp.pa); !e) {
        return e;
    }
    _state->high_pa_duty = high_pa_duty;
    std::array<uint8_t, 2> params{
        static_cast<uint8_t>(txp.power_byte), internal::ramp_time_byte(ramp)
    };
    return _state->write_command(internal::op_set_tx_params, params);
}

result<void> sx126x::do_set_modulation(lora_modulation mod) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_set_frequency()
    if (auto e = wake_chip(*_state); !e) {
        return e;
    }
    // SetModulationParams (§13.4.5): SF (table 13-47), BW (table 13-48), CR
    // (table 13-49), LowDataRateOptimize (table 13-50).
    std::array<uint8_t, 4> params{
        internal::spreading_factor_byte(mod.sf),
        internal::bandwidth_byte(mod.bw),
        internal::coding_rate_byte(mod.cr),
        static_cast<uint8_t>(mod.low_data_rate_optimize ? 0x01 : 0x00),
    };
    if (auto e = _state->write_command(internal::op_set_mod_params, params); !e) {
        return e;
    }
    // The chip uses the modulation from here on, even if the errata step
    // below fails.
    {
        std::lock_guard g(_state->mu);
        _state->last_modulation = mod;
    }
    // Errata §15.1: bit 2 of reg_tx_modulation must be cleared for 500 kHz LoRa
    // bandwidth and set for every other bandwidth to meet the modulation-quality
    // spec. Applies to all SX126x variants.
    std::array<uint8_t, 1> tm{};
    if (auto e = _state->read_register(internal::reg_tx_modulation, tm); !e) {
        return e;
    }
    if (mod.bw == bandwidth::bw_500) {
        tm[0] &= static_cast<uint8_t>(~internal::tx_modulation_bw500_bit);
    } else {
        tm[0] |= internal::tx_modulation_bw500_bit;
    }
    return _state->write_register(internal::reg_tx_modulation, tm);
}

result<void> sx126x::do_set_packet_params(lora_packet_params params) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_set_frequency()
    if (auto e = wake_chip(*_state); !e) {
        return e;
    }
    // SetPacketParams (§13.4.6).
    auto packed = internal::pack_packet_params(params);
    if (auto e = _state->write_command(internal::op_set_packet_params, packed); !e) {
        return e;
    }
    // Cache the params so that transmit can re-issue them with an updated
    // payload length without overwriting the caller's header/CRC/IQ choices.
    // The chip uses them from here on, even if the errata step below fails.
    {
        std::lock_guard g(_state->mu);
        _state->last_packet_params = params;
    }
    // Errata §15.4: bit 2 of reg_iq_polarity must be cleared for inverted IQ
    // and set for standard IQ, or longer inverted-IQ packets suffer losses.
    // (The chip's reset value has it set, so standard IQ is correct by default.)
    std::array<uint8_t, 1> iq{};
    if (auto e = _state->read_register(internal::reg_iq_polarity, iq); !e) {
        return e;
    }
    if (params.invert_iq) {
        iq[0] &= static_cast<uint8_t>(~internal::iq_polarity_bit);
    } else {
        iq[0] |= internal::iq_polarity_bit;
    }
    return _state->write_register(internal::reg_iq_polarity, iq);
}

result<void> sx126x::do_set_sync_word(lora_network network) {
    return try_set_sync_word(
        network == lora_network::public_network ? sync_word_public : sync_word_private
    );
}

result<void> sx126x::try_set_sync_word(uint16_t sync_word) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_set_frequency()
    if (auto e = wake_chip(*_state); !e) {
        return e;
    }
    // LoRa sync-word register 0x0740/0x0741 (table 12-1).
    auto sync = internal::pack_sync_word(sync_word);
    return _state->write_register(internal::reg_lora_sync_word_msb, sync);
}

// =============================================================================
// Data path: async
// =============================================================================

result<idfxx::future<void>> sx126x::do_start_transmit(byte_view data) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    auto& s = *_state;

    // Held until the start command has been sent, so that a standby or sleep
    // waits for it.
    std::lock_guard mode_lock(s.mode_mu);
    // Claim the data path (idle -> tx_in_flight) and arm the latch. The worker's
    // tx_done path completes the latch, resets the driver state, and posts the
    // tx_done event.
    auto latch = claim_data_path(s, internal::driver_activity::tx_in_flight, chip_mode::tx);
    if (!latch) {
        return error(latch.error());
    }

    auto start = [&]() -> result<void> {
        // Re-issue the cached packet params (SetPacketParams, §13.4.6) with this
        // payload's length, preserving the caller's header/CRC/IQ. Write directly
        // so that the cache itself is unchanged. The base class has checked that
        // the payload has 1 to 255 bytes.
        lora_packet_params params;
        {
            std::lock_guard g(s.mu);
            params = s.last_packet_params;
        }
        params.payload_length = static_cast<uint8_t>(data.size());
        auto packed = internal::pack_packet_params(params);
        if (auto e = s.write_command(internal::op_set_packet_params, packed); !e) {
            return e;
        }
        // Stage the payload directly from the caller's buffer into the chip data
        // buffer (WriteBuffer, §13.2.3). The write completes before this
        // returns, so no internal copy is needed.
        if (auto e = s.write_buffer(0, data); !e) {
            return e;
        }
        // Start the transmission (SetTx, §13.1.4). There is no chip timeout,
        // because the timeout is software-managed.
        std::array<uint8_t, 3> tx_params{0x00, 0x00, 0x00};
        return s.write_command(internal::op_set_tx, tx_params);
    };
    if (auto e = start(); !e) {
        abandon_op(s);
        return error(e.error());
    }
    return make_op_future<void>(std::move(*latch), [](internal::op_latch&) -> result<void> {
        return {};
    });
}

result<idfxx::future<rx_info>> sx126x::do_start_receive(byte_span buffer) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    auto& s = *_state;

    // Held until the start command has been sent, so that a standby or sleep
    // waits for it.
    std::lock_guard mode_lock(s.mode_mu);
    // Claim the data path (idle -> rx_single) and arm the latch, recording the
    // caller's buffer on it. The worker copies the payload there on rx_done.
    // Cancellation paths clear the reference before completing the latch, so
    // the buffer is never written after the future completes.
    auto latch = claim_data_path(s, internal::driver_activity::rx_single, chip_mode::rx, buffer);
    if (!latch) {
        return error(latch.error());
    }

    auto start = [&]() -> result<void> {
        if (auto e = apply_rx_boost(s); !e) {
            return e;
        }
        if (auto e = write_rx_packet_params(s); !e) {
            return e;
        }
        // Clear every IRQ. An rx_done that is left from an earlier listen would
        // end this receive.
        if (auto e = reset_reception(s, 0xFFFF); !e) {
            return e;
        }
        // Start a single-shot receive (SetRx, §13.1.5) with no chip timeout. The
        // chip's RX timeout has an RTC-counter errata (§15.3), so timeouts are
        // managed in software by waiting on the future.
        std::array<uint8_t, 3> rx_params{0x00, 0x00, 0x00};
        return s.write_command(internal::op_set_rx, rx_params);
    };
    if (auto e = start(); !e) {
        abandon_op(s);
        return error(e.error());
    }

    return make_op_future<rx_info>(std::move(*latch), [](internal::op_latch& l) -> result<rx_info> {
        return l.rx;
    });
}

result<rx_info> sx126x::do_read_received(byte_span buffer) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard g(_state->mu);
    if (_state->rx_ring_count == 0) {
        return error(errc::not_found);
    }
    // Pop the oldest undelivered packet: rx_done events and payloads pair up
    // in order even when the consumer falls behind the worker. A packet that
    // does not fit the caller's buffer is popped and discarded rather than
    // truncated. Leaving it queued would put every later pop one packet
    // behind its event.
    auto& slot = _state->rx_ring[_state->rx_ring_head];
    _state->rx_ring_head = (_state->rx_ring_head + 1) % state::rx_ring_slots;
    --_state->rx_ring_count;
    if (slot.info.length > buffer.size()) {
        return error(errc::invalid_size);
    }
    std::copy_n(slot.buf.data(), slot.info.length, buffer.data());
    return slot.info;
}

// =============================================================================
// Status
// =============================================================================

result<void> sx126x::do_probe() {
    if (!_state) {
        return error(errc::invalid_state);
    }
    auto& s = *_state;
    // Waits for a standby or sleep that is in progress. Otherwise the probe could
    // wake the chip before the driver has recorded the sleep.
    std::lock_guard mode_lock(s.mode_mu);
    // Hold `mu` across the round-trip so no data-path operation can claim the
    // chip while the sync word holds the probe pattern. Lock order mu -> spi_mu
    // matches the worker's drain path.
    std::lock_guard g(s.mu);
    if (s.driver_state != internal::driver_activity::idle) {
        return error(errc::invalid_state);
    }
    const bool was_asleep = s.mode.load(std::memory_order_relaxed) == chip_mode::sleep;
    auto r = probe_chip(s);
    if (was_asleep) {
        // The first SPI frame's NSS edge woke the chip into STDBY_RC (DS §9.3).
        // Keep the mode bookkeeping (and the worker's poll gating) accurate.
        s.set_mode(chip_mode::stdby);
    }
    return r;
}

result<packet_status> sx126x::do_last_packet_status() {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_probe()
    if (auto e = wake_chip(*_state); !e) {
        return error(e.error());
    }
    // GetPacketStatus (§13.5.3): rssi_pkt, snr_pkt, signal_rssi_pkt.
    std::array<uint8_t, 3> r{};
    if (auto e = _state->read_command(internal::op_get_packet_status, r); !e) {
        return error(e.error());
    }
    return internal::decode_packet_status(r);
}

result<quanta::electro::centi_dbm> sx126x::do_current_rssi() {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_probe()
    if (auto e = wake_chip(*_state); !e) {
        return error(e.error());
    }
    // GetRssiInst (§13.5.4): instantaneous RSSI of the current channel.
    std::array<uint8_t, 1> r{};
    if (auto e = _state->read_command(internal::op_get_rssi_inst, r); !e) {
        return error(e.error());
    }
    return internal::decode_rssi_byte(r[0]);
}

result<reception> sx126x::do_reception_state() {
    if (!_state) {
        return error(errc::invalid_state);
    }
    auto& s = *_state;
    // The state is valid only while the chip receives.
    if (s.mode.load(std::memory_order_relaxed) != chip_mode::rx) {
        return reception::none;
    }
    // A chip that is receiving holds BUSY high only for its short IRQ pulses.
    // BUSY that stays high longer means that the chip is not receiving now: it
    // is in a sleep window of a duty-cycled listen, starting its TCXO, or
    // processing a command. A frame would get no valid reply in a sleep window,
    // so the call returns the state that it already tracks. The worker's poll
    // resets a tracked preamble that a sleep window ended. Wait without `mu`,
    // so that the wait blocks neither the worker nor other calls.
    const bool awake = s.wait_awake(internal::observe_busy_limit);

    // Hold `mu` across the read and the update, as the worker does. Otherwise
    // this read could record a preamble after the worker has already handled
    // the end of that packet.
    std::lock_guard g(s.mu);
    if (s.mode.load(std::memory_order_relaxed) != chip_mode::rx) {
        return reception::none;
    }
    if (!awake) {
        return s.rx_progress.stage;
    }
    // The worker clears the IRQs and posts their events. Clear here only the
    // preamble, header and timeout IRQs that are not routed to DIO1: the worker
    // posts no event for them, and the state already holds them. Otherwise a
    // header error in a leave_pending listen hides every later packet, and a
    // preamble that a sleep window ended stays recorded, and every later read in a
    // receive window would report it again. A bit that was recorded before a
    // sleep window is still reported once, by the first read after it. As a
    // result, the call can report a packet that is not arriving. A clear of the
    // bit without a read could instead hide a preamble that the new window
    // detected, and a caller could then interrupt that packet. If BUSY is high
    // again once the call holds `mu`, the chip is processing a command from
    // another task, and the call returns the state that it already tracks.
    // In a leave_pending listen, the worker clears no IRQ and only rx_done is on
    // DIO1.
    const uint16_t stale = internal::reception_clear_mask(s.routed_dio1_mask());
    if (auto r = s.observe_irqs(stale, internal::observe_busy_limit); !r) {
        return error(r.error());
    }
    return s.rx_progress.stage;
}

// =============================================================================
// SX126x-specific API
// =============================================================================

result<std::optional<rx_info>> sx126x::try_adopt_pending() {
    if (!_state) {
        return error(errc::invalid_state);
    }
    auto& s = *_state;

    // Without `leave_pending`, the worker services the chip, and the IRQs are the
    // worker's: they can end an operation that is in progress. Check before the
    // lock, so that the call does not wait for a start that is in progress.
    if (!s.leave_pending) {
        return std::optional<rx_info>{};
    }

    // Held until the packet is handled, so that no other listen starts before.
    std::lock_guard mode_lock(s.mode_mu);

    // Another task can have ended the listen before this call got the lock.
    if (!s.leave_pending) {
        return std::optional<rx_info>{};
    }

    // Read and clear the IRQs as the worker does. A chip that holds a received
    // packet is in standby, so a chip that stays busy has nothing to adopt.
    uint16_t mask = 0;
    {
        std::lock_guard g(s.mu);
        auto seen = s.observe_irqs(0xFFFF, internal::observe_busy_limit);
        if (!seen) {
            return error(seen.error());
        }
        if (*seen) {
            mask = (*seen)->fresh;
        }
    }
    if (mask == 0) {
        return std::optional<rx_info>{};
    }

    const flags<irq_flag> irqs{static_cast<irq_flag>(mask)};

    if (irqs.contains(irq_flag::rx_done)) {
        // After a latched rx_done, the chip has already returned to standby
        // on its own: a duty-cycled listen stops there.
        // Update the driver's bookkeeping to match before returning.
        {
            std::lock_guard g(s.mu);
            s.driver_state = internal::driver_activity::idle;
            s.set_mode(chip_mode::stdby);
            s.duty_sleep_us = 0;
        }
        const bool crc_failed = irqs.contains(irq_flag::crc_err);
        // The packet may have arrived before this boot, so its time is unknown.
        auto drained = sx126x_drain_received(s, crc_failed, internal::no_edge);
        // The listen ended with this packet, so nothing is left to keep pending.
        // A failed restore does not lose the packet: standby and the next listen
        // try again.
        if (auto e = restore_dio1_mask(s); !e) {
            ESP_LOGW(TAG, "DIO1 mask not restored: %s", e.error().message().c_str());
        }
        s.resume_servicing();
        if (!drained) {
            return error(drained.error());
        }
        if (crc_failed) {
            return error(errc::invalid_crc);
        }
        return std::optional<rx_info>{*drained};
    }

    if (irqs.contains(irq_flag::crc_err)) {
        return error(errc::invalid_crc);
    }

    // Something else was latched (e.g. a stale tx_done). There is nothing to
    // adopt.
    return std::optional<rx_info>{};
}

result<void> sx126x::try_set_cad_params(cad_params params) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_set_frequency()
    if (auto e = wake_chip(*_state); !e) {
        return e;
    }
    return write_cad_params(*_state, params);
}

result<flags<sx126x::irq_flag>> sx126x::try_irq_status() {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_probe()
    if (auto e = wake_chip(*_state); !e) {
        return error(e.error());
    }
    std::array<uint8_t, 2> r{};
    if (auto e = _state->read_command(internal::op_get_irq_status, r); !e) {
        return error(e.error());
    }
    return flags<irq_flag>{static_cast<irq_flag>(internal::decode_irq_status(r))};
}

result<void> sx126x::try_clear_irq_status(flags<irq_flag> mask) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    auto& s = *_state;
    std::lock_guard mode_lock(s.mode_mu); // as in do_probe()
    if (auto e = wake_chip(s); !e) {
        return e;
    }
    const uint16_t bits = idfxx::to_underlying(mask);
    // Read and clear in one hold of `spi_mu`, so that the call knows which of
    // the bits were set. `mu` is not held, because the wait can last a sleep
    // window of a duty-cycled listen.
    uint16_t read_bits = 0;
    {
        std::lock_guard spi(s.spi_mu);
        if (auto e = s.wait_busy_waking(); !e) {
            return e;
        }
        auto read = read_irq_ready(s);
        if (!read) {
            return error(read.error());
        }
        if (auto e = s.wait_busy(); !e) {
            return e;
        }
        if (auto e = clear_irq_ready(s, bits); !e) {
            return e;
        }
        read_bits = *read;
    }
    // The call takes the IRQs that it clears from the worker and from
    // reception_state(), so the reception state follows its read and clear.
    std::lock_guard g(s.mu);
    s.advance_reception(read_bits, bits);
    return {};
}

// =============================================================================
// Low-level opcode access
// =============================================================================

result<void> sx126x::try_write_command(uint8_t opcode, byte_view params) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_probe()
    if (auto e = wake_chip(*_state); !e) {
        return e;
    }
    return _state->write_command(opcode, params);
}

result<void> sx126x::try_read_command(uint8_t opcode, byte_span response) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_probe()
    if (auto e = wake_chip(*_state); !e) {
        return e;
    }
    return _state->read_command(opcode, response);
}

result<void> sx126x::try_write_register(uint16_t addr, byte_view data) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_probe()
    if (auto e = wake_chip(*_state); !e) {
        return e;
    }
    return _state->write_register(addr, data);
}

result<void> sx126x::try_read_register(uint16_t addr, byte_span data) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_probe()
    if (auto e = wake_chip(*_state); !e) {
        return e;
    }
    return _state->read_register(addr, data);
}

result<void> sx126x::try_write_buffer(uint8_t offset, byte_view data) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_probe()
    if (auto e = wake_chip(*_state); !e) {
        return e;
    }
    return _state->write_buffer(offset, data);
}

result<void> sx126x::try_read_buffer(uint8_t offset, byte_span data) {
    if (!_state) {
        return error(errc::invalid_state);
    }
    std::lock_guard mode_lock(_state->mode_mu); // as in do_probe()
    if (auto e = wake_chip(*_state); !e) {
        return e;
    }
    return _state->read_buffer(offset, data);
}

} // namespace idfxx::radio

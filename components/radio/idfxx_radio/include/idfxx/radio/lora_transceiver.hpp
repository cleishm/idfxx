// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/radio/lora_transceiver>
 * @file lora_transceiver.hpp
 * @brief Abstract LoRa transceiver interface.
 *
 * @defgroup idfxx_radio Radio Component
 * @brief Abstract LoRa radio transceiver interface and shared types.
 *
 * Provides a chip-agnostic abstract base class (`idfxx::radio::lora_transceiver`). Concrete
 * drivers implement it: `idfxx::radio::sx126x` and future drivers for other chips.
 * Application code, higher-layer protocols (LoRaWAN, mesh), and event-loop
 * listeners bind to this interface rather than to any specific chip.
 *
 * Frequency, output power, sync word, and the transmit/receive operations are
 * modulation-agnostic. The LoRa modulation and packet parameters are configured
 * through `set_modulation` and `set_packet_params`.
 *
 * Depends on @ref idfxx_core for error handling. The typed events that drivers
 * post are declared in `<idfxx/radio/events>`.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/byte_view>
#include <idfxx/chrono>
#include <idfxx/error>
#include <idfxx/future>
#include <idfxx/radio/airtime.hpp>
#include <idfxx/radio/duty_cycle.hpp>
#include <idfxx/radio/types.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <quanta/decibel>
#include <quanta/frequency>

namespace idfxx::radio {

/**
 * @headerfile <idfxx/radio/lora_transceiver>
 * @brief Abstract base class for LoRa radio transceivers.
 *
 * The public interface is non-virtual. Concrete drivers (e.g.
 * `idfxx::radio::sx126x`) customize behavior by overriding the protected
 * `do_*` hooks. This is the non-virtual-interface pattern that the standard
 * library also uses (for example, `std::pmr::memory_resource`).
 *
 * Three coordinated styles are exposed:
 * - Blocking calls: `transmit`, `receive` and `scan_channel`.
 * - Future-based one-shot operations: `start_transmit`, single-shot
 *   `start_receive(buffer)` and `start_channel_scan`. Each returns an
 *   `idfxx::future`.
 * - Event-loop dispatch for packet streams: continuous and duty-cycled
 *   `start_listening`. Packets are reported through the typed events declared
 *   in `<idfxx/radio/events>`. Use `read_received` with these events.
 *
 * Futures and events coexist: one-shot operations also post their completion
 * event when an event loop is configured.
 */
class lora_transceiver {
public:
    virtual ~lora_transceiver() = default;

    lora_transceiver(const lora_transceiver&) = delete;
    lora_transceiver& operator=(const lora_transceiver&) = delete;

    // =========================================================================
    // Accessors
    // =========================================================================

    /**
     * @brief Returns the radio's current high-level mode.
     *
     * @return The current @ref chip_mode.
     */
    [[nodiscard]] chip_mode current_mode() const noexcept { return do_current_mode(); }

    /**
     * @brief Returns the configured LoRa modulation parameters.
     *
     * Reflects the most recent successful @ref try_set_modulation /
     * @ref set_modulation, or the defaults (`lora_modulation{}`) before
     * any call. Used by @ref time_on_air and @ref rx_duty_cycle_for so
     * callers need not keep their own copy of the link configuration.
     *
     * @return The configured modulation parameters.
     */
    [[nodiscard]] lora_modulation modulation() const noexcept { return _modulation; }

    /**
     * @brief Returns the configured LoRa packet framing parameters.
     *
     * Reflects the most recent successful @ref try_set_packet_params /
     * @ref set_packet_params, or the defaults (`lora_packet_params{}`)
     * before any call.
     *
     * @return The configured packet framing parameters.
     */
    [[nodiscard]] lora_packet_params packet_params() const noexcept { return _packet_params; }

    /**
     * @brief Returns the RF carrier frequency that was last set.
     *
     * @return The frequency, or `std::nullopt` if this object has not set it.
     */
    [[nodiscard]] std::optional<quanta::frequency::hertz> frequency() const noexcept {
        return _frequency;
    }

    /**
     * @brief Returns the transmit output power in effect.
     *
     * A driver can lower the power that was set, if the chip does not allow it at
     * the current frequency. The result is then the lower power.
     *
     * @return The output power, or `std::nullopt` if this object has not set it.
     */
    [[nodiscard]] std::optional<quanta::electro::dbm> output_power() const noexcept {
        return do_output_power();
    }

    /**
     * @brief Returns the output-power ramp-up time that was last set.
     *
     * @return The ramp-up time, or `std::nullopt` if this object has not set it.
     */
    [[nodiscard]] std::optional<ramp_time> output_ramp() const noexcept { return _ramp; }

    /**
     * @brief Returns the LoRa network that the sync word selects.
     *
     * @return The network, or `std::nullopt` if the driver does not know the sync
     *         word, or if it is not the sync word of a standard network.
     */
    [[nodiscard]] std::optional<lora_network> network() const noexcept { return do_network(); }

    // =========================================================================
    // Link calculations
    // =========================================================================

    /**
     * @brief Computes the time-on-air of a packet under the configured link parameters.
     *
     * Equivalent to the free function @ref idfxx::radio::time_on_air called
     * with @ref modulation and @ref packet_params.
     *
     * @param payload_length Number of payload bytes that the packet carries. A length
     *                       above @ref max_payload_length gives the air time that
     *                       such a packet would take, although a transceiver cannot
     *                       send it.
     * @return The packet's time-on-air.
     *
     * @code
     * radio.transmit(payload, radio.time_on_air(payload.size()) + 200ms);
     * @endcode
     */
    [[nodiscard]] std::chrono::microseconds time_on_air(size_t payload_length) const noexcept {
        return idfxx::radio::time_on_air(_modulation, _packet_params, payload_length);
    }

    /**
     * @brief Computes duty-cycle receive windows for the configured link parameters.
     *
     * Equivalent to the free function @ref idfxx::radio::rx_duty_cycle_for
     * called with these arguments:
     * - @ref modulation.
     * - @ref packet_params. Senders on the link are assumed to use the same
     *   packet parameters.
     * - The driver's minimum worthwhile sleep window. This window includes any
     *   oscillator start-up time that the chip needs on each wake (e.g. the
     *   SX126x TCXO delay).
     *
     * Returns `std::nullopt` when duty-cycling cannot reliably detect packets.
     * If this result is passed directly to @ref start_listening, the radio then
     * uses continuous receive.
     *
     * @param min_symbols Minimum preamble symbols that the radio must observe to
     *                    detect a packet. Must be at least 1. Leave unset for 12 at
     *                    SF5 and SF6, and 8 at other spreading factors.
     * @return The listen/sleep windows, or `std::nullopt` if duty-cycling
     *         cannot reliably detect packets.
     *
     * @code
     * radio.start_listening(radio.rx_duty_cycle_for());
     * @endcode
     */
    [[nodiscard]] std::optional<rx_duty_cycle>
    rx_duty_cycle_for(std::optional<uint16_t> min_symbols = std::nullopt) const noexcept {
        return idfxx::radio::rx_duty_cycle_for(
            _modulation, _packet_params, min_symbols, do_rx_duty_cycle_min_sleep()
        );
    }

    // =========================================================================
    // Mode control
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Puts the radio in standby mode.
     *
     * Standby stops any in-progress transmit, receive or channel scan. The
     * future of a stopped operation completes with
     * `std::errc::operation_canceled`. The radio keeps its configuration and
     * is ready for the next operation.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void standby() { unwrap(try_standby()); }

    /**
     * @brief Puts the radio in its lowest-power sleep mode.
     *
     * Sleep stops any in-progress transmit, receive or channel scan. The
     * future of a stopped operation completes with
     * `std::errc::operation_canceled`.
     *
     * Configuration is retained where the chip supports it, so the next
     * operation wakes the radio without a full reconfiguration.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void sleep() { unwrap(try_sleep()); }

    /**
     * @brief Starts continuous-receive mode.
     *
     * The radio runs continuously, posting `rx_done` (and on errors,
     * `crc_error`) events as packets arrive. Use @ref read_received to
     * extract the payload from inside the event handler. Call @ref standby
     * to stop receiving. A call while the radio listens restarts the listen.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state` when
     *         a transmit, channel scan or single-shot receive is in progress.
     */
    void start_listening() { unwrap(try_start_listening()); }

    /**
     * @brief Starts duty-cycled (periodic) receive for low-power listening.
     *
     * The radio alternates between listening for @p rx_period and sleeping
     * for @p sleep_period. It repeats this until a packet arrives or the mode
     * is changed. As with the continuous overload, packets are reported through
     * `rx_done` (and `crc_error`) events. Use @ref read_received to extract
     * the payload.
     *
     * @param rx_period    Time to listen in each cycle.
     * @param sleep_period Time to sleep in each cycle. It includes the time that
     *                     the radio needs to go to sleep and to wake.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` for a
     *         non-positive @p rx_period or @p sleep_period, and `errc::invalid_state`
     *         when a transmit, channel scan or single-shot receive is in progress.
     */
    void
    start_listening(std::chrono::microseconds rx_period, std::chrono::microseconds sleep_period) {
        unwrap(try_start_listening(rx_period, sleep_period));
    }

    /**
     * @brief Starts duty-cycled (periodic) receive from precomputed windows.
     *
     * Equivalent to `start_listening(cycle.rx_period, cycle.sleep_period)`.
     * Compute the windows with @ref rx_duty_cycle_for
     * (`<idfxx/radio/duty_cycle>`) or build them directly.
     *
     * @param cycle Listen/sleep windows for each cycle.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` for a
     *         non-positive listen or sleep window, and `errc::invalid_state` when
     *         a transmit, channel scan or single-shot receive is in progress.
     */
    void start_listening(rx_duty_cycle cycle) { unwrap(try_start_listening(cycle)); }

    /**
     * @brief Starts duty-cycled receive, falling back to continuous receive.
     *
     * Accepts the result of @ref rx_duty_cycle_for directly. When @p cycle
     * holds windows, it starts duty-cycled receive. When @p cycle is
     * `std::nullopt`, it starts continuous receive. `std::nullopt` means that
     * duty-cycling cannot reliably detect packets for the link's modulation
     * and preamble length.
     *
     * @param cycle Listen/sleep windows, or `std::nullopt` for continuous receive.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state` when
     *         a transmit, channel scan or single-shot receive is in progress.
     *
     * @code
     * radio.start_listening(radio.rx_duty_cycle_for());
     * @endcode
     */
    void start_listening(const std::optional<rx_duty_cycle>& cycle) {
        unwrap(try_start_listening(cycle));
    }

    /**
     * @brief Starts a one-shot channel-activity scan and returns a future.
     *
     * The returned future completes with the scan result (@ref cad_info).
     * When an event loop is configured, the result is also posted as a
     * `cad_done` event. The scan uses driver-default detection parameters.
     * Drivers may expose a chip-specific method to tune them (e.g.
     * `sx126x::set_cad_params`). For a blocking scan, use @ref scan_channel
     * instead.
     *
     * Dropping the future without waiting is safe: the scan continues and
     * the result remains observable through the `cad_done` event.
     *
     * @return A future completing with the scan result.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] idfxx::future<cad_info> start_channel_scan() {
        return unwrap(try_start_channel_scan());
    }

    /**
     * @brief Scans the channel for LoRa activity, blocking until the result is known.
     *
     * Runs one channel-activity-detection operation with driver-default
     * detection parameters. It blocks until the operation completes and
     * returns whether activity was detected. Intended for listen-before-talk:
     * scan, then transmit only if the channel is clear.
     *
     * Waits at most the time of 17 symbols at the configured modulation plus
     * @ref scan_guard_window.
     *
     * @return The scan result (whether activity was detected).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::timeout` if the
     *         scan does not complete in time.
     */
    [[nodiscard]] cad_info scan_channel() { return unwrap(try_scan_channel()); }

    /**
     * @brief Returns whether LoRa activity is currently detected on the channel.
     *
     * A convenience form of @ref scan_channel for listen-before-talk: scan,
     * then transmit only if the channel is clear. It waits at most as long as
     * @ref scan_channel.
     *
     * @return true if LoRa activity was detected on the channel.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::timeout` if the
     *         scan does not complete in time.
     *
     * @code
     * if (radio.channel_busy()) {
     *     // defer the transmission
     * }
     * @endcode
     */
    [[nodiscard]] bool channel_busy() { return unwrap(try_channel_busy()); }
#endif

    /**
     * @brief Puts the radio in standby mode.
     *
     * Standby stops any in-progress transmit, receive or channel scan. The
     * future of a stopped operation completes with
     * `std::errc::operation_canceled`. The radio keeps its configuration and
     * is ready for the next operation.
     *
     * @return Success, or an error.
     */
    result<void> try_standby() { return do_standby(); }

    /**
     * @brief Puts the radio in its lowest-power sleep mode.
     *
     * Sleep stops any in-progress transmit, receive or channel scan. The
     * future of a stopped operation completes with
     * `std::errc::operation_canceled`.
     *
     * Configuration is retained where the chip supports it, so the next
     * operation wakes the radio without a full reconfiguration.
     *
     * @return Success, or an error.
     */
    result<void> try_sleep() { return do_sleep(); }

    /**
     * @brief Starts continuous-receive mode.
     *
     * Packets are reported through `rx_done` (and `crc_error`) events. Use
     * @ref try_read_received to extract the payload. Call @ref try_standby
     * to stop receiving. A call while the radio listens restarts the listen.
     *
     * @return Success, or an error.
     * @retval invalid_state A transmit, channel scan or single-shot receive is in progress.
     */
    [[nodiscard]] result<void> try_start_listening() { return do_start_listening(); }

    /**
     * @brief Starts duty-cycled (periodic) receive for low-power listening.
     * @param rx_period    Time to listen in each cycle.
     * @param sleep_period Time to sleep in each cycle. It includes the time that
     *                     the radio needs to go to sleep and to wake.
     * @return Success, or an error.
     * @retval invalid_arg @p rx_period or @p sleep_period is not positive, or is shorter than the
     * radio supports.
     * @retval invalid_state A transmit, channel scan or single-shot receive is in progress.
     * @retval not_supported The driver has no hardware duty-cycled listening.
     */
    [[nodiscard]] result<void> try_start_listening(
        std::chrono::microseconds rx_period,
        std::chrono::microseconds sleep_period
    ) {
        if (rx_period <= std::chrono::microseconds::zero() ||
            sleep_period <= std::chrono::microseconds::zero()) {
            return error(errc::invalid_arg);
        }
        return do_start_listening(rx_period, sleep_period);
    }

    /**
     * @brief Starts duty-cycled (periodic) receive from precomputed windows.
     *
     * Equivalent to `try_start_listening(cycle.rx_period, cycle.sleep_period)`.
     *
     * @param cycle Listen/sleep windows for each cycle.
     * @return Success, or an error.
     * @retval invalid_arg The listen or sleep window is not positive.
     * @retval invalid_state A transmit, channel scan or single-shot receive is in progress.
     * @retval not_supported The driver has no hardware duty-cycled listening.
     */
    [[nodiscard]] result<void> try_start_listening(rx_duty_cycle cycle) {
        return try_start_listening(cycle.rx_period, cycle.sleep_period);
    }

    /**
     * @brief Starts duty-cycled receive, falling back to continuous receive.
     *
     * Accepts the result of @ref rx_duty_cycle_for directly. When @p cycle
     * holds windows, it starts duty-cycled receive. When @p cycle is
     * `std::nullopt`, it starts continuous receive.
     *
     * @param cycle Listen/sleep windows, or `std::nullopt` for continuous receive.
     * @return Success, or an error.
     * @retval invalid_state A transmit, channel scan or single-shot receive is in progress.
     */
    [[nodiscard]] result<void> try_start_listening(const std::optional<rx_duty_cycle>& cycle) {
        return cycle ? try_start_listening(*cycle) : try_start_listening();
    }

    /**
     * @brief Starts a one-shot channel-activity scan and returns a future.
     *
     * The returned future completes with the scan result (@ref cad_info).
     * When an event loop is configured, the result is also posted as a
     * `cad_done` event. The future completes with `std::errc::operation_canceled` if the
     * scan is canceled by a mode change (@ref try_standby or @ref try_sleep).
     *
     * Dropping the future without waiting is safe: the scan continues and
     * the result remains observable through the `cad_done` event.
     *
     * @return A future completing with the scan result, or an error.
     * @retval invalid_state Another transmit, receive, or scan is already in progress.
     */
    [[nodiscard]] result<idfxx::future<cad_info>> try_start_channel_scan() {
        return do_start_channel_scan();
    }

    /**
     * @brief Scans the channel for LoRa activity, blocking until the result is known.
     *
     * Equivalent to @ref try_start_channel_scan followed by a wait on the
     * returned future. The wait lasts at most the time of 17 symbols at the
     * configured modulation plus @ref scan_guard_window. If the scan does not
     * complete in that time, the radio is returned to standby and
     * `errc::timeout` is reported.
     *
     * @return The scan result, or an error.
     * @retval timeout The scan did not complete in time.
     * @retval invalid_state Another transmit, receive, or scan is already in progress.
     */
    [[nodiscard]] result<cad_info> try_scan_channel() {
        auto f = try_start_channel_scan();
        if (!f) {
            return error(f.error());
        }
        const auto scan_time = detail::symbols_duration(
            _modulation, uint64_t{_max_scan_symbols} * 4, detail::rounding::up
        );
        return _await(
            *f, idfxx::chrono::detail::timeout_milliseconds(scan_time + scan_guard_window)
        );
    }

    /**
     * @brief Returns whether LoRa activity is currently detected on the channel.
     *
     * A convenience form of @ref try_scan_channel for listen-before-talk:
     * scan, then transmit only if the channel is clear. It waits at most as
     * long as @ref try_scan_channel.
     *
     * @return true if LoRa activity was detected on the channel, or an error.
     * @retval timeout The scan did not complete in time.
     * @retval invalid_state Another transmit, receive, or scan is already in progress.
     */
    [[nodiscard]] result<bool> try_channel_busy() {
        auto r = try_scan_channel();
        if (!r) {
            return error(r.error());
        }
        return r->detected;
    }

    // =========================================================================
    // Configuration
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Applies a complete link configuration.
     *
     * Sets the frequency, output power, modulation, packet framing, and
     * network (sync word) in one call. This is equivalent to calling the
     * individual setters in sequence. Both ends of a link must agree on every
     * field except the output power.
     *
     * @param link Link configuration.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` if
     *         `link.frequency` is zero, and `errc::invalid_state` while an
     *         operation or a listen is in progress.
     *
     * @code
     * radio.configure({
     *     .frequency = 915_MHz,
     *     .output_power = 14_dBm,
     *     .modulation = {.sf = idfxx::radio::spreading_factor::sf9},
     * });
     * @endcode
     */
    void configure(const lora_link& link) { unwrap(try_configure(link)); }

    /**
     * @brief Sets the RF carrier frequency.
     * @param hz Carrier frequency. The valid range depends on the chip variant.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg` if
     *         @p hz is outside the chip variant's supported range, and
     *         `errc::invalid_state` while an operation or a listen is in progress.
     */
    void set_frequency(quanta::frequency::hertz hz) { unwrap(try_set_frequency(hz)); }

    /**
     * @brief Sets the transmit output power.
     * @param power Output power. Valid range depends on the chip variant.
     *              Drivers return `errc::invalid_arg` for values outside
     *              their supported range.
     * @param ramp  Output-power ramp-up time (driver maps to nearest supported value).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state` while an operation
     *         or a listen is in progress.
     */
    void set_output_power(quanta::electro::dbm power, ramp_time ramp = ramp_time::us_200) {
        unwrap(try_set_output_power(power, ramp));
    }

    /**
     * @brief Configures the LoRa modulation parameters.
     * @param mod Spreading factor, bandwidth, coding rate and low-data-rate
     *            optimization.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state` while an operation
     *         or a listen is in progress.
     */
    void set_modulation(lora_modulation mod) { unwrap(try_set_modulation(mod)); }

    /**
     * @brief Configures the LoRa packet framing.
     * @param params Preamble, header type, CRC, IQ inversion, etc.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state` while an operation
     *         or a listen is in progress.
     */
    void set_packet_params(lora_packet_params params) { unwrap(try_set_packet_params(params)); }

    /**
     * @brief Selects the LoRa network by setting the sync word.
     *
     * Senders and receivers must select the same network to receive each
     * other's packets. Each driver maps the selection to its chip's native
     * sync-word encoding. Chip-specific raw values remain available through
     * driver-specific overloads (e.g. `sx126x::set_sync_word(uint16_t)`).
     *
     * @param network Network whose sync word to use.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_state` while an operation
     *         or a listen is in progress.
     */
    void set_sync_word(lora_network network) { unwrap(try_set_sync_word(network)); }
#endif

    /**
     * @brief Applies a complete link configuration.
     *
     * Sets the frequency, output power, modulation, packet framing, and
     * network (sync word) in one call. This is equivalent to calling the
     * individual setters in sequence, and it stops at the first failure. Both
     * ends of a link must agree on every field except the output power.
     *
     * @param link Link configuration.
     * @return Success, or the first setter's error.
     * @retval invalid_arg `link.frequency` is zero, or a field is
     *         outside the driver's supported range.
     * @retval invalid_state An operation or a listen is in progress. Call @ref try_standby first.
     */
    [[nodiscard]] result<void> try_configure(const lora_link& link) {
        if (link.frequency->count() == 0) {
            return error(errc::invalid_arg);
        }
        if (auto r = try_set_frequency(link.frequency); !r) {
            return r;
        }
        if (auto r = try_set_output_power(link.output_power, link.ramp); !r) {
            return r;
        }
        if (auto r = try_set_modulation(link.modulation); !r) {
            return r;
        }
        if (auto r = try_set_packet_params(link.packet_params); !r) {
            return r;
        }
        return try_set_sync_word(link.network);
    }

    /**
     * @brief Sets the RF carrier frequency.
     * @param hz Carrier frequency. The valid range depends on the chip variant.
     * @return Success, or an error.
     * @retval invalid_arg @p hz is outside the chip variant's supported range.
     * @retval invalid_state An operation or a listen is in progress. Call @ref try_standby first.
     */
    [[nodiscard]] result<void> try_set_frequency(quanta::frequency::hertz hz) {
        if (auto r = do_set_frequency(hz); !r) {
            return r;
        }
        _frequency = hz;
        return {};
    }

    /**
     * @brief Sets the transmit output power.
     * @param power Output power.
     * @param ramp  Output-power ramp-up time.
     * @return Success, or an error.
     * @retval invalid_arg The requested power is outside the chip variant's supported range.
     * @retval invalid_state An operation or a listen is in progress. Call @ref try_standby first.
     */
    [[nodiscard]] result<void>
    try_set_output_power(quanta::electro::dbm power, ramp_time ramp = ramp_time::us_200) {
        if (auto r = do_set_output_power(power, ramp); !r) {
            return r;
        }
        _ramp = ramp;
        return {};
    }

    /**
     * @brief Configures the LoRa modulation parameters.
     * @param mod Spreading factor, bandwidth, coding rate and low-data-rate
     *            optimization.
     * @return Success, or an error.
     * @retval invalid_state An operation or a listen is in progress. Call @ref try_standby first.
     */
    [[nodiscard]] result<void> try_set_modulation(lora_modulation mod) {
        if (auto r = do_set_modulation(mod); !r) {
            return r;
        }
        _modulation = mod;
        return {};
    }

    /**
     * @brief Configures the LoRa packet framing.
     * @param params Preamble, header type, CRC, IQ inversion, etc.
     * @return Success, or an error.
     * @retval invalid_state An operation or a listen is in progress. Call @ref try_standby first.
     */
    [[nodiscard]] result<void> try_set_packet_params(lora_packet_params params) {
        if (auto r = do_set_packet_params(params); !r) {
            return r;
        }
        _packet_params = params;
        return {};
    }

    /**
     * @brief Selects the LoRa network by setting the sync word.
     *
     * Senders and receivers must select the same network to receive each
     * other's packets. Each driver maps the selection to its chip's native
     * sync-word encoding.
     *
     * @param network Network whose sync word to use.
     * @return Success, or an error.
     * @retval invalid_state An operation or a listen is in progress. Call @ref try_standby first.
     */
    [[nodiscard]] result<void> try_set_sync_word(lora_network network) {
        return do_set_sync_word(network);
    }

    // =========================================================================
    // Data path: blocking
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Transmits a packet and blocks until completion, sizing the timeout automatically.
     *
     * Waits at most the packet's @ref time_on_air plus
     * @ref transmit_timeout_margin. The time-on-air is computed from the
     * configured link parameters.
     *
     * @param data Payload to transmit (1–255 bytes).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure or timeout.
     */
    void transmit(byte_view data) { unwrap(try_transmit(data)); }

    /**
     * @brief Transmits a packet and blocks until completion.
     * @param data    Payload to transmit (1–255 bytes).
     * @param timeout Maximum time to wait for transmit completion.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure or timeout.
     */
    template<typename Rep, typename Period>
    void transmit(byte_view data, const std::chrono::duration<Rep, Period>& timeout) {
        unwrap(try_transmit(data, timeout));
    }

    /**
     * @brief Receives a single packet, blocking until one arrives or the timeout expires.
     *
     * @param buffer  Buffer to receive into.
     * @param timeout Maximum time to wait for a packet.
     * @return Information about the received packet: its length (the number of bytes written to
     *         the start of @p buffer), RSSI and SNR.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::timeout`,
     *         `errc::invalid_crc`, and `errc::invalid_size` (the packet is
     *         larger than @p buffer and nothing is written).
     */
    template<typename Rep, typename Period>
    [[nodiscard]] rx_info
    receive(byte_span buffer, const std::chrono::duration<Rep, Period>& timeout) {
        return unwrap(try_receive(buffer, timeout));
    }
#endif

    /**
     * @brief Transmits a packet and blocks until completion, sizing the timeout automatically.
     *
     * Waits at most the packet's @ref time_on_air plus
     * @ref transmit_timeout_margin. The time-on-air is computed from the
     * configured link parameters.
     *
     * @param data Payload to transmit (1–255 bytes).
     * @return Success, or an error.
     * @retval invalid_arg The payload is empty or longer than 255 bytes.
     * @retval invalid_state Another transmit, receive, or scan is already in progress.
     * @retval timeout The transmit did not complete in time.
     */
    [[nodiscard]] result<void> try_transmit(byte_view data) {
        auto f = try_start_transmit(data);
        if (!f) {
            return error(f.error());
        }
        return _await(
            *f,
            idfxx::chrono::detail::timeout_milliseconds(
                time_on_air(data.size()) + transmit_timeout_margin
            )
        );
    }

    /**
     * @brief Transmits a packet and blocks until completion.
     *
     * Equivalent to @ref try_start_transmit followed by a wait on the
     * returned future. If the transmit does not complete within @p timeout
     * the radio is returned to standby and `errc::timeout` is reported.
     *
     * @param data    Payload to transmit (1–255 bytes).
     * @param timeout Maximum time to wait for transmit completion.
     * @return Success, or an error.
     * @retval invalid_arg The payload is empty or longer than 255 bytes.
     * @retval invalid_state Another transmit, receive, or scan is already in progress.
     * @retval timeout The transmit did not complete within the specified duration.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void>
    try_transmit(byte_view data, const std::chrono::duration<Rep, Period>& timeout) {
        auto f = try_start_transmit(data);
        if (!f) {
            return error(f.error());
        }
        return _await(*f, idfxx::chrono::detail::timeout_milliseconds(timeout));
    }

    /**
     * @brief Receives a single packet, blocking until one arrives or the timeout expires.
     *
     * Equivalent to @ref try_start_receive(byte_span) followed by a
     * wait on the returned future. If no packet arrives within @p timeout the
     * radio is returned to standby and `errc::timeout` is reported.
     *
     * @param buffer  Buffer to receive into. Size it for the largest packet
     *                expected (at most @ref max_payload_length bytes).
     * @param timeout Maximum time to wait for a packet.
     * @return Information about the received packet (its length is the number of bytes written
     *         to the start of @p buffer), or an error.
     * @retval timeout No packet arrived within the timeout.
     * @retval invalid_crc The received packet, or its header, failed its CRC check.
     * @retval fail The packet could not be read from the chip. The error can also be the
     *         driver's bus error.
     * @retval invalid_size The packet was larger than @p buffer. Nothing was
     *         written and the packet is discarded.
     * @retval invalid_state Another transmit, receive, or scan is already in progress.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<rx_info>
    try_receive(byte_span buffer, const std::chrono::duration<Rep, Period>& timeout) {
        auto f = try_start_receive(buffer);
        if (!f) {
            return error(f.error());
        }
        return _await(*f, idfxx::chrono::detail::timeout_milliseconds(timeout));
    }

    // =========================================================================
    // Data path: async
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Starts a transmit and returns a future tracking its completion.
     *
     * This is the non-blocking form of @ref transmit. The call returns as
     * soon as the packet is staged and transmission has started. The caller's
     * task can then do other work and wait on the returned future when it
     * needs the result. When an event loop is configured, completion is also
     * posted as a `tx_done` event.
     *
     * Only one data-path operation may be in progress at a time. Calling this
     * (or any other transmit/receive/scan) again before completion returns
     * `errc::invalid_state`. There is no built-in transmit timeout. Wait on
     * the future with `try_wait_for()` and a timeout based on
     * @ref time_on_air. Call @ref standby to cancel the operation if it never
     * completes.
     *
     * Dropping the future without waiting is safe: the transmission continues
     * and completion remains observable through the `tx_done` event.
     *
     * @param data Payload to transmit (1–255 bytes). The payload is staged
     *             on-chip before this call returns, so the buffer need not
     *             outlive the call.
     * @return A future completing when the packet has been sent.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] idfxx::future<void> start_transmit(byte_view data) {
        return unwrap(try_start_transmit(data));
    }

    /**
     * @brief Starts a single-shot receive into the caller's buffer.
     *
     * Receives exactly one packet. The radio listens until a packet arrives.
     * It then copies the payload into @p buffer, completes the returned future
     * with the packet's @ref rx_info, and returns to standby. A packet larger
     * than @p buffer is never truncated. Instead, nothing is written and the
     * future fails with `errc::invalid_size`. Size the buffer for the largest
     * packet expected (at most @ref max_payload_length bytes). For a packet
     * stream, use the continuous or duty-cycled @ref start_listening overloads
     * instead.
     *
     * @p buffer must remain valid until the future completes or the
     * operation is canceled by a mode change (@ref standby or @ref sleep).
     *
     * The packet is delivered exactly once, into @p buffer: it is not queued
     * for @ref read_received. Dropping the future without waiting is safe: the
     * receive continues, the payload is still written to @p buffer, and
     * completion remains observable through the `rx_done` event.
     *
     * @param buffer Buffer to receive the payload into.
     * @return A future completing with information about the received packet (its length is
     *         the number of bytes written to the start of @p buffer).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] idfxx::future<rx_info> start_receive(byte_span buffer) {
        return unwrap(try_start_receive(buffer));
    }

    /**
     * @brief Pops the oldest undelivered packet into the caller's buffer.
     *
     * Typically called from a `rx_done` event handler while listening
     * (@ref start_listening). Packets that arrive while listening are queued
     * in a small driver-internal FIFO. A handler that runs after a delay
     * therefore still collects every packet in arrival order, with one pop per
     * `rx_done` event. Only packets received while listening are queued:
     * - A single-shot @ref receive or @ref start_receive delivers its packet
     *   into the caller's buffer instead.
     * - Packets that fail their CRC check (reported as `crc_error`) are
     *   discarded.
     *
     * When the FIFO overflows, the oldest packet is dropped. Always pair the
     * copied bytes with the @ref rx_info that this call returns. After an
     * overflow, the `rx_done` event may describe a dropped packet.
     *
     * A packet larger than @p buffer is never truncated. Instead, it is popped
     * and discarded, and `errc::invalid_size` is reported. Size the buffer for
     * the largest packet expected (at most @ref max_payload_length bytes).
     *
     * @param buffer Buffer to copy the payload into.
     * @return Information about the packet: its length (the number of bytes written to the
     *         start of @p buffer), RSSI and SNR.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::not_found` when
     *         nothing is queued and `errc::invalid_size` when the packet did
     *         not fit.
     */
    [[nodiscard]] rx_info read_received(byte_span buffer) {
        return unwrap(try_read_received(buffer));
    }
#endif

    /**
     * @brief Starts a transmit and returns a future tracking its completion.
     *
     * The call returns as soon as the packet is staged and transmission has
     * started. The returned future completes when the packet has been sent
     * (or with `std::errc::operation_canceled` if the operation is canceled by a mode
     * change). When an event loop is configured, completion is also posted as
     * a `tx_done` event. Only one data-path operation may be in progress at a
     * time.
     *
     * Dropping the future without waiting is safe: the transmission continues
     * and completion remains observable through the `tx_done` event.
     *
     * @param data Payload to transmit (1–255 bytes). The payload is staged
     *             on-chip before this call returns, so the buffer need not
     *             outlive the call.
     * @return A future completing when the packet has been sent, or an error.
     * @retval invalid_arg The payload is empty or longer than 255 bytes.
     * @retval invalid_state Another transmit, receive, or scan is already in progress.
     */
    [[nodiscard]] result<idfxx::future<void>> try_start_transmit(byte_view data) {
        if (data.empty() || data.size() > max_payload_length) {
            return error(errc::invalid_arg);
        }
        return do_start_transmit(data);
    }

    /**
     * @brief Starts a single-shot receive into the caller's buffer.
     *
     * Receives exactly one packet. The radio listens until a packet arrives.
     * It then copies the payload into @p buffer, completes the returned future
     * with the packet's @ref rx_info, and returns to standby. The future
     * completes with an error in these cases:
     * - `errc::invalid_crc` if the packet, or its header, failed its CRC check.
     * - `errc::fail`, or the driver's bus error, if the packet could not be read from
     *   the chip.
     * - `errc::invalid_size` if the packet was larger than @p buffer. Nothing
     *   is written and the packet is discarded. Size the buffer for the
     *   largest packet expected (at most @ref max_payload_length bytes).
     * - `std::errc::operation_canceled` if the operation is canceled by a mode change
     *   (@ref try_standby or @ref try_sleep).
     *
     * @p buffer must remain valid until the future completes or the
     * operation is canceled.
     *
     * The packet is delivered exactly once, into @p buffer: it is not queued
     * for @ref try_read_received. Dropping the future without waiting is safe:
     * the receive continues, the payload is still written to @p buffer, and
     * completion remains observable through the `rx_done` event.
     *
     * @param buffer Buffer to receive the payload into.
     * @return A future completing with information about the received packet (its length is
     *         the number of bytes written to the start of @p buffer), or an error.
     * @retval invalid_state Another transmit, receive, or scan is already in progress.
     */
    [[nodiscard]] result<idfxx::future<rx_info>> try_start_receive(byte_span buffer) {
        return do_start_receive(buffer);
    }

    /**
     * @brief Pops the oldest undelivered packet into the caller's buffer.
     *
     * Packets that arrive while listening are queued in a small
     * driver-internal FIFO (see @ref read_received). Single-shot receives
     * deliver into the caller's buffer and are not queued. Always pair the
     * copied bytes with the @ref rx_info that this call returns. After an
     * overflow, the `rx_done` event may describe a dropped packet.
     *
     * @param buffer Buffer to copy the payload into. Size it for the largest
     *               packet expected (at most @ref max_payload_length bytes).
     * @return Information about the packet (its length is the number of bytes written to the
     *         start of @p buffer), or an error.
     * @retval not_found No undelivered packet is queued.
     * @retval invalid_size The packet was larger than @p buffer. It was popped
     *         and discarded, and nothing was written.
     */
    [[nodiscard]] result<rx_info> try_read_received(byte_span buffer) {
        return do_read_received(buffer);
    }

    // =========================================================================
    // Status
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Confirms the radio chip is present and answering.
     *
     * A driver can initialize successfully with nothing attached, because an
     * idle bus can look like a ready chip. This call therefore exchanges data
     * with the chip in a way that a missing or unresponsive chip cannot
     * satisfy. It leaves the radio's configuration unchanged. A driver
     * constructed with a cold start performs this check itself. Call it
     * explicitly after a warm start, or at any later point to confirm that the
     * chip is still answering. A sleeping radio may need to be woken to
     * answer. It is then left in standby (see @ref current_mode).
     *
     * @pre No transmit, receive, or channel scan is in progress.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::not_found` if no
     *         chip answers.
     *
     * @code
     * idfxx::radio::sx126x radio(bus, {..., .nreset = idfxx::gpio::nc(), .warm_start = true});
     * radio.probe();  // throws if the module is missing
     * @endcode
     */
    void probe() { unwrap(try_probe()); }

    /**
     * @brief Returns detailed status for the most recent packet.
     * @return Packet status (RSSI and SNR).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] packet_status last_packet_status() { return unwrap(try_last_packet_status()); }

    /**
     * @brief Returns the instantaneous RSSI on the configured channel.
     *
     * The value is meaningful only while the radio receives. The call can wake a
     * sleeping chip. The chip is then in standby.
     *
     * @return The RSSI.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] quanta::electro::centi_dbm current_rssi() { return unwrap(try_current_rssi()); }

    /**
     * @brief Returns how far the reception of an arriving packet has progressed.
     *
     * Check it before standby, sleep, retuning or transmit, so that the call does not interrupt a
     * packet that is arriving.
     *
     * - The result is @ref reception::none unless the radio is receiving: listening, or in a
     *   single-shot receive.
     * - The call does not wake a sleeping chip and does not end a duty-cycled listen. A chip that
     *   is in a sleep window of a duty-cycled listen is not receiving a packet. The result is then
     *   @ref reception::none, or for a short time a preamble that the chip detected before the
     *   sleep window.
     * - Some chips (for example the SX126x) give no signal when a detected preamble is noise and
     *   no packet follows. The driver then returns the result to @ref reception::none after a
     *   time that depends on the packet params: for a variable-length header, the time of the
     *   preamble and the header. The documentation of each driver gives the time and when it
     *   applies. Limit how long you wait on @ref reception::preamble.
     * - A packet with a fixed-length header (@ref header_type::fixed) goes from
     *   @ref reception::preamble to @ref reception::none, with no @ref reception::header stage.
     *
     * @return The reception stage.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     *
     * @code
     * // Let an arriving packet finish before the radio sleeps, for at most 2 s.
     * auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
     * while (radio.reception_state() != idfxx::radio::reception::none &&
     *        std::chrono::steady_clock::now() < deadline) {
     *     idfxx::delay(std::chrono::milliseconds(10));
     * }
     * radio.sleep();
     * @endcode
     */
    [[nodiscard]] reception reception_state() { return unwrap(try_reception_state()); }
#endif

    /**
     * @brief Confirms the radio chip is present and answering.
     *
     * Exchanges data with the chip in a way that a missing or unresponsive
     * chip cannot satisfy. It leaves the radio's configuration unchanged. A
     * sleeping radio may need to be woken to answer. It is then left in
     * standby.
     *
     * @return Success if a chip answers, or an error.
     * @retval not_found No chip answered.
     * @retval invalid_state A transmit, receive, or scan is in progress.
     */
    [[nodiscard]] result<void> try_probe() { return do_probe(); }

    /**
     * @brief Returns detailed status for the most recent packet.
     * @return Packet status, or an error.
     */
    [[nodiscard]] result<packet_status> try_last_packet_status() { return do_last_packet_status(); }

    /**
     * @brief Returns the instantaneous RSSI on the configured channel.
     *
     * The value is meaningful only while the radio receives. The call can wake a
     * sleeping chip. The chip is then in standby.
     *
     * @return The RSSI, or an error.
     */
    [[nodiscard]] result<quanta::electro::centi_dbm> try_current_rssi() {
        return do_current_rssi();
    }

    /**
     * @brief Returns how far the reception of an arriving packet has progressed.
     *
     * Check it before standby, sleep, retuning or transmit, so that the call does not interrupt a
     * packet that is arriving.
     *
     * - The result is @ref reception::none unless the radio is receiving: listening, or in a
     *   single-shot receive.
     * - The call does not wake a sleeping chip and does not end a duty-cycled listen. A chip that
     *   is in a sleep window of a duty-cycled listen is not receiving a packet. The result is then
     *   @ref reception::none, or for a short time a preamble that the chip detected before the
     *   sleep window.
     * - Some chips (for example the SX126x) give no signal when a detected preamble is noise and
     *   no packet follows. The driver then returns the result to @ref reception::none after a
     *   time that depends on the packet params: for a variable-length header, the time of the
     *   preamble and the header. The documentation of each driver gives the time and when it
     *   applies. Limit how long you wait on @ref reception::preamble.
     * - A packet with a fixed-length header (@ref header_type::fixed) goes from
     *   @ref reception::preamble to @ref reception::none, with no @ref reception::header stage.
     *
     * @return The reception stage, or an error.
     */
    [[nodiscard]] result<reception> try_reception_state() { return do_reception_state(); }

    /// Maximum LoRa payload length in bytes.
    static constexpr size_t max_payload_length = 255;

    /// Margin that the blocking @ref transmit overload without a timeout adds
    /// to the packet's time-on-air to set its own wait. It covers command
    /// staging, PA ramp-up, and scheduling latency in addition to the
    /// time-on-air itself.
    static constexpr std::chrono::milliseconds transmit_timeout_margin{250};

    /// Margin that the blocking @ref scan_channel and @ref channel_busy add to
    /// the time of the longest channel scan, which is 17 symbols at the
    /// configured modulation. They wait at most for the sum, then cancel the scan
    /// and report `errc::timeout`. The margin covers the start of the scan and
    /// scheduling latency.
    static constexpr std::chrono::milliseconds scan_guard_window{1000};

protected:
    lora_transceiver() = default;
    lora_transceiver(lora_transceiver&&) noexcept = default;
    lora_transceiver& operator=(lora_transceiver&&) noexcept = default;

    // =========================================================================
    // Customization hooks
    //
    // Concrete drivers override these (typically privately). Each hook
    // implements the correspondingly named public method. The public methods
    // have already performed the argument validation that is common to all
    // chips (payload length, positive durations).
    // =========================================================================

    /// Hook for @ref current_mode.
    [[nodiscard]] virtual chip_mode do_current_mode() const noexcept = 0;

    /// Hook for @ref try_standby.
    [[nodiscard]] virtual result<void> do_standby() = 0;
    /// Hook for @ref try_sleep.
    [[nodiscard]] virtual result<void> do_sleep() = 0;
    /// Hook for @ref try_start_listening() (continuous receive).
    [[nodiscard]] virtual result<void> do_start_listening() = 0;
    /// Hook for @ref try_start_listening(std::chrono::microseconds, std::chrono::microseconds)
    /// (duty-cycled receive). Both durations are positive. Hardware
    /// duty-cycled listening is optional: drivers whose chip cannot listen
    /// autonomously keep this default, which reports `errc::not_supported`.
    [[nodiscard]] virtual result<void> do_start_listening(
        std::chrono::microseconds rx_period,
        std::chrono::microseconds sleep_period
    ) {
        (void)rx_period;
        (void)sleep_period;
        return error(errc::not_supported);
    }
    /// Hook for @ref try_start_channel_scan. The returned future must
    /// complete with the scan result, or with `std::errc::operation_canceled` if the
    /// operation is canceled (standby, sleep, or driver teardown).
    [[nodiscard]] virtual result<idfxx::future<cad_info>> do_start_channel_scan() = 0;

    /// Hook for @ref output_power. Report the power that the chip uses, or
    /// `std::nullopt` if the driver has not set it.
    [[nodiscard]] virtual std::optional<quanta::electro::dbm> do_output_power() const noexcept = 0;
    /// Hook for @ref network. Report `std::nullopt` if the driver does not know the
    /// sync word, or if it selects no standard network.
    [[nodiscard]] virtual std::optional<lora_network> do_network() const noexcept = 0;

    /// Hook for @ref try_set_frequency. This and the other setters report
    /// `errc::invalid_state` while an operation or a listen is in progress.
    [[nodiscard]] virtual result<void> do_set_frequency(quanta::frequency::hertz hz) = 0;
    /// Hook for @ref try_set_output_power.
    [[nodiscard]] virtual result<void>
    do_set_output_power(quanta::electro::dbm power, ramp_time ramp) = 0;
    /// Hook for @ref try_set_modulation.
    [[nodiscard]] virtual result<void> do_set_modulation(lora_modulation mod) = 0;
    /// Hook for @ref try_set_packet_params.
    [[nodiscard]] virtual result<void> do_set_packet_params(lora_packet_params params) = 0;
    /// Hook for @ref try_set_sync_word.
    [[nodiscard]] virtual result<void> do_set_sync_word(lora_network network) = 0;

    /// Hook for @ref try_start_transmit. The payload is non-empty and at most
    /// @ref max_payload_length bytes. It is staged before the hook returns, so
    /// the caller's buffer need not outlive the call. The returned future
    /// must complete when the packet has been sent, or with
    /// `std::errc::operation_canceled` if the operation is canceled (standby, sleep, or
    /// driver teardown).
    [[nodiscard]] virtual result<idfxx::future<void>> do_start_transmit(byte_view data) = 0;
    /// Hook for @ref try_start_receive(byte_span) (single-shot
    /// receive). The returned future must complete with the received packet's
    /// info, or with `std::errc::operation_canceled` if the operation is canceled
    /// (standby, sleep, or driver teardown). On CRC failure it completes with
    /// `errc::invalid_crc`. If the packet is larger than the buffer, it
    /// completes with `errc::invalid_size`. Never truncate. The buffer must
    /// never be written after the future completes. Never complete with
    /// `errc::timeout`, which means that the operation is still pending. Set
    /// @ref rx_info::received_at as its documentation describes.
    [[nodiscard]] virtual result<idfxx::future<rx_info>> do_start_receive(byte_span buffer) = 0;
    /// Hook for @ref try_read_received. Must pop the oldest queued packet.
    /// Report `errc::not_found` when none is queued. If the packet is larger
    /// than the buffer, pop and discard it and report `errc::invalid_size`.
    /// Never truncate. Report the @ref rx_info that was recorded when the
    /// packet arrived, with @ref rx_info::received_at as its documentation
    /// describes.
    [[nodiscard]] virtual result<rx_info> do_read_received(byte_span buffer) = 0;

    /// Hook for @ref try_probe. Must exchange data with the chip in a way that
    /// an absent or unresponsive chip cannot satisfy (e.g. write a register and
    /// read it back). Report `errc::not_found` if the chip fails this check.
    /// Leave the chip's configuration unchanged. If the chip has to be woken to
    /// answer, leave it in standby and reflect that in @ref do_current_mode.
    [[nodiscard]] virtual result<void> do_probe() = 0;
    /// Hook for @ref try_last_packet_status.
    [[nodiscard]] virtual result<packet_status> do_last_packet_status() = 0;
    /// Hook for @ref try_current_rssi.
    [[nodiscard]] virtual result<quanta::electro::centi_dbm> do_current_rssi() = 0;
    /// Hook for @ref try_reception_state. Report @ref reception::none unless the chip is
    /// receiving. Never wake a sleeping chip or end a duty-cycled listen to answer: report
    /// @ref reception::none for a chip in a sleep window. Return to @ref reception::none when a
    /// packet ends (received, or failed its header or payload CRC) and when a new operation
    /// starts. If the chip gives no signal when a detected preamble is noise, return to
    /// @ref reception::none when no header and no packet end follow the preamble in the time that
    /// a packet takes to reach them.
    [[nodiscard]] virtual result<reception> do_reception_state() = 0;

    /// Hook for @ref rx_duty_cycle_for. Returns the shortest sleep window worth
    /// duty-cycling for on this chip. Drivers add any oscillator start-up time
    /// that the chip needs on each wake to the generic default (e.g. the SX126x
    /// adds its configured TCXO start-up delay).
    [[nodiscard]] virtual std::chrono::microseconds do_rx_duty_cycle_min_sleep() const noexcept {
        return default_min_rx_sleep;
    }

private:
    // Longest channel scan, in symbols. A scan listens for at most 16 symbols.
    // The chip then processes the result for about half a symbol.
    static constexpr uint32_t _max_scan_symbols = 17;

    // Link parameters applied by the last successful try_set_modulation /
    // try_set_packet_params. modulation()/packet_params() return them, and
    // the time_on_air/rx_duty_cycle_for members use them.
    lora_modulation _modulation{};
    lora_packet_params _packet_params{};

    // Applied by the last successful try_set_frequency / try_set_output_power.
    std::optional<quanta::frequency::hertz> _frequency;
    std::optional<ramp_time> _ramp;

    // Common final step of the blocking methods (try_transmit / try_receive /
    // try_scan_channel). It waits for the operation's future. If the
    // operation does not complete in time, it cancels the operation via
    // try_standby and reports the resulting cancellation error as
    // `errc::timeout`.
    template<typename T>
    [[nodiscard]] result<T> _await(const idfxx::future<T>& f, std::chrono::milliseconds timeout) {
        auto r = f.try_wait_for(timeout);
        if (r || r.error() != errc::timeout) {
            return r;
        }
        // The completion IRQ may arrive between the wait timing out and the
        // cancel below. Only cancel an operation that is still pending.
        if (f.done()) {
            return f.try_wait();
        }
        try_standby();
        auto late = f.try_wait_for(std::chrono::milliseconds{0});
        if (late || late.error() != std::errc::operation_canceled) {
            return late;
        }
        return error(errc::timeout); // our own cancellation, reported as a timeout
    }
};

} // namespace idfxx::radio

/** @} */ // end of idfxx_radio

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "sx126x_internal.hpp"

#include <idfxx/radio/sx126x>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace idfxx::radio {

namespace internal = sx126x_internal;

namespace {

constexpr const char* TAG = "idfxx::radio::sx126x::isr";

// Ends the operation of an `expected` activity: parks the chip-mode bookkeeping
// (and RF switch) in standby, returns the driver to idle and completes the
// in-flight latch. `fill` writes the operation's result fields first. No-op if
// the driver is no longer in `expected` activity. A cancellation has then parked
// the driver already, and another operation can have started. Used by the tx_done and
// cad_done paths. rx_done is handled by sx126x_drain_received instead. That
// function parks only when a single-shot or duty-cycled receive was in flight
// (a continuous receive stays in rx), and it copies the payload out under the
// same lock.
template<typename Fill>
void park_and_complete(sx126x::state& s, internal::driver_activity expected, Fill&& fill) {
    std::lock_guard g(s.mu);
    if (s.driver_state != expected) {
        return;
    }
    s.mode = chip_mode::stdby;
    sx126x_set_rf_switch(s, chip_mode::stdby);
    s.driver_state = internal::driver_activity::idle;
    if (auto latch = std::move(s.active_op)) {
        fill(*latch);
        latch->complete();
    }
}

// Posts an event if an event loop is configured. The worker has no caller to
// return an error to, so it logs the failure.
template<typename... Args>
void post_event(event_loop* loop, const Args&... args) {
    if (!loop) {
        return;
    }
    if (auto r = loop->try_post(args...); !r) {
        ESP_LOGW(TAG, "failed to post an event: %s", r.error().message().c_str());
    }
}

} // namespace

// Drains one received packet out of the chip. It reads GetRxBufferStatus and
// GetPacketStatus, then delivers the payload exactly once under `mu`. A
// pending single-shot receive owns the packet. The packet is read straight
// into the caller's buffer and the latch is completed under the same lock, so
// a cancellation can never interleave between the copy and the completion.
// Otherwise (listening, or a packet that the chip received on its own), the
// payload is committed to the receive FIFO for read_received. A CRC-failed
// packet is discarded without touching either. The single-shot latch
// completes with invalid_crc, and the worker posts crc_error rather than
// rx_done. Committing the packet would leave every later pop one packet behind
// its event. `edge_us` is the time of the DIO1 edge that rx_done raised, or
// no_edge if the caller does not know it. External linkage: this is also the
// recovery path of sx126x::try_adopt_pending().
result<rx_info> sx126x_drain_received(sx126x::state& s, bool crc_failed, int64_t edge_us) {
    rx_info info{};
    uint8_t rx_offset = 0;
    // The time of GetRxBufferStatus, which tells which packet this drain reads.
    int64_t read_us = 0;
    // steady_clock at `read_us`. steady_clock can read another timer than
    // esp_timer, so the receive time is this less the time since the edge.
    std::chrono::steady_clock::time_point steady_at_read{};

    auto status = [&]() -> result<void> {
        // GetRxBufferStatus (§13.5.2) -> [payload_len, rx_start_buffer_ptr].
        std::array<uint8_t, 2> rxs{};
        if (auto e = s.read_command(internal::op_get_rx_buffer_status, rxs); !e) {
            return e;
        }
        if (edge_us != internal::no_edge) {
            read_us = esp_timer_get_time();
            steady_at_read = std::chrono::steady_clock::now();
        }
        info.length = rxs[0];
        rx_offset = rxs[1];

        // GetPacketStatus (§13.5.3) -> [rssi_pkt, snr_pkt, signal_rssi_pkt].
        std::array<uint8_t, 3> pkt{};
        if (auto e = s.read_command(internal::op_get_packet_status, pkt); !e) {
            return e;
        }
        auto ps = internal::decode_packet_status(pkt);
        info.rssi = ps.rssi;
        info.snr = ps.snr;
        return {};
    }();

    std::lock_guard g(s.mu);

    if (status && edge_us != internal::no_edge && s.last_modulation &&
        internal::edge_is_latest_packet(
            edge_us, read_us, internal::min_time_on_air(*s.last_modulation, info.length)
        )) {
        info.received_at = steady_at_read - std::chrono::microseconds(read_us - edge_us);
    }

    // A single-shot receive ends here whatever happens next. The chip has
    // already returned to standby on its own, so park the bookkeeping and
    // detach the latch (a cancellation may have done so already). The latch is
    // completed below with the payload, or with an error.
    std::shared_ptr<internal::op_latch> single;
    if (s.driver_state == internal::driver_activity::rx_single) {
        s.mode = chip_mode::stdby;
        sx126x_set_rf_switch(s, chip_mode::stdby);
        s.driver_state = internal::driver_activity::idle;
        single = std::move(s.active_op);
    } else if (s.driver_state == internal::driver_activity::rx_continuous &&
               s.duty_sleep_us.load(std::memory_order_relaxed) != 0) {
        // A duty-cycled listen also ends with its first packet (§13.1.7): the
        // chip goes to standby. Park the bookkeeping to match, unless a new
        // listen has started since the packet ended. A start that is in
        // progress holds mode_mu, and a chip that has started a new listen is
        // receiving or in a sleep window.
        std::unique_lock arm(s.mode_mu, std::try_to_lock);
        if (arm.owns_lock() && !s.chip_listening()) {
            s.mode = chip_mode::stdby;
            sx126x_set_rf_switch(s, chip_mode::stdby);
            s.driver_state = internal::driver_activity::idle;
            s.duty_sleep_us = 0;
        }
    }
    auto fail_single = [&](errc code) {
        if (single) {
            single->rx_target = {};
            single->complete(make_error_code(code));
        }
    };

    if (!status) {
        fail_single(errc::fail);
        return error(status.error());
    }
    if (crc_failed) {
        fail_single(errc::invalid_crc);
        return info;
    }

    // A single-shot receive owns this packet: read the payload (ReadBuffer,
    // §13.2.4) straight into the caller's buffer and complete the latch. It
    // never enters the FIFO, because the caller already has the bytes. Queuing
    // a copy would either deliver the packet twice to a mixed-mode rx_done
    // handler or silently fill the ring for a futures-only one. A packet that
    // does not fit is not truncated: nothing is written and the future fails
    // with invalid_size (the rx_done event still carries the full rx_info).
    if (single) {
        if (info.length > single->rx_target.size()) {
            fail_single(errc::invalid_size);
            return info;
        }
        if (info.length > 0) {
            if (auto e = s.read_buffer(rx_offset, single->rx_target.first(info.length)); !e) {
                fail_single(errc::fail);
                return error(e.error());
            }
        }
        single->rx = info;
        single->rx_target = {};
        single->complete();
        return info;
    }

    // Otherwise the packet belongs to the FIFO: read the full payload into the
    // tail slot. Only the worker writes the ring, and pops leave the tail index
    // unchanged, so the worker owns the slot. The slot is committed only after
    // a successful read.
    if (s.rx_ring_count == sx126x::state::rx_ring_slots) {
        // Full: the consumer is more than a ring's worth of packets behind.
        // Drop the oldest, because the newest packet is the one still worth
        // acting on.
        ESP_LOGW(TAG, "rx ring full — dropping the oldest unread packet");
        s.rx_ring_head = (s.rx_ring_head + 1) % sx126x::state::rx_ring_slots;
        --s.rx_ring_count;
    }
    auto& slot = s.rx_ring[(s.rx_ring_head + s.rx_ring_count) % sx126x::state::rx_ring_slots];
    if (info.length > 0) {
        if (auto e = s.read_buffer(rx_offset, {slot.buf.data(), info.length}); !e) {
            return error(e.error());
        }
    }
    slot.info = info;
    ++s.rx_ring_count;
    return info;
}

void sx126x_dio1_isr_thunk(void* arg) {
    auto* state = static_cast<sx126x::state*>(arg);
    if (state && state->worker) {
        // An ISR that runs after the worker has cleared the IRQ that raised
        // the edge finds DIO1 low. Its time is not the time of that IRQ.
        if (state->cfg.dio1->get_level() == gpio::level::high) {
            state->dio1_edge_us.store(esp_timer_get_time());
        }
        bool need_yield = state->worker->notify_from_isr();
        if (need_yield) {
            portYIELD_FROM_ISR();
        }
    }
}

void sx126x_worker_fn(task::self& self, sx126x::state* sp) {
    if (!sp) {
        return;
    }
    sx126x::state& s = *sp;
    event_loop* const loop = s.cfg.loop; // may be null — posting is then skipped

    const auto limit = s.awake_busy_limit();
    constexpr std::chrono::microseconds poll_period = std::chrono::seconds{1};
    // Wait before the worker tries again to read or clear IRQs that it could
    // not read or clear.
    constexpr std::chrono::microseconds retry_period = std::chrono::milliseconds{10};
    // How many times a pass waits again for an awake chip when BUSY is high
    // once it holds `mu`. Another task's command can keep BUSY high there.
    constexpr int busy_retries = 3;
    // How many reads that find IRQs a pass makes. A chip that lost its power,
    // or a MISO line that is stuck high, reports IRQs on every read. The worker
    // then waits before it reads again, so that other tasks can run.
    constexpr int max_reads = 8;
    std::chrono::microseconds next_wait = poll_period;
    // Whether IRQs that the worker handled are still set, because their clear
    // did not happen. The worker then reads again soon, to clear them.
    bool clear_pending = false;
    while (!self.stop_requested()) {
        // Wait for an ISR notification, with a poll fallback. DIO1 is
        // edge-triggered, so a missed edge (e.g. a transient SPI failure
        // aborting the drain loop below while the line is still high, or an
        // edge lost during a flash-cache-disabled window) would otherwise
        // leave the chip's IRQ latched and the line high forever. With the
        // periodic status poll, a missed edge causes only a bounded delay.
        const bool notified = self.wait_for(next_wait);
        next_wait = poll_period;
        if (self.stop_requested()) {
            break;
        }
        if (!notified) {
            // Poll tick: skip while the chip sleeps. SPI activity (NSS
            // low) would wake it, and BUSY stays high anyway.
            if (s.mode.load(std::memory_order_relaxed) == chip_mode::sleep) {
                continue;
            }
            // In a sleep window of a duty-cycled receive (mode is `rx`
            // there), BUSY idles high. With DIO1 low, no IRQ is pending, and
            // with no reception tracked, nothing needs the chip's state.
            // Skip the tick without a wait.
            if (!clear_pending && s.cfg.busy->is_connected() &&
                s.cfg.busy->get_level() == gpio::level::high &&
                s.cfg.dio1->get_level() == gpio::level::low) {
                std::lock_guard g(s.mu);
                if (s.rx_progress.stage == reception::none) {
                    continue;
                }
            }
        }

        // Drain pending IRQs in a loop in case multiple events stacked up.
        int busy_left = busy_retries;
        int reads_left = max_reads;
        while (!self.stop_requested()) {
            if (reads_left-- == 0) {
                next_wait = retry_period;
                break;
            }
            // BUSY that stays high longer than an awake chip holds it means
            // that the chip is in a sleep window of a duty-cycled receive. An
            // SPI frame would get no valid reply. Wait without `mu`, so that
            // the wait does not block other callers.
            if (!s.wait_awake(limit)) {
                {
                    // The chip goes to sleep only when its listen timer ends
                    // without a packet, so any reception that it tracked is
                    // over.
                    std::lock_guard g(s.mu);
                    s.rx_progress = {};
                }
                // IRQs that the chip recorded before it went to sleep hold
                // DIO1 high and raise no new edge. Read them again after the
                // sleep window, in the next receive window. A receive window
                // that is shorter than a tick can pass between two reads, so
                // the worker repeats the read until it finds the chip awake.
                const auto sleep_us = s.duty_sleep_us.load(std::memory_order_relaxed);
                if (sleep_us != 0 &&
                    (clear_pending || s.cfg.dio1->get_level() == gpio::level::high)) {
                    next_wait = std::min(poll_period, std::chrono::microseconds(sleep_us));
                }
                break;
            }

            // Read, clear and update the reception state under `mu`, as
            // reception_state() does. Otherwise its read could record a
            // preamble after this pass has handled the end of that packet.
            // The handling below takes `mu` itself.
            uint16_t mask = 0;
            // The time of the DIO1 edge that rx_done raised, or no_edge.
            int64_t rx_edge_us = internal::no_edge;
            {
                std::lock_guard g(s.mu);
                auto read = s.observe_irqs(0xFFFF, internal::observe_busy_limit);
                if (!read) {
                    ESP_LOGW(TAG, "IRQ drain failed: %s", read.error().message().c_str());
                    next_wait = retry_period;
                    break;
                }
                if (!*read) {
                    // BUSY went high after the wait above.
                    if (busy_left-- > 0) {
                        continue;
                    }
                    next_wait = retry_period;
                    break;
                }
                mask = (*read)->fresh;
                clear_pending = (*read)->clear_pending;
                if (internal::edge_ends_packet((*read)->edge_us, (*read)->bits, s.dio1_mask())) {
                    rx_edge_us = (*read)->edge_us;
                }
            }
            if (mask == 0) {
                if (clear_pending) {
                    next_wait = retry_period;
                }
                break;
            }

            const flags<sx126x::irq_flag> irqs{static_cast<sx126x::irq_flag>(mask)};

            // TX done: complete the operation latch (waking any futures), post
            // the event.
            if (irqs.contains(sx126x::irq_flag::tx_done)) {
                park_and_complete(
                    s, internal::driver_activity::tx_in_flight, [](internal::op_latch&) {}
                );
                post_event(loop, tx_done);
            }

            // RX done: drain the payload, then post the event. Draining also
            // completes a pending single-shot receive.
            if (irqs.contains(sx126x::irq_flag::rx_done)) {
                bool crc_failed = irqs.contains(sx126x::irq_flag::crc_err);
                auto drained = sx126x_drain_received(s, crc_failed, rx_edge_us);
                if (crc_failed) {
                    post_event(loop, crc_error);
                } else if (drained) {
                    post_event(loop, rx_done, *drained);
                }
                if (!drained) {
                    ESP_LOGW(
                        TAG, "a received packet was lost: %s", drained.error().message().c_str()
                    );
                }
            } else if ((mask & s.dio1_mask() &
                        (internal::irq_bit_crc_err | internal::irq_bit_header_err)) != 0) {
                // CRC or header error without rx_done: post it as an event. A
                // header error also fires when an explicit-header packet's
                // received length exceeds the programmed payload_length. As
                // for preamble_detected below, the event is posted only for an
                // IRQ on DIO1.
                post_event(loop, crc_error);
            }

            // CAD done: complete the scan's latch with the detected flag, post
            // event.
            if (irqs.contains(sx126x::irq_flag::cad_done)) {
                cad_info ci{.detected = irqs.contains(sx126x::irq_flag::cad_detected)};
                park_and_complete(
                    s, internal::driver_activity::cad_scan, [&](internal::op_latch& l) {
                        l.cad_detected = ci.detected;
                    }
                );
                post_event(loop, cad_done, ci);
            }

            // Preamble detected (continuous RX only). The chip records the IRQ
            // even when it is not routed to DIO1. Post the event only when it
            // is, because otherwise the poll finds it up to a second late.
            if (irqs.contains(sx126x::irq_flag::preamble_detected) &&
                (s.dio1_mask() & std::to_underlying(sx126x::irq_flag::preamble_detected)) != 0) {
                post_event(loop, preamble_detected);
            }
        }
    }
}

} // namespace idfxx::radio

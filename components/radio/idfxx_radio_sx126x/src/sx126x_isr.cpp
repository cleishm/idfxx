// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "sx126x_internal.hpp"

#include <idfxx/radio/sx126x>
#include <idfxx/sched>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <esp_log.h>
#include <esp_timer.h>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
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
// `mode_held` tells whether the caller has held `mode_mu` since before it read
// rx_done.
result<rx_info>
sx126x_drain_received(sx126x::state& s, bool crc_failed, int64_t edge_us, bool mode_held) {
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
        // listen has started since the packet ended. A caller that holds
        // mode_mu since its read of rx_done excludes that. Otherwise a start
        // that is in progress holds mode_mu, and a chip that has started a new
        // listen is receiving or in a sleep window.
        std::unique_lock arm(s.mode_mu, std::defer_lock);
        if (mode_held || (arm.try_lock() && !s.chip_listening())) {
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
    // tail slot. The slot is committed only after a successful read.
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

namespace {

// Completes the operations that the IRQs in `mask` end, and reads a received
// packet out of the chip. Posts no event: post_irq_events() does. `rx_edge_us`
// is the time of the DIO1 edge that rx_done raised, or no_edge. `mode_held`
// tells whether the caller holds `mode_mu`.
internal::handled_irqs
handle_irqs(sx126x::state& s, uint16_t mask, int64_t rx_edge_us, bool mode_held) {
    const flags<sx126x::irq_flag> irqs{static_cast<sx126x::irq_flag>(mask)};
    internal::handled_irqs handled{.mask = mask, .on_dio1 = s.routed_dio1_mask()};

    // TX done: complete the operation latch, which wakes any futures.
    if (irqs.contains(sx126x::irq_flag::tx_done)) {
        park_and_complete(s, internal::driver_activity::tx_in_flight, [](internal::op_latch&) {});
    }

    // RX done: drain the payload. Draining also completes a pending
    // single-shot receive.
    if (irqs.contains(sx126x::irq_flag::rx_done)) {
        const bool crc_failed = irqs.contains(sx126x::irq_flag::crc_err);
        auto drained = sx126x_drain_received(s, crc_failed, rx_edge_us, mode_held);
        if (!drained) {
            ESP_LOGW(TAG, "a received packet was lost: %s", drained.error().message().c_str());
            handled.drain_error = drained.error();
        } else if (!crc_failed) {
            handled.received = *drained;
        }
    }

    // CAD done: complete the scan's latch with the detected flag.
    if (irqs.contains(sx126x::irq_flag::cad_done)) {
        const bool detected = irqs.contains(sx126x::irq_flag::cad_detected);
        park_and_complete(s, internal::driver_activity::cad_scan, [&](internal::op_latch& l) {
            l.cad_detected = detected;
        });
    }
    return handled;
}

// Posts the events for IRQs that have been handled. Only the worker calls it,
// without any of the driver's mutexes held: a post waits while the event queue
// is full, and an event handler can wait for the mutex.
void post_irq_events(sx126x::state& s, const internal::handled_irqs& handled) {
    event_loop* const loop = s.cfg.loop; // may be null — posting is then skipped
    const flags<sx126x::irq_flag> irqs{static_cast<sx126x::irq_flag>(handled.mask)};

    if (irqs.contains(sx126x::irq_flag::tx_done)) {
        post_event(loop, tx_done);
    }

    if (irqs.contains(sx126x::irq_flag::rx_done)) {
        if (irqs.contains(sx126x::irq_flag::crc_err)) {
            post_event(loop, crc_error);
        } else if (handled.received) {
            post_event(loop, rx_done, *handled.received);
        }
    } else if ((handled.mask & handled.on_dio1 &
                (internal::irq_bit_crc_err | internal::irq_bit_header_err)) != 0) {
        // CRC or header error without rx_done: post it as an event. A header
        // error also fires when an explicit-header packet's received length
        // exceeds the programmed payload_length. As for preamble_detected
        // below, the event is posted only for an IRQ on DIO1.
        post_event(loop, crc_error);
    }

    if (irqs.contains(sx126x::irq_flag::cad_done)) {
        post_event(
            loop, cad_done, cad_info{.detected = irqs.contains(sx126x::irq_flag::cad_detected)}
        );
    }

    // Preamble detected (continuous RX only). The chip records the IRQ even
    // when it is not routed to DIO1. Post the event only when it is, because
    // otherwise the poll finds it up to a second late.
    if (irqs.contains(sx126x::irq_flag::preamble_detected) &&
        (handled.on_dio1 & std::to_underlying(sx126x::irq_flag::preamble_detected)) != 0) {
        post_event(loop, preamble_detected);
    }
}

// Posts the events that defer_irq_events() left to the worker.
void post_deferred_events(sx126x::state& s) {
    std::vector<internal::handled_irqs> deferred;
    {
        std::lock_guard g(s.mu);
        deferred.swap(s.deferred);
    }
    for (const auto& handled : deferred) {
        post_irq_events(s, handled);
    }
}

// Lets the worker post the events for IRQs that the caller's task has handled.
// A post waits while the event queue is full, and the caller can be the task
// that empties the queue. Requires `mu` not held.
void defer_irq_events(sx126x::state& s, const internal::handled_irqs& handled) {
    if (handled.mask == 0 || !s.cfg.loop) {
        return;
    }
    {
        std::lock_guard g(s.mu);
        // The worker can wait for space in the event queue for a long time.
        // Drop the oldest entry then, as the receive FIFO does.
        if (s.deferred.size() == sx126x::state::max_deferred) {
            ESP_LOGW(TAG, "event queue full: radio events dropped");
            s.deferred.erase(s.deferred.begin());
        }
        s.deferred.push_back(handled);
    }
    s.worker->try_notify();
}

} // namespace

result<void> sx126x_stop_servicing(sx126x::state& s) {
    {
        // Wait until the worker has handled the IRQs that it has read.
        std::lock_guard service(s.service_mu);
        s.leave_pending = true;
    }
    // A pending packet holds DIO1 high, so the interrupt would run at once.
    s.cfg.dio1->intr_disable();
    // The worker now leaves the chip alone. Handle the IRQs that it did not
    // read, so that a packet from an earlier listen is not lost.
    sx126x::state::irq_observation seen;
    {
        std::lock_guard g(s.mu);
        auto read = s.observe_irqs(0xFFFF, s.awake_busy_limit());
        if (!read) {
            return error(read.error());
        }
        if (!*read) {
            return error(errc::timeout);
        }
        seen = **read;
    }
    if (seen.fresh != 0) {
        const auto handled = handle_irqs(s, seen.fresh, seen.rx_edge_us, /*mode_held=*/true);
        defer_irq_events(s, handled);
        if (handled.drain_error) {
            return error(handled.drain_error);
        }
    }
    return {};
}

void sx126x_dio1_isr_thunk(void* arg) {
    auto& s = *static_cast<sx126x::state*>(arg);
    // An ISR that runs after the worker has cleared the IRQ that raised the
    // edge finds DIO1 low. Its time is not the time of that IRQ.
    if (s.cfg.dio1->get_level() == gpio::level::high) {
        s.dio1_edge_us.store(esp_timer_get_time());
    }
    // DIO1 stays high until the worker has cleared the IRQs. The worker then
    // enables the interrupt again.
    s.cfg.dio1->intr_disable();
    idfxx::yield_from_isr(s.worker->notify_from_isr());
}

void sx126x_worker_fn(task::self& self, sx126x::state& s) {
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
    // Whether the last pass found the chip in a sleep window. It has then set
    // the time of the next read.
    bool in_sleep_window = false;
    while (!self.stop_requested()) {
        // Enable the DIO1 interrupt again if the ISR has disabled it and the
        // last pass did not. DIO1 is still high if that pass could not clear
        // the IRQs. Read them again soon then, or after the sleep window.
        {
            std::lock_guard service(s.service_mu);
            if (!s.enable_dio1_interrupt() && !in_sleep_window) {
                next_wait = std::min(next_wait, retry_period);
            }
        }
        in_sleep_window = false;
        // Wait for an ISR notification, with a poll fallback. The poll finds
        // IRQs that are not routed to DIO1. It also limits the delay when DIO1
        // does not reach the GPIO, for example after an ext1 wake.
        const bool notified = self.wait_for(next_wait);
        next_wait = poll_period;
        if (self.stop_requested()) {
            break;
        }
        post_deferred_events(s);
        // The host has asked to leave a received packet pending in the chip.
        // Send no command and clear no IRQ until servicing resumes. Only watch
        // BUSY: a chip that sleeps receives nothing, so any reception that the
        // driver tracked is over.
        if (s.leave_pending) {
            clear_pending = false;
            bool tracking = false;
            {
                std::lock_guard g(s.mu);
                tracking = s.rx_progress.stage != reception::none || s.rx_progress.preamble_seen;
            }
            if (tracking && !s.wait_awake(limit)) {
                std::lock_guard g(s.mu);
                s.rx_progress = {};
            }
            continue;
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
            if (!clear_pending && s.cfg.busy->get_level() == gpio::level::high &&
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
                    in_sleep_window = true;
                }
                break;
            }

            // Hold `service_mu` until the IRQs that this pass reads are
            // handled, so that sx126x_stop_servicing() waits for them.
            std::unique_lock service(s.service_mu);
            if (s.leave_pending) {
                clear_pending = false;
                break;
            }

            // Read, clear and update the reception state under `mu`, as
            // reception_state() does. Otherwise its read could record a
            // preamble after this pass has handled the end of that packet.
            // The handling below takes `mu` itself.
            sx126x::state::irq_observation seen;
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
                seen = **read;
                clear_pending = seen.clear_pending;
            }
            // The IRQs are cleared. Enable the interrupt before the packet is
            // read, so that the ISR takes the time of the next IRQ.
            std::ignore = s.enable_dio1_interrupt();
            if (seen.fresh == 0) {
                if (clear_pending) {
                    next_wait = retry_period;
                }
                break;
            }

            const auto handled = handle_irqs(s, seen.fresh, seen.rx_edge_us, /*mode_held=*/false);
            service.unlock();
            post_irq_events(s, handled);
        }
    }
}

} // namespace idfxx::radio

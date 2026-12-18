// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

// Helpers that the TX and RX channels share.

#include <idfxx/rmt.hpp>

#include <atomic>
#include <cstdint>
#include <driver/rmt_common.h>
#include <driver/rmt_types.h>
#include <esp_err.h>
#include <memory>
#include <optional>
#include <system_error>
#include <type_traits>

namespace idfxx::rmt::internal {

inline constexpr const char* TAG = "idfxx::rmt";

// Converts a clock source to the driver's value.
rmt_clock_source_t to_idf(enum clk_source src);

// Converts an interrupt priority to the driver's value: 0 lets the driver choose.
result<int> to_idf_intr_priority(const std::optional<idfxx::intr_level>& priority);

// Checks a resolution and converts it to the driver's value.
result<uint32_t> to_idf_resolution(quanta::frequency::hertz resolution);

// The settings of a TX or RX carrier.
struct carrier_fields {
    quanta::frequency::hertz frequency;
    float duty_cycle;
    level modulated_level;
};

// Checks a carrier, and applies it to a channel. std::nullopt removes the carrier.
result<void> apply_carrier(
    rmt_channel_handle_t channel,
    const std::optional<carrier_fields>& carrier,
    bool always_on
);

// How a transmission or a reception ended.
enum class status : uint8_t {
    pending,  // it has not ended
    done,     // the driver reported it complete
    canceled, // idfxx stopped or canceled it
};

// The result of a transmission or reception that has ended with a status.
inline result<void> status_result(status s) {
    if (s == status::canceled) {
        return error(std::make_error_code(std::errc::operation_canceled));
    }
    return {};
}

// Waits until no interrupt handler runs on any other core: it runs a call that does nothing on
// each other core, through the IPC task of that core, and waits for each. A core runs its IPC task
// only when no interrupt handler runs on it. As a result, after the call, an RMT interrupt handler
// that was running when the call started has returned. The calling task runs on its own core, so
// no handler runs there. With one core, the call does nothing.
void isr_barrier();

// Disables a channel that idfxx has enabled, and waits with isr_barrier() until no interrupt
// handler of the channel runs. rmt_disable() fails with ESP_ERR_INVALID_STATE while the interrupt
// handler on another core holds the channel in a transient state. In that case, this waits with
// isr_barrier() and tries again, a bounded number of times.
esp_err_t disable_channel(rmt_channel_handle_t channel);

// A base class that places an object, or an array of objects, in internal RAM. The RMT interrupt
// handlers and encoders use these objects, and they can run while the flash cache is disabled
// (CONFIG_RMT_TX_ISR_CACHE_SAFE, CONFIG_RMT_RX_ISR_CACHE_SAFE), when PSRAM can't be read.
struct internal_ram {
    static void* operator new(size_t size);
    static void* operator new[](size_t size);
    static void operator delete(void* p) noexcept;
    static void operator delete[](void* p) noexcept;
};

// Whether CONFIG_RMT_TX_ISR_CACHE_SAFE or CONFIG_RMT_RX_ISR_CACHE_SAFE is set. The interrupt
// handlers can then run while the flash cache is disabled, when PSRAM can't be read.
#if CONFIG_RMT_TX_ISR_CACHE_SAFE
inline constexpr bool tx_cache_safe = true;
#else
inline constexpr bool tx_cache_safe = false;
#endif
#if CONFIG_RMT_RX_ISR_CACHE_SAFE
inline constexpr bool rx_cache_safe = true;
#else
inline constexpr bool rx_cache_safe = false;
#endif

// Holds an object that an interrupt handler reads or writes during one call, for the length of
// the call. With InternalRam, the object is in internal RAM, so that the handler never uses the
// caller's stack, which can be in PSRAM. Otherwise the object is in this holder, on the caller's
// stack. T derives from internal_ram. An allocation failure throws std::bad_alloc, or aborts
// without exceptions.
template<typename T, bool InternalRam>
class isr_object {
public:
    isr_object() {
        if constexpr (InternalRam) {
            _object = std::make_unique<T>();
        }
    }

    [[nodiscard]] T& get() noexcept {
        if constexpr (InternalRam) {
            return *_object;
        } else {
            return _object;
        }
    }

private:
    std::conditional_t<InternalRam, std::unique_ptr<T>, T> _object;
};

// The driver's channel and whether it is enabled: the part of a channel's state that TX and RX
// share. A channel's methods run in one task at a time, but `enabled` is read from other tasks.
struct channel_core {
    rmt_channel_handle_t handle = nullptr;
    std::atomic<bool> enabled{false};

    result<void> enable() {
        if (enabled) {
            return {};
        }
        if (auto r = wrap(rmt_enable(handle)); !r) {
            return r;
        }
        enabled = true;
        return {};
    }

    // Disables the channel. Then no interrupt handler of it runs, and release() ends what the
    // driver stopped. Does nothing if the channel is disabled. If the driver refuses, nothing
    // changes.
    template<typename Release>
    result<void> disable(Release release) {
        if (!enabled) {
            return {};
        }
        if (auto r = wrap(disable_channel(handle)); !r) {
            return r;
        }
        enabled = false;
        release();
        return {};
    }

    // Stops what the channel does: disables it, lets release() end what the driver stopped, and
    // enables it again. The channel is disabled afterward only if enabling it fails.
    template<typename Release>
    result<void> restart(Release release) {
        if (auto r = wrap(disable_channel(handle)); !r) {
            return r;
        }
        release();
        if (auto r = wrap(rmt_enable(handle)); !r) {
            enabled = false;
            return r;
        }
        return {};
    }

    // Disables and deletes the driver's channel. Returns false if the driver refused, in which
    // case an interrupt handler can still use the channel's state.
    template<typename Release>
    [[nodiscard]] bool shutdown(Release release) noexcept {
        if (!handle) {
            return true;
        }
        if (!disable(release)) {
            return false;
        }
        if (rmt_del_channel(handle) != ESP_OK) {
            return false;
        }
        handle = nullptr;
        return true;
    }
};

} // namespace idfxx::rmt::internal

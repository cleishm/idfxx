// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "common.hpp"

#include <idfxx/memory>

#include <cstddef>
#include <esp_idf_version.h>
#include <esp_ipc.h>
#include <freertos/FreeRTOS.h>
#include <limits>
#include <soc/soc_caps.h>

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#include <hal/rmt_ll.h>
// The public header can't include hal/rmt_ll.h, so it derives these capabilities from the target.
// Check them against the HAL, so that a new target or a new ESP-IDF version that changes them
// fails to compile.
#if IDFXX_RMT_SUPPORTS_SYNC_GROUP != RMT_LL_SUPPORT(TX_SYNCHRO)
#error "IDFXX_RMT_SUPPORTS_SYNC_GROUP does not match RMT_LL_SUPPORT(TX_SYNCHRO)"
#endif
#if IDFXX_RMT_SUPPORTS_RX_CARRIER != RMT_LL_SUPPORT(RX_DEMODULATION)
#error "IDFXX_RMT_SUPPORTS_RX_CARRIER does not match RMT_LL_SUPPORT(RX_DEMODULATION)"
#endif
#else
#if IDFXX_RMT_SUPPORTS_SYNC_GROUP !=                                                               \
    (defined(SOC_RMT_SUPPORT_TX_SYNCHRO) && SOC_RMT_SUPPORT_TX_SYNCHRO)
#error "IDFXX_RMT_SUPPORTS_SYNC_GROUP does not match SOC_RMT_SUPPORT_TX_SYNCHRO"
#endif
#if IDFXX_RMT_SUPPORTS_RX_CARRIER !=                                                               \
    (defined(SOC_RMT_SUPPORT_RX_DEMODULATION) && SOC_RMT_SUPPORT_RX_DEMODULATION)
#error "IDFXX_RMT_SUPPORTS_RX_CARRIER does not match SOC_RMT_SUPPORT_RX_DEMODULATION"
#endif
#endif

namespace idfxx::rmt {

static_assert(std::to_underlying(level::low) == 0);
static_assert(std::to_underlying(level::high) == 1);
static_assert(ticks::max_count == (1u << 15) - 1);

namespace internal {

rmt_clock_source_t to_idf(enum clk_source src) {
    switch (src) {
#if CONFIG_IDF_TARGET_ESP32 || CONFIG_IDF_TARGET_ESP32S2 || CONFIG_IDF_TARGET_ESP32S3 ||           \
    CONFIG_IDF_TARGET_ESP32C3
    case clk_source::apb:
        return RMT_CLK_SRC_APB;
#endif
#if CONFIG_IDF_TARGET_ESP32 || CONFIG_IDF_TARGET_ESP32S2
    case clk_source::ref_tick:
        return RMT_CLK_SRC_REF_TICK;
#endif
#if !(CONFIG_IDF_TARGET_ESP32 || CONFIG_IDF_TARGET_ESP32S2)
    case clk_source::xtal:
        return RMT_CLK_SRC_XTAL;
    case clk_source::rc_fast:
        return RMT_CLK_SRC_RC_FAST;
#endif
#if CONFIG_IDF_TARGET_ESP32C5 || CONFIG_IDF_TARGET_ESP32C6 || CONFIG_IDF_TARGET_ESP32P4
    case clk_source::pll_f80m:
        return RMT_CLK_SRC_PLL_F80M;
#endif
    case clk_source::default_source:
        break;
    }
    return RMT_CLK_SRC_DEFAULT;
}

result<int> to_idf_intr_priority(const std::optional<idfxx::intr_level>& priority) {
    if (!priority) {
        return 0;
    }
    // The driver accepts the low and medium levels, which C and C++ handlers can serve.
    switch (*priority) {
    case idfxx::intr_level::level_1:
        return 1;
    case idfxx::intr_level::level_2:
        return 2;
    case idfxx::intr_level::level_3:
        return 3;
    default:
        return error(errc::invalid_arg);
    }
}

result<void> apply_carrier(
    rmt_channel_handle_t channel,
    const std::optional<carrier_fields>& carrier,
    bool always_on
) {
    if (!carrier) {
        return wrap(rmt_apply_carrier(channel, nullptr));
    }
    const auto hz = carrier->frequency.count();
    if (hz <= 0 || hz > std::numeric_limits<uint32_t>::max() || !(carrier->duty_cycle > 0.0f) ||
        !(carrier->duty_cycle < 1.0f)) {
        return error(errc::invalid_arg);
    }
    rmt_carrier_config_t cc{};
    cc.frequency_hz = static_cast<uint32_t>(hz);
    cc.duty_cycle = carrier->duty_cycle;
    cc.flags.polarity_active_low = carrier->modulated_level == level::low;
    cc.flags.always_on = always_on;
    return wrap(rmt_apply_carrier(channel, &cc));
}

#if !CONFIG_FREERTOS_UNICORE
namespace {

void ipc_barrier_call(void*) {}

} // namespace
#endif

void isr_barrier() {
#if !CONFIG_FREERTOS_UNICORE
    // While this task runs on a core, no interrupt handler runs there, so that core is skipped.
    // The core is read once. If the task then moves to another core, the skipped core still had
    // no handler running when the barrier started, and a call to the core that the task moved to
    // waits as for any other core.
    const auto self = static_cast<uint32_t>(xPortGetCoreID());
    for (uint32_t core = 0; core < CONFIG_FREERTOS_NUMBER_OF_CORES; ++core) {
        if (core != self) {
            (void)esp_ipc_call_blocking(core, &ipc_barrier_call, nullptr);
        }
    }
#endif
}

esp_err_t disable_channel(rmt_channel_handle_t channel) {
    constexpr int retries = 8;
    esp_err_t err = rmt_disable(channel);
    for (int i = 0; err == ESP_ERR_INVALID_STATE && i < retries; ++i) {
        isr_barrier();
        err = rmt_disable(channel);
    }
    if (err == ESP_OK) {
        // A handler that was running can still use the channel's state.
        isr_barrier();
    }
    return err;
}

void* internal_ram::operator new(size_t size) {
    return idfxx::dram_allocator<std::byte>{}.allocate(size);
}

void* internal_ram::operator new[](size_t size) {
    return idfxx::dram_allocator<std::byte>{}.allocate(size);
}

void internal_ram::operator delete(void* p) noexcept {
    idfxx::dram_allocator<std::byte>{}.deallocate(static_cast<std::byte*>(p), 0);
}

void internal_ram::operator delete[](void* p) noexcept {
    idfxx::dram_allocator<std::byte>{}.deallocate(static_cast<std::byte*>(p), 0);
}

result<uint32_t> to_idf_resolution(quanta::frequency::hertz resolution) {
    if (resolution.count() <= 0 || resolution.count() > std::numeric_limits<uint32_t>::max()) {
        return error(errc::invalid_arg);
    }
    return static_cast<uint32_t>(resolution.count());
}

} // namespace internal
} // namespace idfxx::rmt

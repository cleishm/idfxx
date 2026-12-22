// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Shared test fixture for idfxx_epaper tests.

#pragma once

#include "idfxx/epaper/panel"

#include <algorithm>
#include <chrono>
#include <optional>
#include <vector>

namespace idfxx_epaper_test {

// Stub panel that records driver-hook invocations, for verifying the base
// class's validation and state machine without hardware.
class recording_epaper_panel : public idfxx::epaper::panel {
public:
    recording_epaper_panel(size_t width, size_t height)
        : idfxx::epaper::panel(width, height) {}

    // A panel with a BUSY line that the controller drives to busy_level while busy.
    recording_epaper_panel(
        size_t width,
        size_t height,
        idfxx::gpio busy_gpio,
        std::chrono::milliseconds busy_timeout,
        enum idfxx::gpio::level busy_level = idfxx::gpio::level::high,
        idfxx::gpio reset_gpio = idfxx::gpio::nc()
    )
        : idfxx::epaper::panel(width, height, busy_gpio, busy_level, busy_timeout, reset_gpio) {}

    // Exposes the protected hardware_reset, shut_down and wait_busy helpers.
    using idfxx::epaper::panel::hardware_reset;
    using idfxx::epaper::panel::shut_down;
    using idfxx::epaper::panel::wait_busy;

#ifdef CONFIG_ESP_EVENT_POST_FROM_ISR
    // Exposes the protected enable_refresh_events helper.
    using idfxx::epaper::panel::enable_refresh_events;
#endif

    struct write {
        size_t x;
        size_t y;
        size_t row_start;
        size_t row_end;
    };

    std::vector<write> mono_writes;
    std::vector<write> gray_writes;
    std::vector<write> color6_writes;
    std::vector<idfxx::epaper::refresh_mode> refreshes;
    size_t clears = 0;
    size_t restores = 0;
    size_t sleeps = 0;
    size_t wakes = 0;
    size_t color_mode_changes = 0;
    size_t finishes = 0;
    // When set, do_refresh records that an update is outstanding, as a driver
    // does whose do_finish_refresh must run even if do_refresh fails later.
    bool update_starts_early = false;
    // Pixel formats reported by do_supports (mono is always supported).
    bool supports_gray4 = true;
    bool supports_color6 = true;
    // Refresh modes reported by do_supports (full is always supported).
    bool supports_fast = true;
    bool supports_partial = true;
    // Border drives reported by do_supports (none by default, like a driver
    // whose border is not selectable).
    std::vector<idfxx::epaper::border> supported_borders;
    // do_restore_baseline behavior: defer to the base default (a driver
    // without support), or fail with the given error.
    bool restore_unsupported = false;
    std::optional<idfxx::errc> restore_error;
    // The errors that the other hooks fail with, after they record the call.
    std::optional<idfxx::errc> clear_error;
    std::optional<idfxx::errc> refresh_error;
    std::optional<idfxx::errc> finish_error;
    std::optional<idfxx::errc> color_mode_error;
    std::optional<idfxx::errc> wake_error;
    // do_wait invocations (the base settles before every controller hook
    // and at the end of a blocking refresh), plus the hook count at the
    // time of the last one, for ordering assertions.
    size_t waits = 0;
    size_t hooks_before_last_wait = 0;
    // Reported by do_has_shadow_frame. When set, the base calls do_write and
    // do_clear without waiting first.
    bool has_shadow_frame = false;
    // When connected, do_refresh drives this pin high, as a controller
    // asserts BUSY when it starts an update.
    idfxx::gpio busy_driver = idfxx::gpio::nc();
    // When set, do_wait returns at once instead of waiting for the BUSY line,
    // so that a refresh can start while the line reads busy.
    bool skip_busy_wait = false;

    [[nodiscard]] size_t hooks() const noexcept {
        return mono_writes.size() + gray_writes.size() + color6_writes.size() + refreshes.size() + clears + restores +
            sleeps + wakes;
    }

    // Exposes the protected is_busy helper.
    [[nodiscard]] bool busy() const noexcept { return is_busy(); }

private:
    [[nodiscard]] static idfxx::result<void> _outcome(const std::optional<idfxx::errc>& failure) {
        if (failure) {
            return idfxx::error(*failure);
        }
        return {};
    }

    [[nodiscard]] idfxx::result<void>
    do_write(const idfxx::epaper::mono_framebuffer&, size_t row_start, size_t row_end, size_t x, size_t y) override {
        mono_writes.push_back({x, y, row_start, row_end});
        return {};
    }

    [[nodiscard]] idfxx::result<void>
    do_write(const idfxx::epaper::gray4_framebuffer&, size_t row_start, size_t row_end, size_t x, size_t y) override {
        gray_writes.push_back({x, y, row_start, row_end});
        return {};
    }

    [[nodiscard]] idfxx::result<void>
    do_write(const idfxx::epaper::color6_framebuffer&, size_t row_start, size_t row_end, size_t x, size_t y) override {
        color6_writes.push_back({x, y, row_start, row_end});
        return {};
    }

    [[nodiscard]] idfxx::result<void> do_clear() override {
        ++clears;
        return _outcome(clear_error);
    }

    [[nodiscard]] idfxx::result<void> do_restore_baseline(const idfxx::epaper::mono_framebuffer& fb) override {
        ++restores;
        if (restore_unsupported) {
            return idfxx::epaper::panel::do_restore_baseline(fb);
        }
        return _outcome(restore_error);
    }

    [[nodiscard]] idfxx::result<void> do_refresh(idfxx::epaper::refresh_mode mode) override {
        refreshes.push_back(mode);
        if (update_starts_early) {
            update_started();
        }
        if (busy_driver.is_connected()) {
            busy_driver.set_level(idfxx::gpio::level::high);
        }
        return _outcome(refresh_error);
    }

    [[nodiscard]] idfxx::result<void> do_finish_refresh() override {
        ++finishes;
        return _outcome(finish_error);
    }

    [[nodiscard]] bool do_supports(enum idfxx::epaper::color_mode mode) const noexcept override {
        switch (mode) {
        case idfxx::epaper::color_mode::gray4:
            return supports_gray4;
        case idfxx::epaper::color_mode::color6:
            return supports_color6;
        default:
            return false;
        }
    }

    [[nodiscard]] bool do_supports(idfxx::epaper::refresh_mode mode) const noexcept override {
        switch (mode) {
        case idfxx::epaper::refresh_mode::fast:
            return supports_fast;
        case idfxx::epaper::refresh_mode::partial:
            return supports_partial;
        default:
            return true;
        }
    }

    [[nodiscard]] bool do_supports(enum idfxx::epaper::border b) const noexcept override {
        return std::ranges::find(supported_borders, b) != supported_borders.end();
    }

    [[nodiscard]] idfxx::result<void> do_set_color_mode(enum idfxx::epaper::color_mode) override {
        ++color_mode_changes;
        return _outcome(color_mode_error);
    }

    [[nodiscard]] idfxx::result<void> do_sleep() override {
        ++sleeps;
        return {};
    }

    [[nodiscard]] idfxx::result<void> do_wake() override {
        ++wakes;
        return _outcome(wake_error);
    }

    // With no BUSY line configured, the base default returns success
    // immediately. Record the call and defer to it.
    [[nodiscard]] idfxx::result<void> do_wait(std::optional<std::chrono::milliseconds> timeout) override {
        ++waits;
        hooks_before_last_wait = hooks();
        if (skip_busy_wait) {
            return {};
        }
        return idfxx::epaper::panel::do_wait(timeout);
    }

    [[nodiscard]] bool do_has_shadow_frame() const noexcept override { return has_shadow_frame; }
};

} // namespace idfxx_epaper_test

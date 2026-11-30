// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Shared test fixture for idfxx_epaper tests.

#pragma once

#include "idfxx/epaper/panel"

#include <algorithm>
#include <optional>
#include <vector>

namespace idfxx_epaper_test {

// Stub panel that records driver-hook invocations, for verifying the base
// class's validation and state machine without hardware.
class recording_epaper_panel : public idfxx::epaper::panel {
public:
    recording_epaper_panel(size_t width, size_t height)
        : idfxx::epaper::panel(width, height) {}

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
    // do_wait invocations (the base settles before every controller hook
    // and at the end of a blocking refresh), plus the hook count at the
    // time of the last one, for ordering assertions.
    size_t waits = 0;
    size_t hooks_before_last_wait = 0;
    // Reported by do_has_shadow_frame. When set, the base calls do_write and
    // do_clear without waiting first.
    bool has_shadow_frame = false;

    [[nodiscard]] size_t hooks() const noexcept {
        return mono_writes.size() + gray_writes.size() + color6_writes.size() + refreshes.size() + clears + restores +
            sleeps + wakes;
    }

    // Exposes the protected is_busy helper.
    [[nodiscard]] bool busy() const noexcept { return is_busy(); }

private:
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
        return {};
    }

    [[nodiscard]] idfxx::result<void> do_restore_baseline(const idfxx::epaper::mono_framebuffer& fb) override {
        ++restores;
        if (restore_unsupported) {
            return idfxx::epaper::panel::do_restore_baseline(fb);
        }
        if (restore_error) {
            return idfxx::error(*restore_error);
        }
        return {};
    }

    [[nodiscard]] idfxx::result<void> do_refresh(idfxx::epaper::refresh_mode mode) override {
        refreshes.push_back(mode);
        return {};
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
        return {};
    }

    [[nodiscard]] idfxx::result<void> do_sleep() override {
        ++sleeps;
        return {};
    }

    [[nodiscard]] idfxx::result<void> do_wake() override {
        ++wakes;
        return {};
    }

    // With no BUSY line configured, the base default returns success
    // immediately. Record the call and defer to it.
    [[nodiscard]] idfxx::result<void> do_wait(std::optional<std::chrono::milliseconds> timeout) override {
        ++waits;
        hooks_before_last_wait = hooks();
        return idfxx::epaper::panel::do_wait(timeout);
    }

    [[nodiscard]] bool do_has_shadow_frame() const noexcept override { return has_shadow_frame; }
};

} // namespace idfxx_epaper_test

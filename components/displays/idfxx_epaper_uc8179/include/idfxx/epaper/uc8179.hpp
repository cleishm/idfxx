// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/epaper/uc8179>
 * @file uc8179.hpp
 * @brief UC8179 ePaper panel driver.
 * @ingroup idfxx_epaper
 */

#include "sdkconfig.h"

#include <idfxx/epaper/panel>
#include <idfxx/error>
#include <idfxx/gpio>
#include <idfxx/panel_io>
#include <idfxx/required>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <quanta/electro>
#include <quanta/frequency>
#include <span>

/**
 * @headerfile <idfxx/epaper/uc8179>
 * @brief ePaper display driver classes.
 */
namespace idfxx::epaper {

/**
 * @headerfile <idfxx/epaper/uc8179>
 * @brief UC8179 ePaper display controller driver.
 *
 * Driver for UC8179-based SPI ePaper panels (up to 800x600), such as the
 * 7.5" 800x480 panel (GooDisplay GDEY075T7 glass) on the Seeed Studio XIAO
 * ePaper Display Board EE05. Implements the full @ref idfxx::epaper::panel
 * interface: full, fast, and partial refreshes, 4-level grayscale, deep
 * sleep, wake, and partial-refresh baseline restore.
 *
 * The driver owns the panel's BUSY input (active low on this controller)
 * and the optional reset output line. It communicates through an
 * `idfxx::panel_io` configured with @ref spi_io_config. Some controllers
 * need the host to send the previous frame again. The UC8179 instead
 * copies the new-image plane to the old-image plane when a refresh
 * completes, so the driver keeps no shadow frame. Full-frame writes stream
 * the framebuffer's 48 KB (at 800x480) directly to the controller.
 *
 * The border (see @ref idfxx::epaper::border) is selectable. It can be
 * driven white or black with each full or fast refresh, or held. In
 * @ref color_mode::gray4, the border cannot be driven white, because the
 * grayscale waveform bank has no white border drive. In that mode, a
 * white setting holds the border, but black is still driven. Partial
 * refreshes and deep sleep always float the border, whatever the setting.
 *
 * This type is non-copyable and move-only. A moved-from object must not be
 * used: any operation other than destruction or assignment is undefined
 * behavior. The destructor powers off an awake controller and puts it into
 * deep sleep.
 *
 * @code
 * idfxx::spi::master_bus bus(
 *     idfxx::spi::host_device::spi2, idfxx::spi::dma_chan::ch_auto, bus_cfg
 * );
 * idfxx::panel_io io(bus, idfxx::epaper::uc8179::spi_io_config(PIN_CS, PIN_DC));
 * idfxx::epaper::uc8179 display(io, {.reset_gpio = PIN_RST, .busy_gpio = PIN_BUSY});
 *
 * idfxx::epaper::mono_framebuffer fb(display.width(), display.height());
 * fb.set_pixel(10, 20, true);
 * display.write(fb);
 * display.refresh();
 * display.sleep();
 * @endcode
 */
class uc8179 final : public panel {
public:
    /**
     * @headerfile <idfxx/epaper/uc8179>
     * @brief Configuration structure for UC8179 panels.
     */
    struct config {
        /// Panel width in pixels (sources). Must be a multiple of 8. The
        /// controller drives up to 800. Defaults match the 7.5" 800x480
        /// GDEY075T7 glass.
        size_t width = 800;
        /// Panel height in pixels (gates). The controller drives up to 600.
        size_t height = 480;
        /// GPIO wired to the panel's reset line, or `gpio::nc()` if not
        /// wired. Required for @ref wake, and strongly recommended in
        /// general. The driver hardware-resets the controller when it
        /// switches between refresh waveforms, so that each mode starts from
        /// a known register state.
        gpio reset_gpio = gpio::nc();
        /// GPIO wired to the panel's BUSY output. The UC8179 drives BUSY
        /// low while an operation is in progress.
        required<gpio> busy_gpio;
        /// Maximum time to wait for the BUSY line to release. Full refreshes
        /// of large panels take several seconds on some glasses and
        /// temperatures. Set it longer than the
        /// slowest refresh, because wake() resets the controller after this
        /// time even if an update is still running.
        std::chrono::milliseconds busy_timeout{30'000};
#ifdef CONFIG_ESP_EVENT_POST_FROM_ISR
        /// Event loop to post @ref idfxx::epaper::refresh_done and
        /// @ref idfxx::epaper::refresh_timeout on, or nullptr to post no
        /// events. The loop must outlive the panel. The
        /// GPIO ISR service must already be installed (see
        /// @ref idfxx::epaper::panel::enable_refresh_events). Only available
        /// when CONFIG_ESP_EVENT_POST_FROM_ISR is enabled in menuconfig.
        event_loop* loop = nullptr;
#endif
        /// How the border (the strip around the active area) is driven on
        /// full and fast refreshes. With @ref idfxx::epaper::border::white,
        /// the border flashes with each refresh, like a black-to-white
        /// pixel. With @ref idfxx::epaper::border::black, it is driven
        /// black. With @ref idfxx::epaper::border::hold, it keeps its color
        /// and never flickers. May be changed later with @ref set_border.
        enum border border = border::white;
        /// Frame rate of the 4-level grayscale waveform. Applies to
        /// @ref color_mode::gray4 only, and does not affect the monochrome
        /// waveforms. Must be one of 5, 10, 15, 20, 30, 40, 50, 60, 70, 80,
        /// 90, 100, 110, 130, 150 or 200 Hz. Construction fails with
        /// `errc::invalid_arg` for any other value. The waveform has a fixed
        /// number of frames, so lower rates lengthen the refresh (3.6 s at
        /// 50 Hz, 6 s at 30 Hz, 9 s at 20 Hz). But lower rates also reduce
        /// the load on the drive supplies. This gives a deeper black and
        /// wider spacing between the gray levels.
        ///
        /// The gray levels themselves shift with this setting and with
        /// @ref gray4_source_voltage, so anything calibrated against the
        /// panel's gray response must be recalibrated after changing either.
        /// Operating points:
        /// - 20 Hz at +/-15 V (the default): the deepest black and the
        ///   widest gray spacing. The levels are stable whatever the image
        ///   content. A refresh takes ~9 s.
        /// - 50 Hz at +/-10 V: keeps the vendor's 3.6 s refresh, and the
        ///   levels do not depend on the content. But the black is lighter,
        ///   and both grays are in the dark end of the range.
        /// - 50 Hz at +/-15 V (the vendor's own operating point): a deep
        ///   black at 3.6 s. But the gray levels drop by up to ~15 % on
        ///   content with dense horizontal detail.
        quanta::frequency::hertz gray4_frame_rate{20};
        /// Magnitude of the positive and negative source drive voltages for
        /// the 4-level grayscale waveform (@ref color_mode::gray4 only).
        /// Must be 2.4 V to 15 V in 0.2 V steps. Construction fails with
        /// `errc::invalid_arg` for any other value. Higher voltages drive the
        /// ink harder but load the drive supplies more. The gray levels shift
        /// with this setting. See @ref gray4_frame_rate for the trade-offs
        /// and the recommended operating points.
        quanta::electro::millivolts gray4_source_voltage{15'000};
    };

    /**
     * @brief Returns a panel I/O configuration for communicating with a UC8179 over SPI.
     *
     * Fills in the SPI framing that the UC8179 controller requires (mode 0,
     * 8-bit commands and parameters, a dedicated D/C line), so only the
     * wiring-specific values are parameters.
     *
     * @param cs   GPIO wired to the panel's chip-select line.
     * @param dc   GPIO wired to the panel's data/command line.
     * @param pclk SPI clock frequency. The UC8179 supports up to 10 MHz
     *             for writes.
     *
     * @return A panel_io::spi_config ready to construct a panel_io.
     *
     * @code
     * idfxx::panel_io io(bus, idfxx::epaper::uc8179::spi_io_config(PIN_CS, PIN_DC));
     * idfxx::epaper::uc8179 display(io, {.busy_gpio = PIN_BUSY});
     * @endcode
     */
    [[nodiscard]] static panel_io::spi_config spi_io_config(
        gpio cs,
        gpio dc,
        quanta::frequency::hertz pclk = quanta::frequency::hertz{10'000'000}
    ) noexcept;

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a new UC8179 panel driver.
     *
     * Configures the BUSY and reset GPIOs, hardware-resets the controller,
     * runs the full initialization sequence, and clears both image planes
     * to white. The panel is then awake in @ref color_mode::mono and ready
     * for writes.
     *
     * Does not take ownership of @p panel_io. It is the caller's
     * responsibility to ensure that this panel does not outlive the panel
     * I/O interface.
     *
     * @param panel_io The panel I/O interface.
     * @param cfg   Panel configuration.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, including `errc::invalid_arg`
     *         for out-of-range dimensions, an unconnected `busy_gpio`, or an
     *         unsupported `gray4_frame_rate` or `gray4_source_voltage`.
     */
    [[nodiscard]] explicit uc8179(idfxx::panel_io& panel_io, config cfg);
#endif

    /**
     * @brief Creates a new UC8179 panel driver.
     *
     * Configures the BUSY and reset GPIOs, hardware-resets the controller,
     * runs the full initialization sequence, and clears both image planes
     * to white. The panel is then awake in @ref color_mode::mono and ready
     * for writes.
     *
     * Does not take ownership of @p panel_io. It is the caller's
     * responsibility to ensure that this panel does not outlive the panel
     * I/O interface.
     *
     * @param panel_io The panel I/O interface.
     * @param cfg   Panel configuration.
     *
     * @return The new uc8179, or an error.
     * @retval idfxx::errc::invalid_arg if one of these is true:
     *         - `busy_gpio` is not connected.
     *         - The width is zero, not a multiple of 8, or over 800.
     *         - The height is zero or over 600.
     *         - `gray4_frame_rate` or `gray4_source_voltage` is not a
     *           supported value.
     * @retval idfxx::errc::timeout if the controller's BUSY line does not
     *         release during initialization.
     */
    [[nodiscard]] static result<uc8179> make(idfxx::panel_io& panel_io, config cfg);

    ~uc8179() override;

    uc8179(const uc8179&) = delete;
    uc8179& operator=(const uc8179&) = delete;
    uc8179(uc8179&& other) noexcept;
    uc8179& operator=(uc8179&& other) noexcept;

private:
    // Waveform configuration currently loaded into the controller. The
    // UC8179 selects its update waveform at initialization (OTP banks or
    // register-written LUTs), not per refresh command, so the driver
    // re-initializes when a refresh needs a different waveform.
    enum class waveform : uint8_t { full, fast, partial, gray };

    // A rectangular pixel region of the panel, for partial-window
    // programming.
    struct region {
        size_t x;
        size_t y;
        size_t width;
        size_t height;
    };

    // Tag distinguishing the non-initializing constructor that make() uses
    // from the public throwing constructor with the same argument list.
    struct raw_tag {};

    explicit uc8179(raw_tag, idfxx::panel_io& panel_io, config cfg)
        : panel(
              cfg.width,
              cfg.height,
              cfg.busy_gpio,
              gpio::level::low,
              cfg.busy_timeout,
              cfg.reset_gpio
          )
        , _io_handle(panel_io.idf_handle()) {}

    // epaper::panel customization hooks.
    [[nodiscard]] result<void> do_write(
        const mono_framebuffer& fb,
        size_t row_start,
        size_t row_end,
        size_t x,
        size_t y
    ) override;
    [[nodiscard]] result<void> do_write(
        const gray4_framebuffer& fb,
        size_t row_start,
        size_t row_end,
        size_t x,
        size_t y
    ) override;
    [[nodiscard]] result<void> do_clear() override;
    [[nodiscard]] result<void> do_restore_baseline(const mono_framebuffer& fb) override;
    [[nodiscard]] result<void> do_refresh(refresh_mode mode) override;
    [[nodiscard]] bool do_supports(enum color_mode mode) const noexcept override;
    [[nodiscard]] bool do_supports(refresh_mode mode) const noexcept override;
    [[nodiscard]] bool do_supports(enum border b) const noexcept override;
    [[nodiscard]] result<void> do_set_color_mode(enum color_mode mode) override;
    [[nodiscard]] result<void> do_sleep() override;
    [[nodiscard]] result<void> do_wake() override;

    // Command sequencing helpers (see src/uc8179.cpp).
    [[nodiscard]] result<void> _cmd(uint8_t cmd);
    [[nodiscard]] result<void> _cmd(uint8_t cmd, std::initializer_list<uint8_t> params);
    [[nodiscard]] result<void> _cmd(uint8_t cmd, std::span<const uint8_t> params);
    [[nodiscard]] result<void> _stream(int cmd, std::span<const uint8_t> data);
    [[nodiscard]] result<void> _power_on();
    [[nodiscard]] result<void> _set_resolution();
    [[nodiscard]] result<void> _load_luts(
        std::span<const uint8_t> vcom,
        std::span<const uint8_t> ww,
        std::span<const uint8_t> kw,
        std::span<const uint8_t> wk,
        std::span<const uint8_t> kk
    );
    [[nodiscard]] result<void> _init_full();
    [[nodiscard]] result<void> _init_fast();
    [[nodiscard]] result<void> _init_partial();
    [[nodiscard]] result<void> _init_gray();
    [[nodiscard]] result<void> _ensure_waveform(waveform target);
    [[nodiscard]] result<void> _window_begin(region r);
    [[nodiscard]] result<void> _window_end();
    template<typename Write>
    [[nodiscard]] result<void> _in_window(region r, Write&& write);
    [[nodiscard]] result<void> _clear_ram(bool include_old_plane);
    [[nodiscard]] result<void> _update();

    // nullptr after move.
    esp_lcd_panel_io_handle_t _io_handle = nullptr;
    // The waveform that the controller is configured for. Empty after a failed
    // configuration.
    std::optional<waveform> _waveform;
    // PLL code for config::gray4_frame_rate (set by make()).
    uint8_t _gray_frame_rate_code = 0;
    // VDH/VDL code for config::gray4_source_voltage (set by make()).
    uint8_t _gray_source_code = 0;
};

} // namespace idfxx::epaper

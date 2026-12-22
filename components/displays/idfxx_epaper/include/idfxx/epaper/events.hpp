// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/epaper/events>
 * @file events.hpp
 * @brief ePaper panel event base and typed events.
 * @ingroup idfxx_epaper
 */

#include <idfxx/event>

#include <cstdint>

namespace idfxx::epaper {

/**
 * @headerfile <idfxx/epaper/events>
 * @brief Event IDs posted by an ePaper panel.
 */
enum class event_id : uint8_t {
    refresh_done,    ///< A refresh finished.
    refresh_timeout, ///< A refresh did not finish within the panel's busy timeout.
};

/**
 * @brief Event base for all ePaper panel events.
 *
 * A panel posts its events on the event loop in its driver's config. Listen
 * on that loop:
 * @code
 * loop.listener_add(idfxx::epaper::refresh_done, []() {
 *     // The glass shows the new frame.
 * });
 * @endcode
 */
IDFXX_EVENT_DEFINE_BASE(epaper_events, event_id);

/**
 * @brief Refresh-complete event.
 *
 * The panel posts it when the controller's BUSY line releases after a
 * refresh. The panel posts it for @ref panel::refresh as well as for
 * @ref panel::start_refresh. The event carries no data. Panels that post to
 * one loop therefore cannot be told apart. Give each panel its own loop if
 * the listener must know which panel finished.
 */
inline constexpr event<event_id> refresh_done{event_id::refresh_done};

/**
 * @brief Refresh-timeout event.
 *
 * The panel posts it instead of @ref refresh_done when the controller's BUSY
 * line does not release within the panel's busy timeout. The time starts when
 * the refresh starts. The panel posts it even if no task waits for the
 * refresh. It posts nothing more for that refresh, even if the line releases
 * later. The event carries no data.
 */
inline constexpr event<event_id> refresh_timeout{event_id::refresh_timeout};

} // namespace idfxx::epaper

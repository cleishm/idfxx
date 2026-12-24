// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/radio/events>
 * @file events.hpp
 * @brief Chip-agnostic radio event base and typed events.
 * @ingroup idfxx_radio
 */

#include <idfxx/event>
#include <idfxx/radio/types.hpp>

#include <cstdint>

namespace idfxx::radio {

/**
 * @headerfile <idfxx/radio/events>
 * @brief Event IDs posted by a radio driver.
 */
enum class event_id : uint8_t {
    tx_done,           ///< Transmit complete.
    rx_done,           ///< Receive complete (carries @ref rx_info).
    crc_error,         ///< A packet arrived but was not received.
    cad_done,          ///< Channel scan finished (carries @ref cad_info).
    preamble_detected, ///< Preamble detected in any receive mode.
};

/**
 * @brief Event base for all radio events.
 *
 * Subscribe to this base on a concrete driver's event loop:
 *
 * @code
 * loop.listener_add(idfxx::radio::rx_done,
 *     [](const idfxx::radio::rx_info& info) {
 *         // ...
 *     });
 * @endcode
 */
IDFXX_EVENT_DEFINE_BASE(radio_events, event_id);

/** @brief Transmit-complete event. */
inline constexpr event<event_id> tx_done{event_id::tx_done};

/**
 * @brief Receive-complete event, carrying the packet's @ref rx_info.
 *
 * The payload describes the packet that raised the event, which suits
 * metadata-only listeners (e.g. signal monitoring). To read the packet's
 * bytes, call `lora_transceiver::read_received` and pair the bytes with the
 * @ref rx_info that *it* returns. The driver queues packets received while
 * listening in a small FIFO, and drops the oldest packet when the FIFO
 * overflows. After an overflow, the packet that `read_received` returns can
 * be newer than the one that raised this event.
 */
inline constexpr event<event_id, rx_info> rx_done{event_id::rx_done};

/**
 * @brief Event for a packet that arrived but was not received.
 *
 * The packet failed its CRC check, its header had an error, or the driver could
 * not read the packet from the chip. A duty-cycled listen ends with such a
 * packet too. After a header error, some chips go on listening. The application can
 * start the listen again after each of these events.
 */
inline constexpr event<event_id> crc_error{event_id::crc_error};

/** @brief Channel-scan-complete event, carrying @ref cad_info. */
inline constexpr event<event_id, cad_info> cad_done{event_id::cad_done};

/**
 * @brief Preamble-detected event.
 *
 * It is posted in every receive mode: continuous, duty-cycled and single-shot.
 * A detected preamble can be noise, and no packet then follows it.
 */
inline constexpr event<event_id> preamble_detected{event_id::preamble_detected};

} // namespace idfxx::radio

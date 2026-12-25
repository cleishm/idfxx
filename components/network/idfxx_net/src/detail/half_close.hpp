// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

// Workaround for a use after free in lwIP (https://github.com/lwip-tcpip/lwip/pull/139).
//
// After the send side of a TCP connection is shut down, lwIP can free the control block of the
// connection without clearing the pointer to it in the netconn:
// - in the TIME_WAIT state, when its time ends or when lwIP needs the control block for another
//   connection;
// - in the LAST_ACK state, when the peer acknowledges the FIN, if the netconn has shut down its
//   receive side. lwIP does that itself when the end of the stream is read.
// The next operation on the netconn, such as a close, then uses the freed control block.
//
// To avoid this, the netconn releases the control block when both sides have sent a FIN and the
// netconn has all the data. The netconn is then in the state in which lwIP leaves it when it
// reports the end of a connection. Until lwIP has delivered the last data, the netconn keeps the
// control block. That is safe: the receive side is still open, so lwIP reports the end of the
// connection.
//
// ESP-IDF also shuts down the send side itself if the receive queue has no space for the end of the
// stream. A shutdown of the receive side then has the same problem.
//
// When every supported ESP-IDF has the fix, remove this file and call lwip_shutdown() and
// netconn_shutdown() directly. The handling of _send_shut must stay: lwIP then releases the control
// block itself, a little later. take_last_error() must also stay. The case that ended_normally()
// handles needs another solution, unless lwIP has a fix for it too. The same applies to a receive
// that is blocked while a send is in progress: shutdown_recv() ends it, but lwip_shutdown() does
// not.
//
// If the connection ends before or during one of these shutdowns, the shutdown fails with ERR_CONN
// or ENOTCONN. The caller checks ended_normally() then.

#include <lwip/err.h>

// Forward declaration from lwIP.
struct netconn;

namespace idfxx::net::detail {

/**
 * @brief Shuts down the send side of a TCP netconn. Use it in place of `netconn_shutdown()`.
 */
[[nodiscard]] err_t shutdown_send(::netconn* conn) noexcept;

/**
 * @brief Shuts down the send side of a TCP socket. Use it in place of `lwip_shutdown()`.
 *
 * @return 0, or -1 with the error in `errno`.
 */
[[nodiscard]] int shutdown_send(int fd) noexcept;

/**
 * @brief Shuts down only the receive side of a TCP netconn. Use it in place of
 *        `netconn_shutdown()`.
 */
[[nodiscard]] err_t shutdown_recv(::netconn* conn) noexcept;

/**
 * @brief Shuts down only the receive side of a TCP socket. Use it in place of `lwip_shutdown()`.
 *
 * @return 0, or -1 with the error in `errno`.
 */
[[nodiscard]] int shutdown_recv(int fd) noexcept;

/**
 * @brief Returns whether the TCP connection of a netconn ended normally: both sides have closed,
 * and no received data was lost.
 *
 * lwIP can lose the end of the stream, for example if the receive queue is full when the connection
 * ends. A receive after the last data then fails with `ERR_CONN` or `ERR_RST`.
 */
[[nodiscard]] bool ended_normally(::netconn* conn) noexcept;

/**
 * @brief Returns whether the TCP connection of a socket ended normally.
 *
 * A receive then fails with `ENOTCONN` or `ECONNRESET` in the same cases as for a netconn. Also
 * call this before a receive: the receive of the last data can clear the state that shows the end.
 */
[[nodiscard]] bool ended_normally(int fd) noexcept;

/**
 * @brief Returns and clears the pending error of a socket, as an `errno` value.
 *
 * lwIP stores the normal end of a connection as a pending error too. This function returns 0 for it
 * and does not clear it. Without it, lwIP reports a reset in place of the end of the stream.
 */
[[nodiscard]] int take_last_error(int fd) noexcept;

} // namespace idfxx::net::detail

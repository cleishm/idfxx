// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

#include <fcntl.h>
#include <lwip/opt.h>
#include <lwip/sockets.h>

namespace idfxx::net::detail {

/**
 * @brief Turns the linger time of a non-blocking socket off. Call it before a close, and before a
 *        shutdown that leaves both sides closed.
 *
 * lwIP cannot wait for a linger time on a non-blocking socket. If the peer has not acknowledged all
 * data, the close fails with `EWOULDBLOCK` and the socket stays allocated. lwIP has already removed
 * its callbacks then, so the socket is not told when lwIP frees the control block. Without a linger
 * time, the close succeeds at once, and lwIP still sends the data.
 *
 * A linger time of 0 stays set. It resets the connection, and lwIP does not wait for that.
 */
inline void disable_blocking_linger([[maybe_unused]] int fd) noexcept {
#if LWIP_SO_LINGER
    ::linger value{};
    socklen_t len = sizeof(value);
    if ((lwip_fcntl(fd, F_GETFL, 0) & O_NONBLOCK) != 0 &&
        lwip_getsockopt(fd, SOL_SOCKET, SO_LINGER, &value, &len) == 0 && value.l_onoff != 0 &&
        value.l_linger > 0) {
        value = {};
        lwip_setsockopt(fd, SOL_SOCKET, SO_LINGER, &value, sizeof(value));
    }
#endif
}

} // namespace idfxx::net::detail

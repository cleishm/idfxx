// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "detail/select.hpp"

#include "detail/error.hpp"

#include <idfxx/net/error>

#include <algorithm>
#include <cstdint>
#include <errno.h>
#include <limits>
#include <lwip/sockets.h>

namespace idfxx::net::detail {

result<void> wait(int fd, idfxx::flags<wait_for> what, std::chrono::milliseconds timeout) noexcept {
    fd_set rd, wr, ex;
    FD_ZERO(&rd);
    FD_ZERO(&wr);
    FD_ZERO(&ex);
    fd_set* prd = nullptr;
    fd_set* pwr = nullptr;
    fd_set* pex = nullptr;
    if (what.contains(wait_for::read)) {
        FD_SET(fd, &rd);
        prd = &rd;
    }
    if (what.contains(wait_for::write)) {
        FD_SET(fd, &wr);
        pwr = &wr;
    }
    if (what.contains(wait_for::except)) {
        FD_SET(fd, &ex);
        pex = &ex;
    }

    // lwIP reads the timeout as milliseconds in a long. A timeout of INT_MAX milliseconds or longer
    // has no limit, and lwIP then gets no timeout. A zero or negative timeout polls the socket.
    // lwIP waits at least one millisecond for a negative timeval, so the timeval is zero instead.
    timeval tv{};
    timeval* ptv = nullptr;
    if (timeout.count() < std::numeric_limits<int>::max()) {
        const int64_t ms = std::max<int64_t>(timeout.count(), 0);
        tv.tv_sec = static_cast<decltype(tv.tv_sec)>(ms / 1000);
        tv.tv_usec = static_cast<decltype(tv.tv_usec)>((ms % 1000) * 1000);
        ptv = &tv;
    }

    int n = lwip_select(fd + 1, prd, pwr, pex, ptv);
    if (n < 0) {
        return error(errno_to_error_code(errno));
    }
    if (n == 0) {
        return error(errc::timed_out);
    }
    return {};
}

} // namespace idfxx::net::detail

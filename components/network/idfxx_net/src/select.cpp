// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "detail/select.hpp"

#include "detail/error.hpp"

#include <idfxx/net/detail/select_wait.hpp>
#include <idfxx/net/error>

#include <chrono>
#include <cstdint>
#include <errno.h>
#include <lwip/sockets.h>
#include <optional>

namespace idfxx::net::detail {

namespace {

// Makes one select() call that waits for at most the slice. A slice of std::nullopt has no
// limit. Returns the result of select().
int select_once(
    int fd,
    idfxx::flags<wait_for> what,
    std::optional<std::chrono::milliseconds> slice
) {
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

    // lwIP gets no timeval for a slice with no limit. select_wait() never gives a negative slice,
    // for which lwIP would wait at least one millisecond.
    timeval tv{};
    timeval* ptv = nullptr;
    if (slice) {
        const int64_t ms = slice->count();
        tv.tv_sec = static_cast<decltype(tv.tv_sec)>(ms / 1000);
        tv.tv_usec = static_cast<decltype(tv.tv_usec)>((ms % 1000) * 1000);
        ptv = &tv;
    }
    return lwip_select(fd + 1, prd, pwr, pex, ptv);
}

} // namespace

result<void> wait(int fd, idfxx::flags<wait_for> what, std::chrono::milliseconds timeout) noexcept {
    using clock = std::chrono::steady_clock;

    auto slice = select_wait(timeout);
    // A timeout that is longer than one select() call is measured from now, and the wait is
    // repeated until the timeout has passed.
    const bool repeat = slice && timeout > *slice;
    const auto deadline = repeat ? clock::now() + timeout : clock::time_point{};
    for (;;) {
        const int n = select_once(fd, what, slice);
        if (n < 0) {
            return error(errno_to_error_code(errno));
        }
        if (n > 0) {
            return {};
        }
        if (!repeat) {
            return error(errc::timed_out);
        }
        const auto remaining =
            std::chrono::ceil<std::chrono::milliseconds>(deadline - clock::now());
        if (remaining <= std::chrono::milliseconds::zero()) {
            return error(errc::timed_out);
        }
        slice = select_wait(remaining);
    }
}

} // namespace idfxx::net::detail

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "detail/sockopt.hpp"

#include "detail/error.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <limits>
#include <lwip/opt.h>
#include <lwip/sockets.h>
#include <net/if.h>

namespace idfxx::net::detail {

result<void> set_non_blocking(int fd, bool on) noexcept {
    if (fd < 0) {
        return error(errc::invalid_state);
    }
    int flags = lwip_fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return error(errno_to_error_code(errno));
    }
    int new_flags = on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    if (lwip_fcntl(fd, F_SETFL, new_flags) < 0) {
        return error(errno_to_error_code(errno));
    }
    return {};
}

result<void> set_int_option(int fd, int level, int name, int value) noexcept {
    if (fd < 0) {
        return error(errc::invalid_state);
    }
    if (lwip_setsockopt(fd, level, name, &value, sizeof(value)) != 0) {
        return error(errno_to_error_code(errno));
    }
    return {};
}

result<int> get_int_option(int fd, int level, int name) noexcept {
    if (fd < 0) {
        return error(errc::invalid_state);
    }
    int value = 0;
    socklen_t len = sizeof(value);
    if (lwip_getsockopt(fd, level, name, &value, &len) != 0) {
        return error(errno_to_error_code(errno));
    }
    return value;
}

#ifdef CONFIG_LWIP_IPV6
result<void> set_ipv6_only(int fd, bool on) noexcept {
    return set_int_option(fd, IPPROTO_IPV6, IPV6_V6ONLY, on ? 1 : 0);
}
#endif

result<void> set_bind_to_device(int fd, std::string_view ifname) noexcept {
    if (fd < 0) {
        return error(errc::invalid_state);
    }
    if (ifname.size() >= IFNAMSIZ) {
        return error(errc::invalid_argument);
    }
    char buf[IFNAMSIZ];
    std::memcpy(buf, ifname.data(), ifname.size());
    buf[ifname.size()] = '\0';
    if (lwip_setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, buf, ifname.size() + 1) != 0) {
        return error(errno_to_error_code(errno));
    }
    return {};
}

result<void> set_timeout(int fd, int optname, std::chrono::milliseconds t) noexcept {
    if (fd < 0) {
        return error(errc::invalid_state);
    }
    const int64_t ms = std::clamp<int64_t>(
        t.count(), std::numeric_limits<int>::min(), std::numeric_limits<int>::max()
    );
    timeval tv;
    tv.tv_sec = static_cast<decltype(tv.tv_sec)>(ms / 1000);
    tv.tv_usec = static_cast<decltype(tv.tv_usec)>((ms % 1000) * 1000);
    if (lwip_setsockopt(fd, SOL_SOCKET, optname, &tv, sizeof(tv)) != 0) {
        return error(errno_to_error_code(errno));
    }
    return {};
}

namespace {

// The longest time in whole seconds that lwIP can hold in its 32-bit millisecond keep-alive time
constexpr int64_t max_keep_alive_seconds = std::numeric_limits<uint32_t>::max() / 1000;
// TCP_KEEPCNT takes an int
constexpr int64_t max_keep_alive_count = std::numeric_limits<int>::max();

struct keep_alive_values {
    int64_t idle;     // seconds
    int64_t interval; // seconds
    int64_t count;
};

// Limits the values so that idle + max(count, 1) * interval fits in max_keep_alive_seconds. The
// idle time sets how often an idle but healthy connection is probed, because an answered probe
// restarts it. The count and the interval matter only after the peer stops answering, so they are
// reduced instead of the idle time. The idle time is limited only so that one probe with an
// interval of 1 second fits. The count is reduced first, then the interval. A count of 0 keeps room
// for one probe, so that a later count of 1 still fits.
keep_alive_values fit_keep_alive(int64_t idle, int64_t interval, int64_t count) noexcept {
    constexpr int64_t limit = max_keep_alive_seconds;
    idle = std::clamp<int64_t>(idle, 0, limit);
    interval = std::clamp<int64_t>(interval, 0, limit);
    count = std::clamp<int64_t>(count, 0, max_keep_alive_count);
    if (interval > 0) {
        idle = std::min(idle, limit - 1);
        interval = std::min(interval, limit - idle);
        count = std::min(count, (limit - idle) / interval);
    }
    return {idle, interval, count};
}

result<keep_alive_values> get_keep_alive(int fd) noexcept {
    auto idle = get_int_option(fd, IPPROTO_TCP, TCP_KEEPIDLE);
    if (!idle) {
        return error(idle.error());
    }
    auto interval = get_int_option(fd, IPPROTO_TCP, TCP_KEEPINTVL);
    if (!interval) {
        return error(interval.error());
    }
    auto count = get_int_option(fd, IPPROTO_TCP, TCP_KEEPCNT);
    if (!count) {
        return error(count.error());
    }
    return keep_alive_values{*idle, *interval, *count};
}

result<void> set_keep_alive_option(int fd, int optname, int64_t value) noexcept {
    return set_int_option(fd, IPPROTO_TCP, optname, static_cast<int>(value));
}

} // namespace

result<void> set_keep_alive(
    int fd,
    std::optional<std::chrono::seconds> idle,
    std::optional<std::chrono::seconds> interval,
    std::optional<uint32_t> count
) noexcept {
    if (!idle && !interval && !count) {
        return {};
    }
    auto current = get_keep_alive(fd);
    if (!current) {
        return error(current.error());
    }
    const auto target = fit_keep_alive(
        idle ? idle->count() : current->idle,
        interval ? interval->count() : current->interval,
        count ? int64_t{*count} : current->count
    );
    struct option {
        int name;
        int64_t current;
        int64_t target;
    };
    const std::array<option, 3> options{{
        {TCP_KEEPIDLE, current->idle, target.idle},
        {TCP_KEEPINTVL, current->interval, target.interval},
        {TCP_KEEPCNT, current->count, target.count},
    }};
    // The values that become smaller are set first and the values that become larger last. After
    // each setsockopt, every value is then no larger than the current one or no larger than the
    // target one. As a result, the combination fits after each setsockopt if the current and the
    // target combinations fit.
    for (bool larger : {false, true}) {
        for (const auto& o : options) {
            if (o.target != o.current && (o.target > o.current) == larger) {
                if (auto r = set_keep_alive_option(fd, o.name, o.target); !r) {
                    return r;
                }
            }
        }
    }
    return {};
}

result<void> set_keep_idle(int fd, std::chrono::seconds idle) noexcept {
    int64_t limit = max_keep_alive_seconds;
    if (auto current = get_keep_alive(fd)) {
        const int64_t interval = std::clamp<int64_t>(current->interval, 0, max_keep_alive_seconds);
        limit = std::max<int64_t>(limit - std::max<int64_t>(current->count, 1) * interval, 0);
    }
    return set_keep_alive_option(fd, TCP_KEEPIDLE, std::clamp<int64_t>(idle.count(), 0, limit));
}

result<void> set_keep_interval(int fd, std::chrono::seconds interval) noexcept {
    int64_t limit = max_keep_alive_seconds;
    if (auto current = get_keep_alive(fd)) {
        const int64_t idle = std::clamp<int64_t>(current->idle, 0, max_keep_alive_seconds);
        limit = (limit - idle) / std::max<int64_t>(current->count, 1);
    }
    return set_keep_alive_option(
        fd, TCP_KEEPINTVL, std::clamp<int64_t>(interval.count(), 0, limit)
    );
}

result<void> set_keep_count(int fd, uint32_t count) noexcept {
    int64_t n = std::min<int64_t>(count, max_keep_alive_count);
    if (n > 0) {
        if (auto current = get_keep_alive(fd); current && current->interval > 0) {
            const int64_t idle = std::clamp<int64_t>(current->idle, 0, max_keep_alive_seconds);
            const int64_t fit = (max_keep_alive_seconds - idle) / current->interval;
            n = std::max<int64_t>(std::min(n, fit), 1);
        }
    }
    return set_keep_alive_option(fd, TCP_KEEPCNT, n);
}

std::error_code io_error_code(int fd, int errno_value) noexcept {
    bool would_block = errno_value == EAGAIN;
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
    would_block = would_block || errno_value == EWOULDBLOCK;
#endif
    if (would_block) {
        int flags = lwip_fcntl(fd, F_GETFL, 0);
        if (flags >= 0 && (flags & O_NONBLOCK) == 0) {
            return make_error_code(errc::timed_out);
        }
    }
    return errno_to_error_code(errno_value);
}

} // namespace idfxx::net::detail

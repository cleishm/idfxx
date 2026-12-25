// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "detail/error.hpp"
#include "detail/half_close.hpp"
#include "detail/ip_addr.hpp"
#include "detail/netconn.hpp"

#include <idfxx/net/netconn/stream_channel>

#include <algorithm>
#include <lwip/api.h>
#include <lwip/ip_addr.h>
#include <lwip/netbuf.h>
#include <lwip/opt.h>
#include <lwip/pbuf.h>
#include <tuple>
#include <utility>

// Verify the protocol tag for TCP and TCP+IPv6 matches lwIP.
static_assert(NETCONN_TCP == 0x10);
#ifdef CONFIG_LWIP_IPV6
static_assert((NETCONN_TCP | NETCONN_TYPE_IPV6) == NETCONN_TCP_IPV6);
#endif

// The `more` / `dont_block` flags pass straight through to lwIP, so their
// values must match. `no_copy` is translated explicitly in try_send (copy is
// the default), so it is not required to match a NETCONN_* bit.
static_assert(std::to_underlying(idfxx::net::netconn::write_flag::more) == NETCONN_MORE);
static_assert(std::to_underlying(idfxx::net::netconn::write_flag::dont_block) == NETCONN_DONTBLOCK);

namespace idfxx::net::netconn {

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
stream_channel::stream_channel()
    : stream_channel(idfxx::unwrap(make())) {}

stream_channel::stream_channel(address_family fam)
    : stream_channel(idfxx::unwrap(make(fam))) {}
#endif

result<stream_channel> stream_channel::make() {
    return make(address_family::ipv4);
}

result<stream_channel> stream_channel::make(address_family fam) {
    auto conn = detail::make_netconn(NETCONN_TCP, fam);
    if (!conn) {
        return error(conn.error());
    }
    return stream_channel(*conn, fam);
}

result<void> stream_channel::try_connect(const endpoint& peer) {
    if (_conn == nullptr) {
        return error(errc::invalid_state);
    }
    auto bound = net::detail::endpoint_to_ip_addr(peer);
    if (!bound) {
        return error(errc::invalid_argument);
    }
    auto& [ip, port] = *bound;
    auto rc = ::netconn_connect(_conn, &ip, port);
    if (rc != ERR_OK) {
        return error(lwip_err_to_error_code(rc));
    }
    return {};
}

result<size_t> stream_channel::try_send(byte_view data, idfxx::flags<write_flag> flags) {
    if (_conn == nullptr) {
        return error(errc::invalid_state);
    }
    // Copy by default. Reference the caller's buffer only when no_copy is set.
    uint8_t apiflags = flags.contains(write_flag::no_copy) ? NETCONN_NOCOPY : NETCONN_COPY;
    if (flags.contains(write_flag::more)) {
        apiflags |= NETCONN_MORE;
    }
    if (flags.contains(write_flag::dont_block)) {
        apiflags |= NETCONN_DONTBLOCK;
    }
    // A failed send can clear the state that shows the normal end of the connection. This call
    // records the end first, for the next receive.
    std::ignore = net::detail::ended_normally(_conn);
    size_t written = 0;
    auto rc = ::netconn_write_partly(_conn, data.data(), data.size(), apiflags, &written);
    if (rc != ERR_OK) {
        return error(lwip_err_to_error_code(rc));
    }
    return written;
}

result<size_t> stream_channel::try_send(std::string_view data, idfxx::flags<write_flag> flags) {
    return try_send(std::as_bytes(std::span<const char>(data.data(), data.size())), flags);
}

result<buffer> stream_channel::try_recv() {
    if (_conn == nullptr) {
        return error(errc::invalid_state);
    }
    if (_pending.is_open()) {
        // Return the rest of the segment that try_recv(byte_span) has started to read.
        ::netbuf* rest = _pending.idf_handle();
        rest->p = pbuf_free_header(rest->p, static_cast<u16_t>(_pending_offset));
        rest->ptr = rest->p;
        _pending_offset = 0;
        return std::exchange(_pending, buffer{});
    }
    if (_eof) {
        return buffer{};
    }
    ::netbuf* buf = nullptr;
    auto rc = ::netconn_recv(_conn, &buf);
    // A shutdown or a close in another task sets _eof before it ends a blocked receive.
    if (rc == ERR_CLSD || (rc != ERR_OK && _eof) ||
        ((rc == ERR_RST || rc == ERR_CONN) && net::detail::ended_normally(_conn))) {
        // Graceful peer close: return a non-owning buffer so callers can detect
        // EOF via `is_open() == false` rather than catching an exception.
        _eof = true;
        return buffer{};
    }
    if (rc != ERR_OK) {
        return error(lwip_err_to_error_code(rc));
    }
    return buffer(buf);
}

result<byte_span> stream_channel::try_recv(byte_span buf) {
    if (_conn == nullptr) {
        return error(errc::invalid_state);
    }
    if (buf.empty()) {
        return buf;
    }

    // First return the data left over from a previous oversized receive, so that
    // the byte stream is preserved across the segment boundary.
    if (_pending.is_open()) {
        const size_t total = _pending.len();
        const size_t remaining = total - _pending_offset;
        const auto to_copy = static_cast<uint16_t>(std::min(remaining, buf.size()));
        const auto copied = ::netbuf_copy_partial(
            _pending.idf_handle(), buf.data(), to_copy, static_cast<uint16_t>(_pending_offset)
        );
        _pending_offset += copied;
        if (_pending_offset >= total) {
            _pending = buffer{};
            _pending_offset = 0;
        }
        return buf.first(copied);
    }

    // Fetch the next netbuf from the stack.
    auto nb = try_recv();
    if (!nb) {
        return error(nb.error());
    }
    const size_t nb_len = nb->len();
    if (nb_len <= buf.size()) {
        return buf.first(nb->copy_into(buf));
    }

    // The caller's buffer is smaller than the segment that lwIP delivered. Copy
    // what fits and keep the netbuf, so that the rest can be returned on later
    // calls.
    const auto copied =
        ::netbuf_copy_partial(nb->idf_handle(), buf.data(), static_cast<uint16_t>(buf.size()), 0);
    _pending = std::move(*nb);
    _pending_offset = copied;
    return buf.first(copied);
}

result<size_t> stream_channel::try_read(byte_span buf) {
    return try_recv(buf).transform([](byte_span r) { return r.size(); });
}

// Returns whether a shutdown or a close failed only because the connection has ended normally.
static bool is_ended(::netconn* conn, err_t err, bool send_shut) noexcept {
    return err == ERR_CONN && (send_shut || net::detail::ended_normally(conn));
}

template<typename F>
result<void> stream_channel::_end_receive(F op) {
    _pending = buffer{};
    _pending_offset = 0;
    // A receive that is blocked in another task must see this when op ends it.
    const bool was_eof = std::exchange(_eof, true);
    const err_t rc = op(_conn);
    if (rc != ERR_OK && !is_ended(_conn, rc, _send_shut)) {
        _eof = was_eof;
        return error(lwip_err_to_error_code(rc));
    }
    return {};
}

result<void> stream_channel::try_close() {
    if (_conn == nullptr) {
        return error(errc::invalid_state);
    }
    return _end_receive([](::netconn* conn) { return ::netconn_close(conn); }).transform([this] {
        _send_shut = true;
    });
}

result<void> stream_channel::try_shutdown() {
    if (_conn == nullptr) {
        return error(errc::invalid_state);
    }
    return _end_receive(
               [](::netconn* conn) { return ::netconn_shutdown(conn, 1, 1); }
    ).transform([this] { _send_shut = true; });
}

result<void> stream_channel::try_shutdown(direction dir) {
    if (_conn == nullptr) {
        return error(errc::invalid_state);
    }
    if (dir == direction::receive) {
        return _send_shut
            ? try_shutdown()
            : _end_receive([](::netconn* conn) { return net::detail::shutdown_recv(conn); });
    }
    const err_t rc = net::detail::shutdown_send(_conn);
    if (rc != ERR_OK && !is_ended(_conn, rc, _send_shut)) {
        return error(lwip_err_to_error_code(rc));
    }
    _send_shut = true;
    return {};
}

} // namespace idfxx::net::netconn

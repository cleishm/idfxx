// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/net/stream_socket>
 * @file stream_socket.hpp
 * @brief Type-safe TCP stream socket.
 *
 * @defgroup idfxx_net_stream_socket Stream Socket
 * @ingroup idfxx_net
 * @brief A reliable byte-stream (TCP) socket.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/byte_source>
#include <idfxx/byte_view>
#include <idfxx/net/detail/ip_io_socket_base.hpp>
#include <idfxx/net/endpoint>
#include <idfxx/net/error>
#include <idfxx/net/resolver>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace idfxx::net {

class listener;

/**
 * @headerfile <idfxx/net/stream_socket>
 * @brief A TCP stream socket.
 *
 * Use `idfxx::net::listener` to accept inbound connections. This class is for
 * outbound client connections and for the per-connection socket returned by
 * the listener.
 *
 * Ownership is exclusive: the socket is non-copyable and move-only. A
 * moved-from socket may only be destroyed, move-assigned, or queried via
 * `is_open()` (which returns `false`). Calling any other method on it is
 * undefined behavior. The destructor closes the socket if open.
 *
 * The class is `[[nodiscard]]`. The compiler warns when a temporary that
 * connects on construction is discarded (e.g. `stream_socket{peer};` as a
 * statement), because the connection that it opened would be closed
 * immediately.
 *
 * @code
 * idfxx::net::stream_socket sock(idfxx::net::endpoint(idfxx::net::ipv4_addr(127, 0, 0, 1), 8080));
 * sock.set_recv_timeout(std::chrono::seconds(5));
 * std::array<std::byte, 256> buf;
 * auto data = sock.recv(buf);
 * @endcode
 */
class [[nodiscard]] stream_socket : public detail::ip_io_socket_base {
public:
    /**
     * @headerfile <idfxx/net/stream_socket>
     * @brief Stream socket configuration.
     *
     * Defaults produce a blocking IPv4 TCP socket. All fields except `family`
     * correspond directly to options that can also be set later via the
     * `set_*` methods.
     */
    struct config {
        address_family family = address_family::ipv4; ///< Address family (IPv4 / IPv6).
        /// If true, I/O calls fail immediately with `errc::operation_would_block` when no
        /// data or buffer space is available rather than blocking the calling task.
        /// Equivalent to the POSIX `O_NONBLOCK` flag.
        bool non_blocking = false;
        /// Maximum time `recv` will block waiting for data before failing with
        /// `errc::timed_out`.
        /// Values larger than `INT_MAX` milliseconds are clamped to `INT_MAX` milliseconds.
        std::optional<std::chrono::milliseconds> recv_timeout = std::nullopt;
        /// Maximum time `send` will block waiting for buffer space before failing with
        /// `errc::timed_out`.
        /// Values larger than `INT_MAX` milliseconds are clamped to `INT_MAX` milliseconds.
        std::optional<std::chrono::milliseconds> send_timeout = std::nullopt;
        /// Allow `bind` to reuse a local address that is still in `TIME_WAIT`. Equivalent
        /// to the POSIX `SO_REUSEADDR` socket option.
        bool reuse_address = false;
        /// Disable Nagle's algorithm, so that small writes are sent immediately rather than
        /// being coalesced. Equivalent to the POSIX `TCP_NODELAY` option.
        bool no_delay = false;
        /// Send periodic probes on idle TCP connections to detect dead peers. Equivalent
        /// to the POSIX `SO_KEEPALIVE` option.
        bool keep_alive = false;
        /// Time the connection must be idle before keep-alive probes start. Equivalent to the POSIX
        /// `TCP_KEEPIDLE` option. A negative time is set as 0. The idle time plus the count times
        /// the interval is limited to `UINT32_MAX` milliseconds (about 49.7 days). A longer
        /// combination is shortened. The idle time is kept. The count is reduced first, then the
        /// interval. For a setting that is std::nullopt, the combination uses the socket's current
        /// value, which can also be reduced.
        std::optional<std::chrono::seconds> keep_idle = std::nullopt;
        /// Interval between successive keep-alive probes. Equivalent to the POSIX `TCP_KEEPINTVL`
        /// option. A negative time is set as 0. The idle time plus the count times the interval is
        /// limited to `UINT32_MAX` milliseconds (about 49.7 days). A longer combination is
        /// shortened. The idle time is kept. The count is reduced first, then the interval. For a
        /// setting that is std::nullopt, the combination uses the socket's current value, which can
        /// also be reduced.
        std::optional<std::chrono::seconds> keep_interval = std::nullopt;
        /// Maximum number of unacknowledged keep-alive probes before the connection is dropped.
        /// Equivalent to the POSIX `TCP_KEEPCNT` option. The idle time plus the count times the
        /// interval is limited to `UINT32_MAX` milliseconds (about 49.7 days). A longer combination
        /// is shortened. The idle time is kept. The count is reduced first, then the interval. For
        /// a setting that is std::nullopt, the combination uses the socket's current value, which
        /// can also be reduced.
        std::optional<uint32_t> keep_count = std::nullopt;
#ifdef CONFIG_LWIP_IPV6
        /// Restrict an IPv6 socket to IPv6 traffic only. Equivalent to the POSIX
        /// `IPV6_V6ONLY` option. Only available when `CONFIG_LWIP_IPV6` is enabled.
        bool ipv6_only = false;
#endif
        /// Restrict the socket to a specific network interface, identified by name.
        /// Equivalent to the POSIX `SO_BINDTODEVICE` option.
        std::optional<std::string_view> bind_to_device = std::nullopt;
    };

    // ----- construction (unconnected) -----

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a new TCP socket with default configuration (IPv4, blocking).
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure.
     */
    stream_socket();

    /**
     * @brief Creates a new TCP socket of the given address family.
     *
     * @param fam Address family.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit stream_socket(address_family fam);

    /**
     * @brief Creates a new TCP socket with the given configuration.
     *
     * @param cfg Socket configuration.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit stream_socket(const config& cfg);
#endif

    /**
     * @brief Creates a new TCP socket with default configuration (IPv4, blocking).
     *
     * @return The new socket, or an error.
     */
    [[nodiscard]] static result<stream_socket> make();

    /**
     * @brief Creates a new TCP socket of the given address family.
     *
     * @param fam Address family.
     * @return The new socket, or an error.
     */
    [[nodiscard]] static result<stream_socket> make(address_family fam);

    /**
     * @brief Creates a new TCP socket with the given configuration.
     *
     * @param cfg Socket configuration.
     * @return The new socket, or an error.
     */
    [[nodiscard]] static result<stream_socket> make(const config& cfg);

    // ----- connect_to (single peer) -----

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a TCP socket and synchronously connects to the peer.
     *
     * Address family is taken from the peer endpoint.
     *
     * @warning This constructor blocks on the TCP handshake and throws
     *          `std::system_error` on a transient network failure (refused,
     *          unreachable, …). For a result-based or timed connect, use the
     *          `connect_to` / `connect_to_for` factories instead.
     *
     * @param peer Remote endpoint to connect to.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit stream_socket(const endpoint& peer);

    /**
     * @brief Creates a TCP socket with the given configuration and connects to the peer.
     *
     * Address family is taken from the peer endpoint and overrides `cfg.family`.
     *
     * @warning This constructor blocks on the TCP handshake and throws
     *          `std::system_error` on a transient network failure.
     *
     * @param peer Remote endpoint to connect to.
     * @param cfg  Socket configuration.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit stream_socket(const endpoint& peer, const config& cfg);
#endif

    /**
     * @brief Creates a TCP socket and synchronously connects to the peer.
     *
     * @param peer Remote endpoint to connect to.
     * @return The connected socket, or an error.
     */
    [[nodiscard]] static result<stream_socket> connect_to(const endpoint& peer);

    /**
     * @brief Creates a TCP socket with the given configuration and connects to the peer.
     *
     * @param peer Remote endpoint to connect to.
     * @param cfg  Socket configuration.
     * @return The connected socket, or an error.
     */
    [[nodiscard]] static result<stream_socket> connect_to(const endpoint& peer, const config& cfg);

    // ----- connect_to (resolve a host, try each candidate until one connects) -----

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Resolves @p host : @p port and connects to the first reachable endpoint,
     *        using default socket configuration.
     *
     * Equivalent to `connect_to(host, port, {}, {})`. See the four-argument
     * overload for the full semantics.
     *
     * @warning This constructor performs a blocking DNS resolution and TCP
     *          connect, and throws `std::system_error` on resolution failure or
     *          a transient network failure. For a result-based or timed connect,
     *          use the `connect_to` / `connect_to_for` factories instead.
     *
     * @param host Host name or numeric address.
     * @param port Port number in host byte order.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on resolution failure or if every candidate fails to connect.
     */
    [[nodiscard]] explicit stream_socket(std::string_view host, port_number port);

    /**
     * @brief Resolves @p host : @p port and connects to the first reachable endpoint.
     *
     * Endpoints are tried in resolution order. The first connection that succeeds is
     * used. If every candidate fails, the last connect error is reported. If resolution
     * succeeds but yields no candidates, throws `errc::name_not_found`.
     *
     * @warning This constructor performs a blocking DNS resolution and TCP
     *          connect, and throws `std::system_error` on resolution failure or
     *          a transient network failure.
     *
     * @param host Host name or numeric address.
     * @param port Port number in host byte order.
     * @param cfg  Socket configuration (`cfg.family` is overridden per candidate).
     * @param opts Resolver options.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on resolution failure or if every candidate fails to connect.
     */
    [[nodiscard]] explicit stream_socket(
        std::string_view host,
        port_number port,
        const config& cfg,
        const resolver_options& opts = {}
    );
#endif

    /**
     * @brief Resolves @p host : @p port and connects to the first reachable endpoint,
     *        using default socket configuration.
     *
     * The `std::string_view` host selects this resolving overload. Pass an
     * `endpoint` to connect directly without resolution.
     *
     * Equivalent to `connect_to(host, port, {}, {})`. See the four-argument
     * overload for the full semantics.
     *
     * @param host Host name or numeric address.
     * @param port Port number in host byte order.
     * @return The connected socket, or an error.
     */
    [[nodiscard]] static result<stream_socket> connect_to(std::string_view host, port_number port);

    /**
     * @brief Resolves @p host : @p port and connects to the first reachable endpoint.
     *
     * Endpoints are tried in resolution order. The first connection that succeeds is
     * used. If every candidate fails, the last connect error is returned. If resolution
     * succeeds but yields no candidates, returns `errc::name_not_found`.
     *
     * @param host Host name or numeric address.
     * @param port Port number in host byte order.
     * @param cfg  Socket configuration (`cfg.family` is overridden per candidate).
     * @param opts Resolver options.
     * @return The connected socket, or an error.
     */
    [[nodiscard]] static result<stream_socket> connect_to(
        std::string_view host,
        port_number port,
        const config& cfg,
        const resolver_options& opts = {}
    );

    // ----- connect_to_for (resolve a host with per-candidate timeout) -----

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Resolves @p host : @p port and connects to the first reachable endpoint,
     *        using default socket configuration and a per-candidate timeout.
     *
     * Equivalent to `connect_to_for(host, port, timeout, {}, {})`. See the
     * five-argument overload for the full semantics.
     *
     * @warning This constructor performs a blocking DNS resolution and TCP
     *          connect, and throws `std::system_error` on resolution failure or
     *          a transient network failure. For a result-based connect, use the
     *          `connect_to_for` factory instead.
     *
     * @tparam Rep    Duration representation.
     * @tparam Period Duration period.
     * @param  host    Host name or numeric address.
     * @param  port    Port number in host byte order.
     * @param  timeout Per-attempt timeout. Sub-millisecond resolutions are rounded up. A zero or
     *                 negative timeout does not wait. A timeout of `portMAX_DELAY - 1` ticks or
     *                 longer has no limit.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on resolution failure or if every candidate fails to connect.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] explicit stream_socket(
        std::string_view host,
        port_number port,
        const std::chrono::duration<Rep, Period>& timeout
    );

    /**
     * @brief Resolves @p host : @p port and connects to the first reachable endpoint,
     *        bounding each per-candidate attempt by @p timeout.
     *
     * The timeout is applied **per candidate**, not as a total deadline. The total
     * time can reach `N × timeout` if the attempt to every candidate runs until the
     * timeout expires.
     *
     * @warning This constructor performs a blocking DNS resolution and TCP
     *          connect, and throws `std::system_error` on resolution failure or
     *          a transient network failure.
     *
     * @tparam Rep    Duration representation.
     * @tparam Period Duration period.
     * @param  host    Host name or numeric address.
     * @param  port    Port number in host byte order.
     * @param  timeout Per-attempt timeout. Sub-millisecond resolutions are rounded up. A zero or
     *                 negative timeout does not wait. A timeout of `portMAX_DELAY - 1` ticks or
     *                 longer has no limit.
     * @param  cfg     Socket configuration (`cfg.family` is overridden per candidate).
     * @param  opts    Resolver options.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on resolution failure or if every candidate fails to connect.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] explicit stream_socket(
        std::string_view host,
        port_number port,
        const std::chrono::duration<Rep, Period>& timeout,
        const config& cfg,
        const resolver_options& opts = {}
    )
        : stream_socket(idfxx::unwrap(connect_to_for(host, port, timeout, cfg, opts))) {}
#endif

    /**
     * @brief Resolves @p host : @p port and connects to the first reachable endpoint,
     *        using default socket configuration and a per-candidate timeout.
     *
     * Equivalent to `connect_to_for(host, port, timeout, {}, {})`. See the five-argument
     * overload for the full semantics.
     *
     * @tparam Rep    Duration representation.
     * @tparam Period Duration period.
     * @param  host    Host name or numeric address.
     * @param  port    Port number in host byte order.
     * @param  timeout Per-attempt timeout. Sub-millisecond resolutions are rounded up. A zero or
     *                 negative timeout does not wait. A timeout of `portMAX_DELAY - 1` ticks or
     *                 longer has no limit.
     * @return The connected socket, or an error such as `errc::timed_out`.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] static result<stream_socket> connect_to_for(
        std::string_view host,
        port_number port,
        const std::chrono::duration<Rep, Period>& timeout
    );

    /**
     * @brief Resolves @p host : @p port and connects to the first reachable endpoint,
     *        bounding each per-candidate attempt by @p timeout.
     *
     * The timeout is applied **per candidate**, not as a total deadline. The total
     * time can reach `N × timeout` if the attempt to every candidate runs until the
     * timeout expires. If every candidate fails (with `errc::timed_out` or otherwise),
     * the last error is returned.
     *
     * @tparam Rep    Duration representation.
     * @tparam Period Duration period.
     * @param  host    Host name or numeric address.
     * @param  port    Port number in host byte order.
     * @param  timeout Per-attempt timeout. Sub-millisecond resolutions are rounded up. A zero or
     *                 negative timeout does not wait. A timeout of `portMAX_DELAY - 1` ticks or
     *                 longer has no limit.
     * @param  cfg     Socket configuration (`cfg.family` is overridden per candidate).
     * @param  opts    Resolver options.
     * @return The connected socket, or an error such as `errc::timed_out`.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] static result<stream_socket> connect_to_for(
        std::string_view host,
        port_number port,
        const std::chrono::duration<Rep, Period>& timeout,
        const config& cfg,
        const resolver_options& opts = {}
    ) {
        return _connect_to_for(
            host, port, idfxx::chrono::detail::timeout_milliseconds(timeout), cfg, opts
        );
    }

    // ----- connect / disconnect -----

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Connects the socket with a bounded timeout.
     *
     * @param peer    Remote endpoint to connect to.
     * @param timeout Maximum time to wait for the handshake. Sub-millisecond resolutions are
     *                rounded up. A zero or negative timeout does not wait. A timeout of
     *                `portMAX_DELAY - 1` ticks or longer has no limit.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error if the timeout expires or on other failure.
     */
    template<typename Rep, typename Period>
    void connect_for(const endpoint& peer, const std::chrono::duration<Rep, Period>& timeout) {
        idfxx::unwrap(_try_connect_for(peer, idfxx::chrono::detail::timeout_milliseconds(timeout)));
    }
#endif

    /**
     * @brief Connects the socket with a bounded timeout.
     *
     * Returns once the connection is established, the timeout elapses, or
     * the connection attempt fails.
     *
     * @param peer    Remote endpoint to connect to.
     * @param timeout Maximum time to wait for the handshake. Sub-millisecond resolutions are
     *                rounded up. A zero or negative timeout does not wait. A timeout of
     *                `portMAX_DELAY - 1` ticks or longer has no limit.
     * @return Success, or an error such as `errc::timed_out`.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void>
    try_connect_for(const endpoint& peer, const std::chrono::duration<Rep, Period>& timeout) {
        return _try_connect_for(peer, idfxx::chrono::detail::timeout_milliseconds(timeout));
    }

    // ----- send -----

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sends bytes on the connected socket.
     *
     * May send fewer bytes than requested. See `send_all` for a helper that
     * retries until the whole buffer is sent.
     *
     * @param buf Data to send.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure, including `errc::timed_out` when the
     *         send timeout set by `set_send_timeout` expires before any byte is
     *         sent and `errc::operation_would_block` when a non-blocking socket has
     *         no buffer space.
     *
     * @return Number of bytes sent.
     */
    [[nodiscard]] size_t send(byte_view buf) { return idfxx::unwrap(try_send(buf)); }
#endif

    /**
     * @brief Sends bytes on the connected socket.
     *
     * May send fewer bytes than requested. See `try_send_all` for a helper that
     * retries until the whole buffer is sent.
     *
     * @param buf Data to send.
     * @return Number of bytes sent, or an error.
     * @retval errc::timed_out The send timeout set by `set_send_timeout` expired
     *         before any byte was sent.
     * @retval errc::operation_would_block The socket is non-blocking and has no
     *         buffer space.
     */
    [[nodiscard]] result<size_t> try_send(byte_view buf);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sends a string view on the connected socket.
     *
     * @param buf Data to send.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure, including `errc::timed_out` when the
     *         send timeout set by `set_send_timeout` expires before any byte is
     *         sent and `errc::operation_would_block` when a non-blocking socket has
     *         no buffer space.
     *
     * @return Number of bytes sent.
     */
    [[nodiscard]] size_t send(std::string_view buf) { return idfxx::unwrap(try_send(buf)); }
#endif

    /**
     * @brief Sends a string view on the connected socket.
     *
     * @param buf Data to send.
     * @return Number of bytes sent, or an error.
     * @retval errc::timed_out The send timeout set by `set_send_timeout` expired
     *         before any byte was sent.
     * @retval errc::operation_would_block The socket is non-blocking and has no
     *         buffer space.
     */
    [[nodiscard]] result<size_t> try_send(std::string_view buf);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sends @p buf in full, retrying on partial sends.
     *
     * On failure, including a send timeout, an unspecified prefix of @p buf may
     * already have been sent.
     *
     * @param buf Data to send.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure, including `errc::timed_out` when the
     *         send timeout set by `set_send_timeout` expires and
     *         `errc::operation_would_block` when a non-blocking socket runs out
     *         of buffer space.
     */
    void send_all(byte_view buf) { idfxx::unwrap(try_send_all(buf)); }
#endif

    /**
     * @brief Sends @p buf in full, retrying on partial sends.
     *
     * On failure, including a send timeout, an unspecified prefix of @p buf may
     * already have been sent.
     *
     * @param buf Data to send.
     * @return Success, or an error.
     * @retval errc::timed_out The send timeout set by `set_send_timeout` expired.
     * @retval errc::operation_would_block The socket is non-blocking and ran out
     *         of buffer space.
     */
    [[nodiscard]] result<void> try_send_all(byte_view buf);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sends a string view in full, retrying on partial sends.
     *
     * On failure, including a send timeout, an unspecified prefix of @p buf may
     * already have been sent.
     *
     * @param buf Data to send.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure, including `errc::timed_out` when the
     *         send timeout set by `set_send_timeout` expires and
     *         `errc::operation_would_block` when a non-blocking socket runs out
     *         of buffer space.
     */
    void send_all(std::string_view buf) { idfxx::unwrap(try_send_all(buf)); }
#endif

    /**
     * @brief Sends a string view in full, retrying on partial sends.
     *
     * On failure, including a send timeout, an unspecified prefix of @p buf may
     * already have been sent.
     *
     * @param buf Data to send.
     * @return Success, or an error.
     * @retval errc::timed_out The send timeout set by `set_send_timeout` expired.
     * @retval errc::operation_would_block The socket is non-blocking and ran out
     *         of buffer space.
     */
    [[nodiscard]] result<void> try_send_all(std::string_view buf);

    // ----- receive -----

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Receives data into the given buffer.
     *
     * Blocks until data is available, the peer closes the connection, or the
     * receive timeout set by `set_recv_timeout` expires. In non-blocking mode
     * the call returns immediately when no data is available.
     *
     * For an empty @p buf, the call returns an empty view at once without
     * receiving anything. Such a call cannot detect that the peer closed the
     * connection. Pass a non-empty buffer to detect it.
     *
     * @param buf Buffer to receive into.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure, including `errc::timed_out` when
     *         the receive timeout expires and `errc::operation_would_block` when
     *         a non-blocking socket has no data available.
     *
     * @return View of the bytes received, at the start of @p buf. For a
     *         non-empty @p buf, an empty view indicates the peer closed the
     *         connection.
     */
    [[nodiscard]] byte_span recv(byte_span buf) { return idfxx::unwrap(try_recv(buf)); }
#endif

    /**
     * @brief Receives data into the given buffer.
     *
     * Blocks until data is available, the peer closes the connection, or the
     * receive timeout set by `set_recv_timeout` expires. In non-blocking mode
     * the call returns immediately when no data is available.
     *
     * For an empty @p buf, the call returns an empty view at once without
     * receiving anything. Such a call cannot detect that the peer closed the
     * connection. Pass a non-empty buffer to detect it.
     *
     * @param buf Buffer to receive into.
     * @return View of the bytes received, at the start of @p buf, or an error.
     *         For a non-empty @p buf, an empty view indicates the peer closed the
     *         connection.
     * @retval errc::timed_out The receive timeout expired before any data arrived.
     * @retval errc::operation_would_block The socket is non-blocking and no data
     *         is available.
     */
    [[nodiscard]] result<byte_span> try_recv(byte_span buf);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Receives until @p buf is filled, treating premature close as an error.
     *
     * On failure, including a receive timeout or the peer closing early, an
     * unspecified number of bytes have already been consumed from the stream.
     * Because of this, the position in the stream is no longer known. The contents
     * of @p buf are unspecified.
     *
     * @param buf Buffer to fill exactly.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure, including `errc::unexpected_eof` if the
     *         peer closes before @p buf is filled, `errc::timed_out` when the
     *         receive timeout set by `set_recv_timeout` expires, and
     *         `errc::operation_would_block` when a non-blocking socket runs out of
     *         data.
     */
    void recv_exact(byte_span buf) { idfxx::unwrap(try_recv_exact(buf)); }
#endif

    /**
     * @brief Receives until @p buf is filled, treating premature close as an error.
     *
     * On failure, including a receive timeout or the peer closing early, an
     * unspecified number of bytes have already been consumed from the stream.
     * Because of this, the position in the stream is no longer known. The contents
     * of @p buf are unspecified.
     *
     * @param buf Buffer to fill exactly.
     * @return Success, or an error.
     * @retval errc::unexpected_eof The peer closed before @p buf was fully received.
     * @retval errc::timed_out The receive timeout set by `set_recv_timeout` expired.
     * @retval errc::operation_would_block The socket is non-blocking and ran out of
     *         data.
     */
    [[nodiscard]] result<void> try_recv_exact(byte_span buf);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Reads received bytes into a byte buffer.
     *
     * Receives up to `buf.size()` bytes, as `recv` does, and returns how
     * many were received. A return of 0 for a non-empty @p buf means the peer
     * has closed the connection. For an empty @p buf, the call returns 0 without
     * waiting for data. Fewer bytes than requested may be returned before the end
     * of the stream. Once 0 has been returned, further reads also return 0. This
     * method and @ref try_read make the socket usable as an `idfxx::byte_source`.
     *
     * @param buf Buffer to read into.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure, including a receive timeout.
     *
     * @return Number of bytes received, or 0 if the peer has closed the connection.
     *
     * @see recv
     */
    [[nodiscard]] size_t read(byte_span buf) { return idfxx::unwrap(try_read(buf)); }
#endif

    /**
     * @brief Reads received bytes into a byte buffer.
     *
     * Receives up to `buf.size()` bytes, as `try_recv` does, and returns
     * how many were received. A return of 0 for a non-empty @p buf means the
     * peer has closed the connection. For an empty @p buf, the call returns 0
     * without waiting for data. Fewer bytes than requested may be returned before
     * the end of the stream. Once 0 has been returned, further reads also return
     * 0. This method makes the socket usable as an `idfxx::byte_source`.
     *
     * @param buf Buffer to read into.
     * @return Number of bytes received (0 if the peer has closed the
     *         connection), or an error. The errors are the same as those of
     *         `try_recv`, including the error when a receive timeout expires.
     *
     * @see try_recv
     */
    [[nodiscard]] result<size_t> try_read(byte_span buf);

    // ----- shutdown -----

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Shuts down both directions on the socket.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure.
     */
    void shutdown() { idfxx::unwrap(try_shutdown()); }
#endif

    /**
     * @brief Shuts down both directions on the socket.
     *
     * @return Success, or an error.
     */
    result<void> try_shutdown();

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Shuts down one direction on the socket (half-close).
     *
     * The two directions are independent:
     * - After `shutdown(direction::send)`, the peer sees end-of-stream. Local
     *   `recv` continues to return any data that the peer sends until the peer
     *   closes. The connection then ends, and the endpoints of the socket are no
     *   longer available. The socket does not report later errors in the delivery
     *   of sent data. If the receive queue has no space for the last data, that
     *   data can be lost. `recv` then returns an error after the data in the
     *   queue. A linger time (`SO_LINGER`) that is set through
     *   `idf_handle()` has no effect after that.
     * - After `shutdown(direction::receive)`, further local reads return
     *   end-of-stream. Sends still succeed. If the peer sends more data, the
     *   connection is reset. If received data was not read, a later close or
     *   shutdown also resets the connection.
     *
     * @param dir Direction to shut down.
     *
     * @note Only available when `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled.
     * @throws std::system_error on failure.
     */
    void shutdown(direction dir) { idfxx::unwrap(try_shutdown(dir)); }
#endif

    /**
     * @brief Shuts down one direction on the socket (half-close).
     *
     * The two directions are independent:
     * - After `shutdown(direction::send)`, the peer sees end-of-stream. Local
     *   `recv` continues to return any data that the peer sends until the peer
     *   closes. The connection then ends, and the endpoints of the socket are no
     *   longer available. The socket does not report later errors in the delivery
     *   of sent data. If the receive queue has no space for the last data, that
     *   data can be lost. `recv` then returns an error after the data in the
     *   queue. A linger time (`SO_LINGER`) that is set through
     *   `idf_handle()` has no effect after that.
     * - After `shutdown(direction::receive)`, further local reads return
     *   end-of-stream. Sends still succeed. If the peer sends more data, the
     *   connection is reset. If received data was not read, a later close or
     *   shutdown also resets the connection.
     *
     * @param dir Direction to shut down.
     * @return Success, or an error.
     */
    result<void> try_shutdown(direction dir);

    // ----- TCP-only options (setters) -----

    /**
     * @brief Toggles whether Nagle's algorithm is disabled. When @p on is true, small
     *        writes are sent immediately rather than being coalesced. Equivalent to the
     *        POSIX `TCP_NODELAY` socket option.
     *
     * @param on Whether to disable Nagle's algorithm.
     */
    void set_no_delay(bool on) noexcept;

    /**
     * @brief Toggles TCP keep-alive. Keep-alive sends periodic probes on idle
     *        connections to detect dead peers. Equivalent to the POSIX `SO_KEEPALIVE`
     *        socket option.
     *
     * @param on Whether to enable keep-alive.
     */
    void set_keep_alive(bool on) noexcept;

    /**
     * @brief Sets the time the connection must be idle before keep-alive probes start. Equivalent
     *        to the POSIX `TCP_KEEPIDLE` option. Sub-second resolutions are rounded up. A negative
     *        time is set as 0. The idle time plus the count times the interval is limited to
     *        `UINT32_MAX` milliseconds (about 49.7 days). The idle time is shortened so that the
     *        combination with the current interval and count fits. When the count is 0, the
     *        combination uses a count of 1, so that a later count of 1 still fits.
     *
     * @param t Idle time.
     */
    template<typename Rep, typename Period>
    void set_keep_idle(const std::chrono::duration<Rep, Period>& t) noexcept {
        _set_keep_idle(idfxx::chrono::detail::saturating_ceil<std::chrono::seconds>(t));
    }

    /**
     * @brief Sets the interval between successive keep-alive probes. Equivalent to the POSIX
     *        `TCP_KEEPINTVL` option. Sub-second resolutions are rounded up. A negative time is set
     *        as 0. The idle time plus the count times the interval is limited to `UINT32_MAX`
     *        milliseconds (about 49.7 days). The interval is shortened so that the combination with
     *        the current idle time and count fits. When the count is 0, the combination uses a
     *        count of 1, so that a later count of 1 still fits.
     *
     * @param t Interval between probes.
     */
    template<typename Rep, typename Period>
    void set_keep_interval(const std::chrono::duration<Rep, Period>& t) noexcept {
        _set_keep_interval(idfxx::chrono::detail::saturating_ceil<std::chrono::seconds>(t));
    }

    /**
     * @brief Sets the maximum number of unacknowledged keep-alive probes before the connection is
     *        dropped. Equivalent to the POSIX `TCP_KEEPCNT` option. The idle time plus the count
     *        times the interval is limited to `UINT32_MAX` milliseconds (about 49.7 days). The
     *        count is reduced so that the combination with the current idle time and interval fits.
     *        A count of 1 or more is not reduced below 1.
     *
     * @param count Maximum probe count.
     */
    void set_keep_count(uint32_t count) noexcept;

    // ----- TCP-only options (getters) -----

    /**
     * @brief Returns whether Nagle's algorithm is currently disabled on this socket.
     *        Reads back the POSIX `TCP_NODELAY` option.
     */
    [[nodiscard]] bool get_no_delay() const noexcept;

    /**
     * @brief Returns whether TCP keep-alive is currently enabled on this socket.
     *        Reads back the POSIX `SO_KEEPALIVE` option.
     */
    [[nodiscard]] bool get_keep_alive() const noexcept;

private:
    friend class listener;

    stream_socket(int fd, address_family fam) noexcept
        : ip_io_socket_base(fd, fam) {}

    [[nodiscard]] result<void>
    _try_connect_for(const endpoint& peer, std::chrono::milliseconds timeout);
    [[nodiscard]] static result<stream_socket>
    _make_and_connect_for(const endpoint& ep, const config& cfg, std::chrono::milliseconds timeout);
    [[nodiscard]] static result<stream_socket> _connect_to_for(
        std::string_view host,
        port_number port,
        std::chrono::milliseconds timeout,
        const config& cfg,
        const resolver_options& opts
    );
    void _set_keep_idle(std::chrono::seconds s) noexcept;
    void _set_keep_interval(std::chrono::seconds s) noexcept;

    // Runs op, which shuts down the receive side or both sides.
    template<typename F>
    result<void> _end_receive(F op);

    // The end of the stream was reached, or the receive side was shut down. Further reads return
    // the end of the stream. lwIP returns an error for them.
    bool _eof = false;

    // The send side was shut down. A connection that ended after that is not an error for a close
    // or another shutdown.
    bool _send_shut = false;
};

/** @cond INTERNAL */
static_assert(idfxx::byte_source<stream_socket>);
/** @endcond */

// Out-of-line definitions for the bare timed `connect_to_for` overload and the
// throwing ctor that delegates to it. These cannot be defined inside the class
// body because they need to value-initialize `config{}`, and the nested `config`
// class's default member initializers are not visible inside the enclosing class
// until its definition is complete.

template<typename Rep, typename Period>
result<stream_socket> stream_socket::connect_to_for(
    std::string_view host,
    port_number port,
    const std::chrono::duration<Rep, Period>& timeout
) {
    return connect_to_for(host, port, timeout, config{}, {});
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
template<typename Rep, typename Period>
stream_socket::stream_socket(
    std::string_view host,
    port_number port,
    const std::chrono::duration<Rep, Period>& timeout
)
    : stream_socket(idfxx::unwrap(connect_to_for(host, port, timeout))) {}
#endif

} // namespace idfxx::net

/** @} */ // end of idfxx_net_stream_socket

// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/http/ssl_server>
 * @file ssl_server.hpp
 * @brief HTTPS server class with TLS support.
 *
 * @defgroup idfxx_https_server HTTPS Server Component
 * @brief Type-safe HTTPS server for ESP32 with TLS support.
 *
 * Provides an @ref idfxx::http::ssl_server class that extends
 * @ref idfxx::http::server with TLS encryption. All handler registration,
 * request handling, and WebSocket APIs are inherited from the base class.
 *
 * Functions accepting @c server& work with both HTTP and HTTPS servers
 * (polymorphism), while functions requiring @c ssl_server& enforce HTTPS
 * at the type level.
 *
 * Depends on @ref idfxx_core for error handling and @ref idfxx_http_server for
 * the server type.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/cpu>
#include <idfxx/error>
#include <idfxx/http/server>

#include <chrono>
#include <cstdint>
#include <esp_idf_version.h>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace idfxx::http {

/**
 * @headerfile <idfxx/http/ssl_server>
 * @brief HTTPS server with TLS support.
 *
 * Extends @ref server with TLS encryption. Inherits all handler registration,
 * request/response, WebSocket, and session management APIs.
 *
 * Functions taking @c server& accept both HTTP and HTTPS servers, while
 * functions requiring @c ssl_server& enforce that only HTTPS servers are used.
 *
 * Certificate data (PEM strings) is read during server creation. ESP-IDF
 * copies all certificate buffers internally, so the strings do not need to
 * outlive the call.
 */
class ssl_server : public server {
public:
    /**
     * @headerfile <idfxx/http/ssl_server>
     * @brief HTTPS server configuration.
     *
     * Contains all HTTP server settings (with HTTPS-appropriate defaults) plus
     * TLS certificate and key fields.
     *
     * @note The HTTP server fields are intentionally duplicated from server::config
     *       rather than inherited, to preserve C++20 designated initializer support.
     *       If adding or modifying common fields, mirror the changes in server::config.
     */
    struct config {
        // Task
        /// Priority of the server task
        task_priority priority = 5;
        /// Stack size for the server task (10KB)
        size_t stack_size = 10240;
        /// Core pin (nullopt = any core)
        std::optional<core_id> core_affinity = std::nullopt;

        // Network
        /// HTTPS listening port
        uint16_t server_port = 443;
        /// Control port for server commands
        uint16_t ctrl_port = 32769;
        /// Maximum backlog connections
        uint16_t backlog_conn = 5;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
        /**
         * @brief Network interface to accept connections on (nullopt = all interfaces).
         *
         * Identified by its lwIP interface name (e.g. `"st1"`, as returned by
         * `esp_netif_get_netif_impl_name()`). Equivalent to the POSIX
         * `SO_BINDTODEVICE` option on the listening socket: only connections
         * arriving through that interface are accepted. The interface must exist
         * when the server starts. Otherwise, starting fails. An empty name has the
         * same effect as std::nullopt. Names of `IFNAMSIZ` (6) or more characters
         * are rejected with idfxx::errc::invalid_arg.
         *
         * @note Only available from ESP-IDF 6.1.
         */
        std::optional<std::string_view> bind_to_device = std::nullopt;
#endif

        // Limits
        /// Maximum concurrent client connections
        uint16_t max_open_sockets = 4;
        /// Maximum registered URI handlers
        uint16_t max_uri_handlers = 8;
        /// Maximum additional response headers
        uint16_t max_resp_headers = 8;
        /**
         * @brief Maximum request header length, in bytes.
         *
         * Defaults to the project's CONFIG_HTTPD_MAX_REQ_HDR_LEN setting. Zero is
         * rejected with idfxx::errc::invalid_arg.
         */
        size_t max_req_hdr_len = CONFIG_HTTPD_MAX_REQ_HDR_LEN;
        /**
         * @brief Maximum URI length, in bytes.
         *
         * Defaults to the project's CONFIG_HTTPD_MAX_URI_LEN setting. Zero is
         * rejected with idfxx::errc::invalid_arg.
         */
        size_t max_uri_len = CONFIG_HTTPD_MAX_URI_LEN;
        /**
         * @brief Largest request body that request::read_body() reads, in bytes.
         *
         * The client chooses the size of a body, and request::read_body() holds the whole body
         * in memory. If more bytes are left to read, request::read_body() fails with
         * idfxx::errc::invalid_size. If the handler returns or throws that error, the server
         * responds with status_code::content_too_large. The limit does not apply to
         * request::read(), with which a handler can read a body of any size in parts. A value of
         * zero rejects every body that is not empty.
         */
        size_t max_body_size = 16 * 1024;

        // Timeouts
        /**
         * @brief Receive timeout, or std::nullopt for no limit.
         *
         * A value of zero or less is rejected with idfxx::errc::invalid_arg. Values larger than
         * 65535 seconds are clamped to 65535 seconds.
         */
        std::optional<std::chrono::seconds> recv_wait_timeout = std::chrono::seconds{5};
        /**
         * @brief Send timeout, or std::nullopt for no limit.
         *
         * A value of zero or less is rejected with idfxx::errc::invalid_arg. Values larger than
         * 65535 seconds are clamped to 65535 seconds.
         */
        std::optional<std::chrono::seconds> send_wait_timeout = std::chrono::seconds{5};

        // LRU
        /// Purge least-recently-used connections when full
        bool lru_purge = true;

        // SO_LINGER
#ifdef CONFIG_LWIP_SO_LINGER
        /**
         * @brief Time to wait for the client to acknowledge all data when the server closes a
         * connection, or std::nullopt to close without waiting.
         *
         * With std::nullopt, data that is not acknowledged yet is still sent after the close. With
         * zero, the server discards the data and resets the connection.
         *
         * With a longer time, the server waits in its own task until the client has acknowledged
         * the data or the time has elapsed. The server does not handle other requests during this
         * time. If the time elapses, the server resets the connection.
         *
         * A negative value is rejected with idfxx::errc::invalid_arg. A value longer than 32767
         * seconds (about 9.1 hours) is shortened to 32767 seconds.
         *
         * @warning Because of a bug in ESP-IDF, the server can wait forever if the time is greater
         * than zero and the client closes its side of the connection first. The server then stops
         * answering all requests. See https://github.com/espressif/esp-lwip/issues/84.
         *
         * @note Only available when `CONFIG_LWIP_SO_LINGER` is enabled. It is disabled by default.
         */
        std::optional<std::chrono::seconds> linger_timeout = std::nullopt;
#endif

        // Keep-alive
        /// Enable TCP keep-alive
        bool keep_alive = false;
        /**
         * @brief Keep-alive idle time before the first probe, or std::nullopt to let the driver
         * choose.
         *
         * A value of zero or less is rejected with idfxx::errc::invalid_arg. The idle time plus the
         * count times the interval is limited to `UINT32_MAX` milliseconds (about 49.7 days). A
         * longer combination is shortened. The idle time is kept. The count is reduced first, then
         * the interval. For a setting that is std::nullopt, the combination uses the driver's
         * value, which can also be reduced.
         */
        std::optional<std::chrono::seconds> keep_alive_idle = std::nullopt;
        /**
         * @brief Keep-alive probe interval, or std::nullopt to let the driver choose.
         *
         * A value of zero or less is rejected with idfxx::errc::invalid_arg. The idle time plus the
         * count times the interval is limited to `UINT32_MAX` milliseconds (about 49.7 days). A
         * longer combination is shortened. The idle time is kept. The count is reduced first, then
         * the interval. For a setting that is std::nullopt, the combination uses the driver's
         * value, which can also be reduced.
         */
        std::optional<std::chrono::seconds> keep_alive_interval = std::nullopt;
        /**
         * @brief Keep-alive probe count, or std::nullopt to let the driver choose.
         *
         * A value of zero is rejected with idfxx::errc::invalid_arg. The idle time plus the count
         * times the interval is limited to `UINT32_MAX` milliseconds (about 49.7 days). A longer
         * combination is shortened. The idle time is kept. The count is reduced first, then the
         * interval. For a setting that is std::nullopt, the combination uses the driver's value,
         * which can also be reduced.
         */
        std::optional<uint32_t> keep_alive_count = std::nullopt;

        // URI matching
        /// @brief Enable wildcard URI matching.
        ///
        /// When enabled, a route can end with one of these:
        /// - `*` matches any trailing characters. `/items/*` matches `/items/` and
        ///   `/items/a/b`.
        /// - `?` makes the character before it optional. `/items/?` matches `/items`
        ///   and `/items/`.
        /// - `?*` (or `*?`) combines both. `/items/?*` matches `/items`, `/items/` and
        ///   `/items/a/b`.
        ///
        /// Routes match against request::path(), which does not include the query
        /// string. request::wildcard() returns the part of the path that the `*`
        /// matched. When disabled, `*` and `?` in a route are ordinary characters.
        bool wildcard_uri_match = false;

        // Session callbacks
        /**
         * @brief Called when a new session is opened. Return an error to reject.
         *
         * The callback runs after the session's TLS handshake has completed.
         * Throwing an exception has the same effect as returning an error.
         */
        std::move_only_function<result<void>(int) const> on_session_open = {};
        /**
         * @brief Called when a session is closed.
         *
         * Also called for a session rejected by on_session_open, and for a session whose TLS
         * handshake failed. In the second case, on_session_open was never called.
         * The server closes the session's socket after this callback returns. The callback must not
         * close it. An exception thrown from this callback is logged and otherwise ignored.
         */
        std::move_only_function<void(int) const> on_session_close = {};

        // TLS configuration
        /// Server certificate (PEM format)
        std::string server_cert = {};
        /// Server private key (PEM format)
        std::string private_key = {};
        /// CA cert for client verification (optional, PEM format)
        std::string client_ca_cert = {};
        /// Use ECDSA peripheral for key operations
        bool use_ecdsa_peripheral = false;
        /// eFuse block number for ECDSA key
        uint8_t ecdsa_key_efuse_blk = 0;
        /// Enable TLS session tickets
        bool session_tickets = false;
        /**
         * @brief TLS handshake timeout, or std::nullopt to let the driver choose.
         *
         * A value of zero or less is rejected with idfxx::errc::invalid_arg.
         */
        std::optional<std::chrono::milliseconds> handshake_timeout = std::nullopt;
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates and starts an HTTPS server.
     *
     * @code
     * idfxx::http::ssl_server srv({
     *     .server_port = 443,
     *     .server_cert = server_cert_pem,
     *     .private_key = server_key_pem,
     * });
     *
     * srv.on_get("/api/status", [](idfxx::http::request& req) -> idfxx::result<void> {
     *     req.set_content_type("application/json");
     *     req.send(R"({"status": "ok"})");
     *     return {};
     * });
     * @endcode
     *
     * @param cfg Server configuration including TLS certificates.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit ssl_server(config cfg);
#endif

    /**
     * @brief Creates and starts an HTTPS server.
     *
     * @param cfg Server configuration including TLS certificates.
     * @return The new HTTPS server, or an error.
     * @retval idfxx::errc::invalid_arg A configuration field holds an out-of-range value.
     * @retval idfxx::errc::fail The server task cannot take a request, for example because its
     *         control queue is full.
     */
    [[nodiscard]] static result<ssl_server> make(config cfg);

    /**
     * @brief Stops the server and releases all resources.
     *
     * Waits for running URI handlers, error handlers and session callbacks to return before
     * releasing them, so they never run against a destroyed server.
     *
     * @warning Must not be called from within one of this server's handlers or callbacks: the
     *   server cannot stop while that call is in progress, so it deadlocks.
     * @note If the server cannot be stopped, it retries briefly and then aborts, since releasing
     *   resources the server is still using would be unsafe.
     */
    ~ssl_server() override = default;

    ssl_server(const ssl_server&) = delete;
    ssl_server& operator=(const ssl_server&) = delete;

    /**
     * @brief Move constructor. Transfers server ownership.
     *
     * The server keeps handling requests during the move.
     *
     * @param other The server to take ownership from.
     */
    ssl_server(ssl_server&& other) noexcept = default;

    /**
     * @brief Move assignment. Transfers server ownership.
     *
     * If this object holds a running server, that server is stopped first, exactly as by the
     * destructor. Running handlers and session callbacks are waited for. The program aborts if
     * the server cannot be stopped. The server that other holds keeps handling requests during
     * the move.
     *
     * @warning Must not be called on a server from within one of that server's own handlers or
     *   callbacks: the server cannot stop while that call is in progress, so it deadlocks.
     *
     * @param other The server to take ownership from.
     * @return A reference to this server.
     */
    ssl_server& operator=(ssl_server&& other) noexcept = default;

private:
    /** @cond INTERNAL */
    ssl_server(httpd_handle_t handle, std::unique_ptr<server_ctx> ctx);

    static esp_err_t _ssl_session_open_trampoline(httpd_handle_t hd, int sockfd);
    /** @endcond */
};

} // namespace idfxx::http

/** @} */ // end of idfxx_https_server

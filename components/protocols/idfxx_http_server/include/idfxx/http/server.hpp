// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/http/server>
 * @file server.hpp
 * @brief HTTP server class.
 *
 * @defgroup idfxx_http_server HTTP Server Component
 * @brief Type-safe HTTP server for ESP32.
 *
 * Provides URI handler registration with C++ callable handlers, server-wide
 * error handlers, RAII lifecycle management, request/response handling, and
 * optional WebSocket support.
 *
 * Depends on @ref idfxx_core for error handling.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/byte_source>
#include <idfxx/byte_view>
#include <idfxx/cpu>
#include <idfxx/error>
#include <idfxx/http/types>

#include <array>
#include <chrono>
#include <cstdint>
#include <esp_idf_version.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

typedef void* httpd_handle_t;
struct httpd_config;
struct httpd_req;
typedef struct httpd_req httpd_req_t;
typedef int esp_err_t;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
struct ifreq;
#endif

namespace idfxx::http {

class server;

/**
 * @headerfile <idfxx/http/server>
 * @brief An HTTP error status that the server can pass to an error handler.
 *
 * Holds one of the status codes that server::on_error() can register a handler
 * for and request::handle_error() can respond with: bad_request, unauthorized,
 * forbidden, not_found, method_not_allowed, request_timeout, length_required,
 * content_too_large, uri_too_long, request_header_fields_too_large,
 * internal_server_error, not_implemented and http_version_not_supported.
 *
 * A constant status_code converts implicitly, and is checked at compile time:
 * any other code fails to compile. A status code known only at run time is
 * checked with make().
 *
 * @code
 * using idfxx::http::status_code;
 *
 * srv.on_error(status_code::not_found, handler);   // compiles
 * // srv.on_error(status_code::ok, handler);       // does not compile
 *
 * status_code code = lookup_status();               // known only at run time
 * if (auto status = idfxx::http::error_status::make(code)) {
 *     srv.on_error(*status, handler);
 * }
 * @endcode
 */
class error_status {
public:
    /**
     * @brief Creates an error status from a constant status code.
     *
     * Evaluated at compile time. A status code that the server cannot pass to
     * an error handler fails to compile. Use make() for a status code known
     * only at run time.
     *
     * @param code The status code.
     */
    consteval error_status(status_code code)
        : _code(code) {
        if (!_is_error_status(code)) {
            _not_an_error_status();
        }
    }

    /**
     * @brief Creates an error status from a status code known at run time.
     *
     * @param code The status code.
     * @return The error status, or an error.
     * @retval idfxx::errc::invalid_arg The server cannot pass @p code to an
     *         error handler.
     */
    [[nodiscard]] static constexpr result<error_status> make(status_code code) noexcept {
        if (!_is_error_status(code)) {
            return idfxx::error(idfxx::errc::invalid_arg);
        }
        return error_status{code, checked{}};
    }

    /**
     * @brief Returns the status code.
     * @return The status code.
     */
    [[nodiscard]] constexpr status_code code() const noexcept { return _code; }

    /**
     * @brief Compares two error statuses for equality.
     * @return True if both hold the same status code.
     */
    [[nodiscard]] constexpr bool operator==(const error_status&) const noexcept = default;

private:
    struct checked {};

    constexpr error_status(status_code code, checked) noexcept
        : _code(code) {}

    // The single list of status codes that the server can pass to an error handler
    [[nodiscard]] static constexpr bool _is_error_status(status_code code) noexcept {
        switch (code) {
        case status_code::bad_request:
        case status_code::unauthorized:
        case status_code::forbidden:
        case status_code::not_found:
        case status_code::method_not_allowed:
        case status_code::request_timeout:
        case status_code::length_required:
        case status_code::content_too_large:
        case status_code::uri_too_long:
        case status_code::request_header_fields_too_large:
        case status_code::internal_server_error:
        case status_code::not_implemented:
        case status_code::http_version_not_supported:
            return true;
        default:
            return false;
        }
    }

    // Deliberately not constexpr. A call to it in the consteval constructor
    // makes a status code that is not an error status a compile error.
    static void _not_an_error_status();

    status_code _code;
};

/** @cond INTERNAL */
namespace detail {

// The shape of a route that ends with a wildcard, as httpd_uri_match_wildcard() reads it.
struct wildcard_shape {
    size_t prefix;      // length of the part of the route that a path must match exactly
    bool optional_char; // the character after that part is optional ("?*" or "*?")
};

} // namespace detail
/** @endcond */

/**
 * @headerfile <idfxx/http/server>
 * @brief Non-owning view of an HTTP request.
 *
 * Constructed on the stack within the C-to-C++ trampoline and passed by
 * reference to handlers. Provides methods for reading request data
 * (headers, query parameters, body) and sending responses.
 *
 * This class must not outlive the handler invocation. It is non-copyable
 * and non-movable to prevent accidental use of the request after the handler
 * returns.
 */
class request {
public:
    request(const request&) = delete;
    request& operator=(const request&) = delete;
    request(request&&) = delete;
    request& operator=(request&&) = delete;

    // =========================================================================
    // Request Properties
    // =========================================================================

    /**
     * @brief Returns the HTTP method of this request.
     * @return The request method.
     */
    [[nodiscard]] enum method method() const;

    /**
     * @brief Returns the URI of this request.
     * @return The request URI string.
     */
    [[nodiscard]] std::string_view uri() const;

    /**
     * @brief Returns the path of the request URI.
     *
     * The server matches routes against the path. The path does not include
     * the query string, and it is not percent-decoded. When the server calls a
     * WebSocket handler for a frame, the request URI is empty, so the path is
     * also empty.
     *
     * @code
     * // GET /items/apple?color=red
     * req.path(); // "/items/apple"
     * @endcode
     *
     * @return The path, or an empty view if the URI has no path. The view points into the
     *         request URI and is valid during the handler invocation.
     */
    [[nodiscard]] std::string_view path() const;

    /// @brief Returns the part of the path that the trailing `*` of the route matched.
    ///
    /// With server::config::wildcard_uri_match enabled, a route can end with
    /// `*`. The `*` matches any characters at the end of path(), and this
    /// method returns those characters. For a route that ends with `?*` or
    /// `*?`, the character before these two is optional. The result does not
    /// include that character. The result is not percent-decoded.
    ///
    /// @code
    /// // Route "/items/*", GET /items/a/b?x=1
    /// req.wildcard(); // "a/b"
    ///
    /// // Route "/items/?*"
    /// // GET /items    -> ""
    /// // GET /items/   -> ""
    /// // GET /items/x  -> "x"
    /// @endcode
    ///
    /// @return The matched part of path(), which can be empty, or std::nullopt if any of
    ///         these is true:
    ///         - The server does not have server::config::wildcard_uri_match enabled. A `*`
    ///           in the route is then an ordinary character.
    ///         - The route does not end with `*`, `?*` or `*?`.
    ///         - The request did not reach a URI handler, as for an error handler that the
    ///           server calls for an unknown URI.
    ///         - The request is a WebSocket frame. Its path is empty.
    ///
    ///         The view points into the request URI and is valid during the handler invocation.
    [[nodiscard]] std::optional<std::string_view> wildcard() const;

    /**
     * @brief Returns the content length of the request body.
     * @return The content length in bytes.
     */
    [[nodiscard]] size_t content_length() const;

    /**
     * @brief Returns the socket file descriptor for this request's connection.
     * @return The socket file descriptor.
     */
    [[nodiscard]] int socket_fd() const;

    // =========================================================================
    // Headers
    // =========================================================================

    /**
     * @brief Retrieves a request header value by name.
     *
     * @param field Header name to look up.
     * @return The header value, or std::nullopt if the header is not present.
     */
    [[nodiscard]] std::optional<std::string> header(std::string_view field) const;

    // =========================================================================
    // Query String
    // =========================================================================

    /**
     * @brief Returns the full query string from the request URI.
     * @return The query string, or std::nullopt if no query string is present.
     */
    [[nodiscard]] std::optional<std::string> query_string() const;

    /**
     * @brief Retrieves a single query parameter value by key.
     *
     * The value is not percent-decoded.
     *
     * @param key The query parameter name.
     * @return The parameter value, or std::nullopt if the key is not present.
     */
    [[nodiscard]] std::optional<std::string> query_param(std::string_view key) const;

    // =========================================================================
    // Request Body
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Reads the next part of the request body.
     *
     * Blocks until some body data has been received, then reads up to
     * `buf.size()` bytes into the front of @p buf. Fewer bytes may be read
     * than requested even before the end of the body. Keep reading until 0 is
     * returned. The body ends after content_length() bytes. If the connection
     * closes before then, the read fails instead. The request is an
     * idfxx::byte_source, so the body can be passed to code that consumes any
     * byte stream.
     *
     * @code
     * srv.on_post("/upload", [](idfxx::http::request& req) -> idfxx::result<void> {
     *     std::array<std::byte, 512> buf;
     *     while (size_t n = req.read(buf)) {
     *         store({buf.data(), n});
     *     }
     *     req.send("stored");
     *     return {};
     * });
     * @endcode
     *
     * @param buf Buffer to read into.
     * @return Number of bytes read, or 0 at the end of the body (or when @p buf is empty).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::timeout if no data arrived within the
     *         server's `recv_wait_timeout`, or server::errc::invalid_request if receiving failed
     *         or the connection closed before content_length() bytes of body arrived.
     */
    [[nodiscard]] size_t read(byte_span buf) { return unwrap(try_read(buf)); }

    /**
     * @brief Reads the next part of the request body as text.
     *
     * Behaves as the byte_span overload, reading into a character
     * buffer.
     *
     * @param buf Buffer to read into.
     * @return Number of characters read, or 0 at the end of the body (or when @p buf is empty).
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::timeout if no data arrived within the
     *         server's `recv_wait_timeout`, or server::errc::invalid_request if receiving failed
     *         or the connection closed before content_length() bytes of body arrived.
     */
    [[nodiscard]] size_t read(std::span<char> buf) { return unwrap(try_read(buf)); }

    /**
     * @brief Reads the rest of the request body as a string.
     *
     * Reads the body data not yet read, up to content_length() bytes in all.
     * Fails if the connection closes before the whole body has arrived.
     *
     * The client chooses the size of the body. If more than server::config::max_body_size bytes are
     * left to read, the call fails before it allocates memory or reads any data. The handler can
     * then do one of these:
     * - Let the exception escape. The server then responds with status_code::content_too_large, as
     *   server::handler_type describes.
     * - Read the body in parts into its own buffer with read().
     * - Send a different response.
     *
     * @return The request body string.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_size if more than
     *         server::config::max_body_size bytes are left to read, idfxx::errc::timeout if no
     *         data arrived within the server's `recv_wait_timeout`, or
     *         server::errc::invalid_request if receiving failed or the connection closed before
     *         content_length() bytes of body arrived.
     */
    [[nodiscard]] std::string read_body() { return unwrap(try_read_body()); }
#endif

    /**
     * @brief Reads the next part of the request body.
     *
     * Blocks until some body data has been received, then reads up to
     * `buf.size()` bytes into the front of @p buf. Fewer bytes may be read
     * than requested even before the end of the body. Keep reading until 0 is
     * returned. The body ends after content_length() bytes. If the connection
     * closes before then, the read fails instead. The request is an
     * idfxx::byte_source, so the body can be passed to code that consumes any
     * byte stream.
     *
     * @param buf Buffer to read into.
     * @return Number of bytes read, 0 at the end of the body (or when @p buf is empty), or an
     *         error.
     * @retval idfxx::errc::timeout No data arrived within the server's `recv_wait_timeout`.
     * @retval server::errc::invalid_request Receiving failed, or the connection closed before
     *         content_length() bytes of body arrived.
     */
    [[nodiscard]] result<size_t> try_read(byte_span buf);

    /**
     * @brief Reads the next part of the request body as text.
     *
     * Behaves as the byte_span overload, reading into a character
     * buffer.
     *
     * @param buf Buffer to read into.
     * @return Number of characters read, 0 at the end of the body (or when @p buf is empty), or
     *         an error.
     * @retval idfxx::errc::timeout No data arrived within the server's `recv_wait_timeout`.
     * @retval server::errc::invalid_request Receiving failed, or the connection closed before
     *         content_length() bytes of body arrived.
     */
    [[nodiscard]] result<size_t> try_read(std::span<char> buf);

    /**
     * @brief Reads the rest of the request body as a string.
     *
     * Reads the body data not yet read, up to content_length() bytes in all.
     * Fails if the connection closes before the whole body has arrived.
     *
     * The client chooses the size of the body. If more than server::config::max_body_size bytes are
     * left to read, the call fails before it allocates memory or reads any data. The handler can
     * then do one of these:
     * - Return the error. The server then responds with status_code::content_too_large, as
     *   server::handler_type describes.
     * - Read the body in parts into its own buffer with try_read().
     * - Send a different response.
     *
     * @return The request body string, or an error.
     * @retval idfxx::errc::invalid_size More than server::config::max_body_size bytes are left
     *         to read.
     * @retval idfxx::errc::timeout No data arrived within the server's `recv_wait_timeout`.
     * @retval server::errc::invalid_request Receiving failed, or the connection closed before
     *         content_length() bytes of body arrived.
     */
    [[nodiscard]] result<std::string> try_read_body();

    // =========================================================================
    // Response Setup
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sets the HTTP response status line.
     *
     * The string must be in the format "NNN Reason Phrase" (e.g. "200 OK").
     * It is copied internally and the copy is kept until the response is sent.
     *
     * @param status The status string (e.g. "200 OK").
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, with the error codes listed for try_set_status().
     */
    void set_status(std::string_view status) { unwrap(try_set_status(status)); }
#endif

    /**
     * @brief Sets the HTTP response status line.
     *
     * The string must be in the format "NNN Reason Phrase" (e.g. "200 OK").
     * It is copied internally and the copy is kept until the response is sent.
     *
     * @param status The status string (e.g. "200 OK").
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p status contains a carriage return, line feed or null
     * character.
     */
    [[nodiscard]] result<void> try_set_status(std::string_view status);

    /**
     * @brief Sets the HTTP response status code.
     *
     * The status line holds the code and its reason phrase (e.g. "409 Conflict").
     * For a value that is not a listed status_code, the status line holds the
     * number followed by a space (e.g. "599 ").
     *
     * @code
     * req.set_status(idfxx::http::status_code::created);
     * req.send("stored");
     * @endcode
     *
     * @param code The HTTP status code. It must be in the range 100 to 999.
     */
    void set_status(status_code code);

    /**
     * @brief Sets the HTTP response status code.
     *
     * Behaves as the status_code overload.
     *
     * @param code The HTTP status code (e.g. 200, 404). It must be in the range 100 to 999.
     */
    void set_status(int code) { set_status(static_cast<status_code>(code)); }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sets the Content-Type response header.
     *
     * The string is copied internally and the copy is kept until the response is sent.
     *
     * @param content_type The MIME type string (e.g. "application/json").
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, with the error codes listed for
     *         try_set_content_type().
     */
    void set_content_type(std::string_view content_type) {
        unwrap(try_set_content_type(content_type));
    }
#endif

    /**
     * @brief Sets the Content-Type response header.
     *
     * The string is copied internally and the copy is kept until the response is sent.
     *
     * @param content_type The MIME type string (e.g. "application/json").
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p content_type contains a carriage return, line feed or
     * null character.
     */
    [[nodiscard]] result<void> try_set_content_type(std::string_view content_type);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Adds a response header.
     *
     * Both field and value are copied internally and the copies are kept until
     * the response is sent. A response holds at most the server's
     * `max_resp_headers` headers added this way.
     *
     * @code
     * req.set_header("Cache-Control", "no-store");
     * req.set_header("X-Request-Id", id);
     * req.send(body);
     * @endcode
     *
     * @param field Header name.
     * @param value Header value.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, with the error codes listed for try_set_header().
     */
    void set_header(std::string_view field, std::string_view value) {
        unwrap(try_set_header(field, value));
    }
#endif

    /**
     * @brief Adds a response header.
     *
     * Both field and value are copied internally and the copies are kept until
     * the response is sent. A response holds at most the server's
     * `max_resp_headers` headers added this way.
     *
     * @param field Header name: one or more letters, digits or any of
     * ``!#$%&'*+-.^_`|~``.
     * @param value Header value.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p field is empty or has a character not allowed in a
     * header name, or @p value contains a carriage return, line feed or null character.
     * @retval server::errc::resp_header The response already has `max_resp_headers` headers.
     */
    [[nodiscard]] result<void> try_set_header(std::string_view field, std::string_view value);

    // =========================================================================
    // Response Sending
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Sends a complete response with string body.
     *
     * @code
     * server.on_get("/hello", [](idfxx::http::request& req) -> idfxx::result<void> {
     *     req.set_content_type("text/plain");
     *     req.send("Hello, World!");
     *     return {};
     * });
     * @endcode
     *
     * @param body The response body string.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void send(std::string_view body) { unwrap(try_send(body)); }

    /**
     * @brief Sends a complete response with binary body.
     *
     * @param body The response body data.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void send(byte_view body) { unwrap(try_send(body)); }

    /**
     * @brief Sends a chunk of a chunked response.
     *
     * Call repeatedly to stream data to the client. Call end_chunked()
     * to finalize the chunked response. An empty chunk sends nothing, since a
     * zero-length chunk would end the response.
     *
     * @code
     * req.set_content_type("text/plain");
     * for (const auto& line : lines) {
     *     req.send_chunk(line);
     * }
     * req.end_chunked();
     * @endcode
     *
     * @param chunk The chunk text to send.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void send_chunk(std::string_view chunk) { unwrap(try_send_chunk(chunk)); }

    /**
     * @brief Sends a chunk of binary data of a chunked response.
     *
     * Call repeatedly to stream data to the client. Call end_chunked()
     * to finalize the chunked response. An empty chunk sends nothing, since a
     * zero-length chunk would end the response.
     *
     * @param chunk The chunk data to send.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void send_chunk(byte_view chunk) { unwrap(try_send_chunk(chunk)); }

    /**
     * @brief Finalizes a chunked response.
     *
     * Sends the terminal empty chunk, signaling end of response.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void end_chunked() { unwrap(try_end_chunked()); }

    /**
     * @brief Sends an HTTP error response.
     *
     * send_error() sends the response itself. Unlike handle_error(), it does
     * not call an error handler.
     *
     * For a code that error_status accepts, the response is the server's
     * default error response for that code. @p message replaces its default
     * body. The status line holds the server's own reason phrase, which can
     * differ from the one that set_status() sends. For example, the status
     * line for 505 is "505 Version Not Supported". For any other code, the
     * status line holds the code and its reason phrase, as for set_status(),
     * and the body is @p message.
     *
     * The response always has the Content-Type `text/html`. It replaces a
     * Content-Type that set_content_type() set earlier.
     *
     * @code
     * if (exists(name)) {
     *     req.send_error(idfxx::http::status_code::conflict, "Name already taken");
     *     return {};
     * }
     * @endcode
     *
     * @param code The HTTP error status code.
     * @param message The response body. If it is empty, a code that error_status
     *                accepts gets its default body, and any other code gets an empty body.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, with the error codes listed for try_send_error().
     */
    void send_error(status_code code, std::string_view message = {}) {
        unwrap(try_send_error(code, message));
    }

    /**
     * @brief Sends an HTTP error response.
     *
     * Behaves as the status_code overload.
     *
     * @param code The HTTP error status code (e.g. 404, 500).
     * @param message The response body. If it is empty, a code that error_status
     *                accepts gets its default body, and any other code gets an empty body.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure, with the error codes listed for try_send_error().
     */
    void send_error(int code, std::string_view message = {}) {
        unwrap(try_send_error(code, message));
    }
#endif

    /**
     * @brief Sends a complete response with string body.
     *
     * @param body The response body string.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_send(std::string_view body);

    /**
     * @brief Sends a complete response with binary body.
     *
     * @param body The response body data.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_send(byte_view body);

    /**
     * @brief Sends a chunk of a chunked response.
     *
     * Call repeatedly to stream data to the client. Call try_end_chunked()
     * to finalize the chunked response. An empty chunk sends nothing, since a
     * zero-length chunk would end the response.
     *
     * @param chunk The chunk text to send.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_send_chunk(std::string_view chunk);

    /**
     * @brief Sends a chunk of binary data of a chunked response.
     *
     * Call repeatedly to stream data to the client. Call try_end_chunked()
     * to finalize the chunked response. An empty chunk sends nothing, since a
     * zero-length chunk would end the response.
     *
     * @param chunk The chunk data to send.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_send_chunk(byte_view chunk);

    /**
     * @brief Finalizes a chunked response.
     *
     * Sends the terminal empty chunk, signaling end of response.
     *
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_end_chunked();

    /**
     * @brief Sends an HTTP error response.
     *
     * try_send_error() sends the response itself. Unlike try_handle_error(), it
     * does not call an error handler.
     *
     * For a code that error_status accepts, the response is the server's
     * default error response for that code. @p message replaces its default
     * body. The status line holds the server's own reason phrase, which can
     * differ from the one that set_status() sends. For example, the status
     * line for 505 is "505 Version Not Supported". For any other code, the
     * status line holds the code and its reason phrase, as for set_status(),
     * and the body is @p message.
     *
     * The response always has the Content-Type `text/html`. It replaces a
     * Content-Type that set_content_type() set earlier.
     *
     * @param code The HTTP error status code.
     * @param message The response body. If it is empty, a code that error_status
     *                accepts gets its default body, and any other code gets an empty body.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p code is not in the range 100 to 999, or is a code whose
     * response must not have a body: a 1xx code, 204 or 304.
     */
    [[nodiscard]] result<void> try_send_error(status_code code, std::string_view message = {});

    /**
     * @brief Sends an HTTP error response.
     *
     * Behaves as the status_code overload.
     *
     * @param code The HTTP error status code (e.g. 404, 500).
     * @param message The response body. If it is empty, a code that error_status
     *                accepts gets its default body, and any other code gets an empty body.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg @p code is not in the range 100 to 999, or is a code whose
     * response must not have a body: a 1xx code, 204 or 304.
     */
    [[nodiscard]] result<void> try_send_error(int code, std::string_view message = {}) {
        return try_send_error(static_cast<status_code>(code), message);
    }

    // =========================================================================
    // Error Handling
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Responds to this request with an error, using the server's error handler for it.
     *
     * Calls the handler registered with server::on_error() for @p status, if
     * any, with this request. If no handler is registered, sends the default
     * error response for @p status. The response is complete after the call,
     * so send nothing further.
     *
     * The connection is closed once the URI handler returns if the error
     * handler reports an error, if @p status is status_code::internal_server_error,
     * or if no error handler is registered for @p status. An error reported by
     * the error handler is not thrown.
     *
     * @code
     * srv.on_get("/items", [&](idfxx::http::request& req) -> idfxx::result<void> {
     *     auto id = req.query_param("id");
     *     if (!id || !items.contains(*id)) {
     *         req.handle_error(idfxx::http::status_code::not_found);
     *         return {};
     *     }
     *     req.send(items.at(*id));
     *     return {};
     * });
     * @endcode
     *
     * @param status The error to respond with.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error if no error handler is registered and the default error
     *         response could not be sent.
     */
    void handle_error(error_status status) { unwrap(try_handle_error(status)); }
#endif

    /**
     * @brief Responds to this request with an error, using the server's error handler for it.
     *
     * Calls the handler registered with server::try_on_error() for @p status, if
     * any, with this request. If no handler is registered, sends the default
     * error response for @p status. The response is complete after the call,
     * so send nothing further.
     *
     * The connection is closed once the URI handler returns if the error
     * handler reports an error, if @p status is status_code::internal_server_error,
     * or if no error handler is registered for @p status. An error reported by
     * the error handler is not returned.
     *
     * @param status The error to respond with.
     * @return Success, or an error if no error handler is registered and the
     *         default error response could not be sent.
     */
    [[nodiscard]] result<void> try_handle_error(error_status status);

    // =========================================================================
    // WebSocket
    // =========================================================================

#ifdef CONFIG_HTTPD_WS_SUPPORT
    /**
     * @headerfile <idfxx/http/server>
     * @brief WebSocket frame types.
     */
    enum class ws_frame_type : int {
        // clang-format off
        continuation = 0x0, ///< Continuation frame
        text         = 0x1, ///< Text frame
        binary       = 0x2, ///< Binary frame
        close        = 0x8, ///< Close frame
        ping         = 0x9, ///< Ping frame
        pong         = 0xA, ///< Pong frame
        // clang-format on
    };

    /**
     * @headerfile <idfxx/http/server>
     * @brief WebSocket frame data.
     */
    struct ws_frame {
        ws_frame_type type;  ///< Frame type
        bool final = true;   ///< Whether this is the final fragment
        byte_view data = {}; ///< Frame payload data
    };

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
    /**
     * @headerfile <idfxx/http/server>
     * @brief Reads the payload of a WebSocket frame in parts.
     *
     * Obtained from request::ws_recv_begin(), which receives the frame header.
     * The payload is then read in parts of any size with read(), so frames
     * larger than the available buffer can be processed without holding the
     * whole payload in memory. Each part is unmasked and returned as a view
     * into the caller's buffer.
     *
     * The reader refers to the request that created it and is only valid
     * during the handler invocation that received the frame.
     *
     * The whole payload must be consumed before the handler returns, either by
     * reading it or by discarding the rest with skip(). Otherwise the unread
     * payload would be taken as the start of the next frame. If a reader is
     * destroyed while payload remains unread, the connection is closed when the
     * handler returns, even if the handler reports success. A warning is also
     * logged.
     *
     * If receiving fails, the position in the frame is lost. The reader
     * receives nothing further. Later read() and skip() calls fail with
     * idfxx::errc::invalid_state. The connection is closed when the handler
     * returns, even if the handler reports success.
     *
     * This type is non-copyable and move-only. A moved-from object must not be
     * used: any operation other than destruction or assignment is undefined
     * behavior.
     *
     * @note Only available from ESP-IDF 6.1 and when CONFIG_HTTPD_WS_SUPPORT is enabled.
     *
     * @code
     * srv.on_ws("/ws", [](idfxx::http::request& req) -> idfxx::result<void> {
     *     auto reader = req.ws_recv_begin();
     *     if (reader.type() != idfxx::http::request::ws_frame_type::binary) {
     *         reader.skip();
     *         return {};
     *     }
     *     std::array<std::byte, 256> buf;
     *     while (reader.remaining() > 0) {
     *         idfxx::byte_span part = reader.read(buf);
     *         process(part);
     *     }
     *     return {};
     * });
     * @endcode
     */
    class ws_frame_reader {
    public:
        /**
         * @brief Destroys the reader.
         *
         * Receives nothing. If payload remains unread, the connection is
         * closed when the handler returns.
         */
        ~ws_frame_reader();

        ws_frame_reader(const ws_frame_reader&) = delete;
        ws_frame_reader& operator=(const ws_frame_reader&) = delete;

        /** @brief Move constructor. Transfers the reader's state. */
        ws_frame_reader(ws_frame_reader&& other) noexcept;

        /**
         * @brief Move assignment. Transfers the reader's state.
         *
         * If this reader had payload left unread, the connection is closed when
         * the handler returns, as for destruction.
         */
        ws_frame_reader& operator=(ws_frame_reader&& other) noexcept;

        /**
         * @brief Returns the frame type.
         * @return The frame type.
         */
        [[nodiscard]] ws_frame_type type() const noexcept { return _type; }

        /**
         * @brief Returns whether this is the final fragment of a message.
         * @return True if the frame has the FIN flag set.
         */
        [[nodiscard]] bool final() const noexcept { return _final; }

        /**
         * @brief Returns the total payload length of the frame.
         * @return The payload length in bytes.
         */
        [[nodiscard]] size_t size() const noexcept { return _size; }

        /**
         * @brief Returns the length of the payload not yet read.
         * @return The number of payload bytes still to be read or skipped.
         */
        [[nodiscard]] size_t remaining() const noexcept { return _remaining; }

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
        /**
         * @brief Reads the next part of the payload.
         *
         * Blocks until `std::min(buf.size(), remaining())` bytes have been
         * received, unmasks them, and returns them as a view into @p buf.
         * Returns an empty view, without receiving anything, once the whole
         * payload has been read.
         *
         * @param buf Buffer to receive the payload part into. Must not be empty
         *            while payload remains.
         * @return The unmasked payload part: the filled front of @p buf.
         * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
         * @throws std::system_error with idfxx::errc::invalid_arg if @p buf is empty while
         *         payload remains, idfxx::errc::invalid_state if an earlier read or skip
         *         failed, or another error if the payload could not be received (nothing
         *         further is received after this, and the connection is closed when the
         *         handler returns).
         */
        [[nodiscard]] byte_span read(byte_span buf) { return unwrap(try_read(buf)); }
#endif

        /**
         * @brief Reads the next part of the payload.
         *
         * Blocks until `std::min(buf.size(), remaining())` bytes have been
         * received, unmasks them, and returns them as a view into @p buf.
         * Returns an empty view, without receiving anything, once the whole
         * payload has been read.
         *
         * @param buf Buffer to receive the payload part into. Must not be empty
         *            while payload remains.
         * @return The unmasked payload part (the filled front of @p buf), or an error.
         * @retval idfxx::errc::invalid_arg if @p buf is empty while payload remains.
         * @retval idfxx::errc::invalid_state if an earlier read or skip failed.
         * @retval other if the payload could not be received. Nothing further is received
         *         after this, and the connection is closed when the handler returns.
         */
        [[nodiscard]] result<byte_span> try_read(byte_span buf);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
        /**
         * @brief Discards the rest of the payload.
         *
         * Receives and discards the remaining payload, so that the handler can
         * return without reading the whole frame. Does nothing if the whole
         * payload has already been read.
         *
         * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
         * @throws std::system_error with idfxx::errc::invalid_state if an earlier read or
         *         skip failed, or another error if the payload could not be received
         *         (nothing further is received after this, and the connection is closed
         *         when the handler returns).
         */
        void skip() { unwrap(try_skip()); }
#endif

        /**
         * @brief Discards the rest of the payload.
         *
         * Receives and discards the remaining payload, so that the handler can
         * return without reading the whole frame. Does nothing if the whole
         * payload has already been read.
         *
         * @return Success, or an error.
         * @retval idfxx::errc::invalid_state if an earlier read or skip failed.
         * @retval other if the payload could not be received. Nothing further is received
         *         after this, and the connection is closed when the handler returns.
         */
        [[nodiscard]] result<void> try_skip();

    private:
        friend class request;

        ws_frame_reader(request& req, ws_frame_type type, bool final, size_t size) noexcept
            : _req(&req)
            , _type(type)
            , _final(final)
            , _size(size)
            , _remaining(size) {}

        void _flag_if_unread() const noexcept;

        request* _req;
        ws_frame_type _type;
        bool _final;
        bool _failed = false;
        size_t _size;
        size_t _remaining;
    };
#endif // ESP_IDF_VERSION >= 6.1.0

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Receives a WebSocket frame.
     *
     * Reads the next WebSocket frame from the connection into the provided buffer.
     * The whole payload must fit in @p buf. From ESP-IDF 6.1, use ws_recv_begin()
     * to receive frames that may be larger than the buffer.
     *
     * If the payload does not fit, it is left unread. The server cannot receive
     * further frames on a connection with an unread payload, so the connection
     * is closed when the handler returns, even if the handler reports success.
     * If receiving the frame fails, the position in the stream is unknown, and
     * the connection is likewise closed when the handler returns.
     *
     * @param buf Buffer to receive the frame payload.
     * @return The received frame, with its payload referencing @p buf.
     * @note Only available when CONFIG_HTTPD_WS_SUPPORT and CONFIG_COMPILER_CXX_EXCEPTIONS are
     * enabled.
     * @throws std::system_error with idfxx::errc::invalid_size if the payload is larger than
     *         @p buf, or another error if the frame could not be received. In either case
     *         the connection is closed when the handler returns.
     */
    [[nodiscard]] ws_frame ws_recv(byte_span buf) { return unwrap(try_ws_recv(buf)); }

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
    /**
     * @brief Begins receiving a WebSocket frame whose payload is read in parts.
     *
     * Receives the header of the frame being handled and returns a reader for
     * its payload. Use this instead of ws_recv() when the payload may not fit
     * in a single buffer. Call it at most once per handler invocation, and not
     * together with ws_recv().
     *
     * The whole payload must be read, or discarded with
     * ws_frame_reader::skip(), before the handler returns. Otherwise the
     * connection is closed.
     * If receiving the header fails (other than for a repeated call), the
     * position in the stream is unknown, and the connection is likewise
     * closed when the handler returns.
     *
     * @code
     * srv.on_ws("/ws", [](idfxx::http::request& req) -> idfxx::result<void> {
     *     auto reader = req.ws_recv_begin();
     *     std::array<std::byte, 128> buf;
     *     while (reader.remaining() > 0) {
     *         idfxx::byte_span part = reader.read(buf);
     *         consume(part);
     *     }
     *     return {};
     * });
     * @endcode
     *
     * @return A reader for the frame payload. It must not outlive the handler invocation.
     * @note Only available from ESP-IDF 6.1 and when CONFIG_HTTPD_WS_SUPPORT and
     *       CONFIG_COMPILER_CXX_EXCEPTIONS are enabled.
     * @throws std::system_error with idfxx::errc::invalid_state if ws_recv_begin() has
     *         already been called during this handler invocation, the request is not a
     *         WebSocket frame, or the frame is not masked; or another error if the frame
     *         header could not be received.
     */
    [[nodiscard]] ws_frame_reader ws_recv_begin() { return unwrap(try_ws_recv_begin()); }
#endif

    /**
     * @brief Sends a WebSocket text frame.
     *
     * @param text The text data to send.
     * @note Only available when CONFIG_HTTPD_WS_SUPPORT and CONFIG_COMPILER_CXX_EXCEPTIONS are
     * enabled.
     * @throws std::system_error on failure.
     */
    void ws_send_text(std::string_view text) { unwrap(try_ws_send_text(text)); }

    /**
     * @brief Sends a WebSocket binary frame.
     *
     * @param data The binary data to send.
     * @note Only available when CONFIG_HTTPD_WS_SUPPORT and CONFIG_COMPILER_CXX_EXCEPTIONS are
     * enabled.
     * @throws std::system_error on failure.
     */
    void ws_send_binary(byte_view data) { unwrap(try_ws_send_binary(data)); }

    /**
     * @brief Sends a WebSocket frame with the given type.
     *
     * @param frame The frame to send.
     * @note Only available when CONFIG_HTTPD_WS_SUPPORT and CONFIG_COMPILER_CXX_EXCEPTIONS are
     * enabled.
     * @throws std::system_error on failure.
     */
    void ws_send(const ws_frame& frame) { unwrap(try_ws_send(frame)); }
#endif

    /**
     * @brief Receives a WebSocket frame.
     *
     * Reads the next WebSocket frame from the connection into the provided buffer.
     * The whole payload must fit in @p buf. From ESP-IDF 6.1, use try_ws_recv_begin()
     * to receive frames that may be larger than the buffer.
     *
     * If the payload does not fit, it is left unread. The server cannot receive
     * further frames on a connection with an unread payload, so the connection
     * is closed when the handler returns, even if the handler reports success.
     * If receiving the frame fails, the position in the stream is unknown, and
     * the connection is likewise closed when the handler returns.
     *
     * @param buf Buffer to receive the frame payload.
     * @return The received frame, with its payload referencing @p buf, or an error.
     * @retval idfxx::errc::invalid_size if the payload is larger than @p buf. The connection
     *         is closed when the handler returns.
     * @retval other if the frame could not be received. The connection is closed when the
     *         handler returns.
     */
    [[nodiscard]] result<ws_frame> try_ws_recv(byte_span buf);

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
    /**
     * @brief Begins receiving a WebSocket frame whose payload is read in parts.
     *
     * Receives the header of the frame being handled and returns a reader for
     * its payload. Use this instead of try_ws_recv() when the payload may not
     * fit in a single buffer. Call it at most once per handler invocation, and
     * not together with try_ws_recv().
     *
     * The whole payload must be read, or discarded with
     * ws_frame_reader::try_skip(), before the handler returns. Otherwise the
     * connection is closed.
     * If receiving the header fails (other than for a repeated call), the
     * position in the stream is unknown, and the connection is likewise
     * closed when the handler returns.
     *
     * @return A reader for the frame payload, or an error. The reader must not
     *         outlive the handler invocation.
     * @retval idfxx::errc::invalid_state if try_ws_recv_begin() has already been called
     *         during this handler invocation, the request is not a WebSocket frame, or the
     *         frame is not masked.
     * @retval other if the frame header could not be received.
     * @note Only available from ESP-IDF 6.1 and when CONFIG_HTTPD_WS_SUPPORT is enabled.
     */
    [[nodiscard]] result<ws_frame_reader> try_ws_recv_begin();
#endif

    /**
     * @brief Sends a WebSocket text frame.
     *
     * @param text The text data to send.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_ws_send_text(std::string_view text);

    /**
     * @brief Sends a WebSocket binary frame.
     *
     * @param data The binary data to send.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_ws_send_binary(byte_view data);

    /**
     * @brief Sends a WebSocket frame with the given type.
     *
     * @param frame The frame to send.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_ws_send(const ws_frame& frame);
#endif // CONFIG_HTTPD_WS_SUPPORT

    // =========================================================================
    // Native Handle Access
    // =========================================================================

    /**
     * @brief Returns the underlying ESP-IDF request handle.
     *
     * @note The request counts the body bytes that it reads, to detect a body that ends before
     *       content_length() bytes arrive. Bytes read through the handle (with `httpd_req_recv`)
     *       are not counted. Once a handler has read body data that way, read() and read_body()
     *       fail with server::errc::invalid_request at the end of the body, as though the body had
     *       ended early. Read the body through the handle or through this request, not both.
     *
     * @return The httpd_req_t pointer.
     */
    [[nodiscard]] httpd_req_t* idf_handle() const noexcept { return _req; }

private:
    friend class server;
    explicit request(httpd_req_t* req)
        : _req(req) {}

    // The status line for code. A code without a reason phrase uses _status_str.
    const char* _status_line(status_code code);

    // Whether a response to a request that has a body has started
    bool _responded() const;

    httpd_req_t* _req;
    // Wildcard shape of the route that the request matched, if the server matches wildcards and
    // the route ends with one. Only set for a call from the URI handler trampoline.
    std::optional<detail::wildcard_shape> _wildcard_shape = std::nullopt;
    std::string _status_str;
    std::string _content_type;
    // A list, so that strings passed to httpd stay in place as headers are added.
    std::list<std::pair<std::string, std::string>> _resp_headers;
    mutable bool _query_fetched = false;
    mutable std::optional<std::string> _query_cache;
    size_t _body_received = 0;      // request body bytes read so far
    bool _body_too_large = false;   // the last read was rejected because of the body size
    bool _error_handled = false;    // try_handle_error() has been called
    bool _close_connection = false; // an error response requires the connection to close
#ifdef CONFIG_HTTPD_WS_SUPPORT
    bool _ws_payload_unread = false; // frame payload was left unread; the connection must close
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
    bool _ws_frame_begun = false; // try_ws_recv_begin() has been called
#endif
#endif
};

/** @cond INTERNAL */
static_assert(idfxx::byte_source<idfxx::http::request>);
/** @endcond */

/**
 * @headerfile <idfxx/http/server>
 * @brief HTTP server with URI handler registration and RAII lifecycle.
 *
 * Manages an HTTP server instance. Register URI handlers as C++ callables,
 * which are invoked when matching requests arrive. Supports standard HTTP
 * methods and optional WebSocket endpoints.
 *
 * Registering and unregistering URI handlers and error handlers is safe from
 * any task. From a task other than the server task, the call waits until the
 * server task has made the change. The server task does this between
 * requests. As a result, the caller must not hold a lock or other resource
 * that a running handler waits for. Otherwise the two tasks deadlock.
 */
class server {
public:
    /**
     * @brief Handler function type for URI handlers.
     *
     * A handler returns success once it has handled the request. Returning an
     * error closes the connection.
     *
     * The server sends no response for a returned error, with one exception.
     * request::read_body() and request::try_read_body() fail with
     * idfxx::errc::invalid_size if the body is too large. If the handler
     * returns that error and has not sent any part of a response, the server
     * responds with status_code::content_too_large:
     * - It calls the handler registered with on_error() for that status, or
     *   sends the default error response if there is none.
     * - The response includes the headers that the URI handler has already set
     *   with request::set_header().
     * - The server closes the connection and does not read the rest of the
     *   body. As a result, a client can see a connection reset instead of the
     *   response.
     *
     * When exceptions are enabled, a handler may also throw, for example by
     * using the throwing request methods. A thrown std::system_error has the
     * same effect as returning its error code. Any other exception is logged
     * and likewise closes the connection. In both cases the server keeps
     * running and serving other requests.
     */
    using handler_type = std::move_only_function<result<void>(request&) const>;

    /**
     * @brief Handler function type for error handlers.
     *
     * Receives the request being responded to and its error status code.
     * Returning success keeps the connection open (except for
     * status_code::internal_server_error). Returning an error closes it.
     * Exceptions are handled as for handler_type.
     */
    using error_handler_type = std::move_only_function<result<void>(request&, status_code) const>;

    /**
     * @brief Error codes for HTTP server operations.
     */
    enum class errc : esp_err_t {
        // clang-format off
        handlers_full    = 0xb001, ///< All URI handler slots are full
        handler_exists   = 0xb002, ///< URI handler already registered for this method and URI
        invalid_request  = 0xb003, ///< Invalid or incomplete request, or receiving it failed
        result_truncated = 0xb004, ///< Result string was truncated
        resp_header      = 0xb005, ///< Too many response headers, or headers too large
        resp_send        = 0xb006, ///< Error sending response
        alloc_mem        = 0xb007, ///< Memory allocation failed
        task             = 0xb008, ///< Failed to create server task
        // clang-format on
    };

    /**
     * @brief Error category for HTTP server errors.
     */
    class error_category : public std::error_category {
    public:
        /** @brief Returns the name of the error category. */
        [[nodiscard]] const char* name() const noexcept override final;

        /** @brief Returns a human-readable message for the given error code. */
        [[nodiscard]] std::string message(int ec) const override final;
    };

    /**
     * @headerfile <idfxx/http/server>
     * @brief HTTP server configuration.
     *
     * @note If adding or modifying fields, mirror the changes in ssl_server::config.
     *       The fields are intentionally duplicated (not inherited) to preserve
     *       C++20 designated initializer support.
     */
    struct config {
        // Task
        task_priority priority = 5;                          ///< Priority of the server task
        size_t stack_size = 4096;                            ///< Stack size for the server task
        std::optional<core_id> core_affinity = std::nullopt; ///< Core pin (nullopt = any core)

        // Network
        uint16_t server_port = 80;  ///< HTTP listening port
        uint16_t ctrl_port = 32768; ///< Control port for server commands
        uint16_t backlog_conn = 5;  ///< Maximum backlog connections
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
        uint16_t max_open_sockets = 7; ///< Maximum concurrent client connections
        uint16_t max_uri_handlers = 8; ///< Maximum registered URI handlers
        uint16_t max_resp_headers = 8; ///< Maximum additional response headers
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
        bool lru_purge = false; ///< Purge least-recently-used connections when full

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
        bool keep_alive = false; ///< Enable TCP keep-alive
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
         * Throwing an exception has the same effect as returning an error.
         */
        std::move_only_function<result<void>(int) const> on_session_open = {};
        /**
         * @brief Called when a session is closed.
         *
         * Also called for a session rejected by on_session_open.
         * The server closes the session's socket after this callback returns. The callback must not
         * close it. An exception thrown from this callback is logged and otherwise ignored.
         */
        std::move_only_function<void(int) const> on_session_close = {};
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates and starts an HTTP server.
     *
     * @param cfg Server configuration.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    [[nodiscard]] explicit server(config cfg);
#endif

    /**
     * @brief Creates and starts an HTTP server.
     *
     * @param cfg Server configuration.
     * @return The new server, or an error.
     * @retval idfxx::errc::invalid_arg A configuration field holds an out-of-range value.
     * @retval idfxx::errc::fail The server task cannot take a request, for example because its
     *         control queue is full.
     */
    [[nodiscard]] static result<server> make(config cfg);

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
    virtual ~server();

    server(const server&) = delete;
    server& operator=(const server&) = delete;

    /**
     * @brief Move constructor. Transfers server ownership.
     *
     * The server keeps handling requests during the move.
     *
     * @param other The server to take ownership from.
     */
    server(server&& other) noexcept;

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
    server& operator=(server&& other) noexcept;

    // =========================================================================
    // Handler Registration
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Registers a URI handler for a specific HTTP method.
     *
     * @code
     * idfxx::http::server srv({});
     * srv.on(
     *     idfxx::http::method::get,
     *     "/api/status",
     *     [](idfxx::http::request& req) -> idfxx::result<void> {
     *         req.set_content_type("application/json");
     *         req.send(R"({"status": "ok"})");
     *         return {};
     *     }
     * );
     * @endcode
     *
     * @param m The HTTP method to handle.
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure. The error is idfxx::errc::fail if the server task
     *         cannot take the request, for example because its control queue is full.
     */
    void on(enum method m, std::string uri, handler_type handler) {
        unwrap(try_on(m, std::move(uri), std::move(handler)));
    }

    /**
     * @brief Registers a URI handler that matches any HTTP method.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure. The error is idfxx::errc::fail if the server task
     *         cannot take the request, for example because its control queue is full.
     */
    void on_any(std::string uri, handler_type handler) {
        unwrap(try_on_any(std::move(uri), std::move(handler)));
    }

    /**
     * @brief Registers a GET handler.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure. The error is idfxx::errc::fail if the server task
     *         cannot take the request, for example because its control queue is full.
     */
    void on_get(std::string uri, handler_type handler) {
        unwrap(try_on_get(std::move(uri), std::move(handler)));
    }

    /**
     * @brief Registers a POST handler.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure. The error is idfxx::errc::fail if the server task
     *         cannot take the request, for example because its control queue is full.
     */
    void on_post(std::string uri, handler_type handler) {
        unwrap(try_on_post(std::move(uri), std::move(handler)));
    }

    /**
     * @brief Registers a PUT handler.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure. The error is idfxx::errc::fail if the server task
     *         cannot take the request, for example because its control queue is full.
     */
    void on_put(std::string uri, handler_type handler) {
        unwrap(try_on_put(std::move(uri), std::move(handler)));
    }

    /**
     * @brief Registers a PATCH handler.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure. The error is idfxx::errc::fail if the server task
     *         cannot take the request, for example because its control queue is full.
     */
    void on_patch(std::string uri, handler_type handler) {
        unwrap(try_on_patch(std::move(uri), std::move(handler)));
    }

    /**
     * @brief Registers a DELETE handler.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure. The error is idfxx::errc::fail if the server task
     *         cannot take the request, for example because its control queue is full.
     */
    void on_delete(std::string uri, handler_type handler) {
        unwrap(try_on_delete(std::move(uri), std::move(handler)));
    }

    /**
     * @brief Registers a HEAD handler.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure. The error is idfxx::errc::fail if the server task
     *         cannot take the request, for example because its control queue is full.
     */
    void on_head(std::string uri, handler_type handler) {
        unwrap(try_on_head(std::move(uri), std::move(handler)));
    }

    /**
     * @brief Registers a server-wide handler for an HTTP error.
     *
     * The handler is called in place of sending the default error response,
     * both for errors that the server detects itself (such as status_code::not_found
     * when no URI handler matches) and when a URI handler calls
     * request::handle_error(). It should send the complete error response.
     *
     * If the handler returns success, the connection is kept open, except for
     * status_code::internal_server_error, which always closes it. If the handler
     * returns an error, the connection is closed.
     *
     * For errors that the server detects while receiving a request (such as
     * status_code::bad_request, status_code::request_timeout,
     * status_code::uri_too_long and status_code::request_header_fields_too_large),
     * the handler may be called for a partially received request, so
     * request::uri() and the request headers can be incomplete or empty.
     *
     * If an error handler replaces the handler for its own status, the old handler stays valid
     * until it returns.
     *
     * @code
     * idfxx::http::server srv({});
     * srv.on_error(idfxx::http::status_code::not_found,
     *              [](idfxx::http::request& req, idfxx::http::status_code) -> idfxx::result<void> {
     *     req.set_status(idfxx::http::status_code::not_found);
     *     req.set_content_type("text/html");
     *     req.send("<h1>Page not found</h1>");
     *     return {};
     * });
     * @endcode
     *
     * @param status The error to handle.
     * @param handler The handler function.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p handler is empty,
     *         server::errc::handler_exists if a handler is already registered for
     *         @p status, idfxx::errc::invalid_state if the server is not running, or
     *         idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    void on_error(error_status status, error_handler_type handler) {
        unwrap(try_on_error(status, std::move(handler)));
    }
#endif

    /**
     * @brief Registers a URI handler for a specific HTTP method.
     *
     * @param m The HTTP method to handle.
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @return Success, or an error.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    [[nodiscard]] result<void> try_on(enum method m, std::string uri, handler_type handler);

    /**
     * @brief Registers a URI handler that matches any HTTP method.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @return Success, or an error.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    [[nodiscard]] result<void> try_on_any(std::string uri, handler_type handler);

    /**
     * @brief Registers a GET handler.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @return Success, or an error.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    [[nodiscard]] result<void> try_on_get(std::string uri, handler_type handler) {
        return try_on(method::get, std::move(uri), std::move(handler));
    }

    /**
     * @brief Registers a POST handler.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @return Success, or an error.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    [[nodiscard]] result<void> try_on_post(std::string uri, handler_type handler) {
        return try_on(method::post, std::move(uri), std::move(handler));
    }

    /**
     * @brief Registers a PUT handler.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @return Success, or an error.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    [[nodiscard]] result<void> try_on_put(std::string uri, handler_type handler) {
        return try_on(method::put, std::move(uri), std::move(handler));
    }

    /**
     * @brief Registers a PATCH handler.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @return Success, or an error.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    [[nodiscard]] result<void> try_on_patch(std::string uri, handler_type handler) {
        return try_on(method::patch, std::move(uri), std::move(handler));
    }

    /**
     * @brief Registers a DELETE handler.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @return Success, or an error.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    [[nodiscard]] result<void> try_on_delete(std::string uri, handler_type handler) {
        return try_on(method::delete_, std::move(uri), std::move(handler));
    }

    /**
     * @brief Registers a HEAD handler.
     *
     * @param uri The URI pattern to match.
     * @param handler The handler function.
     * @return Success, or an error.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    [[nodiscard]] result<void> try_on_head(std::string uri, handler_type handler) {
        return try_on(method::head, std::move(uri), std::move(handler));
    }

    /**
     * @brief Registers a server-wide handler for an HTTP error.
     *
     * The handler is called in place of sending the default error response,
     * both for errors that the server detects itself (such as status_code::not_found
     * when no URI handler matches) and when a URI handler calls
     * request::try_handle_error(). It should send the complete error response.
     *
     * If the handler returns success, the connection is kept open, except for
     * status_code::internal_server_error, which always closes it. If the handler
     * returns an error, the connection is closed.
     *
     * For errors that the server detects while receiving a request (such as
     * status_code::bad_request, status_code::request_timeout,
     * status_code::uri_too_long and status_code::request_header_fields_too_large),
     * the handler may be called for a partially received request, so
     * request::uri() and the request headers can be incomplete or empty.
     *
     * If an error handler replaces the handler for its own status, the old handler stays valid
     * until it returns.
     *
     * @param status The error to handle.
     * @param handler The handler function.
     * @return Success, or an error.
     * @retval idfxx::errc::invalid_arg if @p handler is empty.
     * @retval server::errc::handler_exists if a handler is already registered for @p status.
     * @retval idfxx::errc::invalid_state if the server is not running.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    [[nodiscard]] result<void> try_on_error(error_status status, error_handler_type handler);

    // =========================================================================
    // Handler Unregistration
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Unregisters a URI handler.
     *
     * The call is safe from any task. From a task other than the server task, the call waits until
     * the server task has unregistered the handler. The server task does this between requests.
     * As a result, the caller must not hold a lock or other resource that a running handler waits
     * for. Otherwise the two tasks deadlock.
     *
     * After this call returns, the server does not call the handler. For a WebSocket route, a frame
     * that arrives on an open session of the route closes that session.
     *
     * If a handler unregisters its own route, the handler stays valid until it returns.
     *
     * @param m The HTTP method of the handler to remove.
     * @param uri The URI of the handler to remove.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::not_found if no handler is registered for
     *         @p m and @p uri, idfxx::errc::invalid_state if the server is not running, or
     *         idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    void unregister_handler(enum method m, std::string_view uri) {
        unwrap(try_unregister_handler(m, uri));
    }

    /**
     * @brief Unregisters the handler for an HTTP error.
     *
     * The default error response is sent for @p status afterward.
     *
     * If an error handler unregisters the handler for its own status, the handler stays valid until
     * it returns.
     *
     * @param status The error whose handler to remove.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error with idfxx::errc::not_found if no handler is registered for
     *         @p status, idfxx::errc::invalid_state if the server is not running, or
     *         idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    void unregister_error_handler(error_status status) {
        unwrap(try_unregister_error_handler(status));
    }
#endif

    /**
     * @brief Unregisters a URI handler.
     *
     * The call is safe from any task. From a task other than the server task, the call waits until
     * the server task has unregistered the handler. The server task does this between requests.
     * As a result, the caller must not hold a lock or other resource that a running handler waits
     * for. Otherwise the two tasks deadlock.
     *
     * After this call returns, the server does not call the handler. For a WebSocket route, a frame
     * that arrives on an open session of the route closes that session.
     *
     * If a handler unregisters its own route, the handler stays valid until it returns.
     *
     * @param m The HTTP method of the handler to remove.
     * @param uri The URI of the handler to remove.
     * @return Success, or an error.
     * @retval idfxx::errc::not_found if no handler is registered for @p m and @p uri.
     * @retval idfxx::errc::invalid_state if the server is not running.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    result<void> try_unregister_handler(enum method m, std::string_view uri);

    /**
     * @brief Unregisters the handler for an HTTP error.
     *
     * The default error response is sent for @p status afterward.
     *
     * If an error handler unregisters the handler for its own status, the handler stays valid until
     * it returns.
     *
     * @param status The error whose handler to remove.
     * @return Success, or an error.
     * @retval idfxx::errc::not_found if no handler is registered for @p status.
     * @retval idfxx::errc::invalid_state if the server is not running.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    result<void> try_unregister_error_handler(error_status status);

    // =========================================================================
    // WebSocket
    // =========================================================================

#ifdef CONFIG_HTTPD_WS_SUPPORT
    /**
     * @headerfile <idfxx/http/server>
     * @brief WebSocket endpoint configuration.
     */
    struct ws_config {
        /// Pass control frames (PING, PONG, CLOSE) to handler
        bool handle_control_frames = false;
        /// Supported WebSocket subprotocol (empty = none)
        std::string supported_subprotocol = {};
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Registers a WebSocket endpoint.
     *
     * The handler is invoked for each incoming WebSocket frame after the
     * initial HTTP upgrade handshake.
     *
     * @param uri The URI for the WebSocket endpoint.
     * @param handler The handler function.
     * @param ws_cfg WebSocket configuration.
     * @note Only available when CONFIG_HTTPD_WS_SUPPORT and CONFIG_COMPILER_CXX_EXCEPTIONS are
     * enabled.
     * @throws std::system_error on failure. The error is idfxx::errc::fail if the server task
     *         cannot take the request, for example because its control queue is full.
     */
    void on_ws(std::string uri, handler_type handler, ws_config ws_cfg) {
        unwrap(try_on_ws(std::move(uri), std::move(handler), std::move(ws_cfg)));
    }

    /**
     * @brief Registers a WebSocket endpoint with the default configuration.
     *
     * The handler is invoked for each incoming WebSocket frame after the
     * initial HTTP upgrade handshake.
     *
     * @param uri The URI for the WebSocket endpoint.
     * @param handler The handler function.
     * @note Only available when CONFIG_HTTPD_WS_SUPPORT and CONFIG_COMPILER_CXX_EXCEPTIONS are
     * enabled.
     * @throws std::system_error on failure. The error is idfxx::errc::fail if the server task
     *         cannot take the request, for example because its control queue is full.
     */
    void on_ws(std::string uri, handler_type handler) {
        unwrap(try_on_ws(std::move(uri), std::move(handler)));
    }
#endif

    /**
     * @brief Registers a WebSocket endpoint.
     *
     * The handler is invoked for each incoming WebSocket frame after the
     * initial HTTP upgrade handshake.
     *
     * @param uri The URI for the WebSocket endpoint.
     * @param handler The handler function.
     * @param ws_cfg WebSocket configuration.
     * @return Success, or an error.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    [[nodiscard]] result<void> try_on_ws(std::string uri, handler_type handler, ws_config ws_cfg);

    /**
     * @brief Registers a WebSocket endpoint with the default configuration.
     *
     * The handler is invoked for each incoming WebSocket frame after the
     * initial HTTP upgrade handshake.
     *
     * @param uri The URI for the WebSocket endpoint.
     * @param handler The handler function.
     * @return Success, or an error.
     * @retval idfxx::errc::fail if the server task cannot take the request, for example because
     *         its control queue is full.
     */
    [[nodiscard]] result<void> try_on_ws(std::string uri, handler_type handler) {
        return try_on_ws(std::move(uri), std::move(handler), ws_config{});
    }
#endif // CONFIG_HTTPD_WS_SUPPORT

    // =========================================================================
    // Session Control
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Closes a client session by socket file descriptor.
     *
     * @param sockfd The socket file descriptor to close.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled in menuconfig.
     * @throws std::system_error on failure.
     */
    void close_session(int sockfd) { unwrap(try_close_session(sockfd)); }
#endif

    /**
     * @brief Closes a client session by socket file descriptor.
     *
     * @param sockfd The socket file descriptor to close.
     * @return Success, or an error.
     */
    [[nodiscard]] result<void> try_close_session(int sockfd);

    // =========================================================================
    // Native Handle Access
    // =========================================================================

    /**
     * @brief Returns the underlying ESP-IDF HTTP server handle.
     * @return The httpd_handle_t.
     */
    [[nodiscard]] httpd_handle_t idf_handle() const noexcept { return _handle; }

private:
    /** @cond INTERNAL */
    struct handler_record {
        std::string uri;
        unsigned httpd_method; // httpd_method_t value (from http_parser enum)
        // Shared with each running call, so that a handler that unregisters its own route stays
        // alive until it returns. Null only in a record in server_ctx::retired_handlers.
        std::shared_ptr<handler_type> handler;
        // Set if the server matches wildcards, the route is not a WebSocket route, and uri ends
        // with a wildcard
        std::optional<detail::wildcard_shape> wildcard = std::nullopt;
#ifdef CONFIG_HTTPD_WS_SUPPORT
        bool is_websocket = false;
        bool handle_ws_control_frames = false;
        std::string supported_subprotocol = {};
        // Set when the route is unregistered while WebSocket sessions are open. httpd keeps a
        // pointer to the record in each session of the route, so the record stays in
        // server_ctx::retired_handlers until the sessions in open_ws_fds have closed.
        std::vector<int> open_ws_fds = {};
#endif
    };

    // Number of httpd_err_code_t values (verified against HTTPD_ERR_CODE_MAX in server.cpp).
    static constexpr size_t _httpd_err_code_count = 13;
    /** @endcond */

protected:
    /** @cond INTERNAL */
    using stop_fn_type = esp_err_t (*)(httpd_handle_t);

    // Holds the state that the server task uses. The server allocates it on the heap, and it never
    // moves while the server runs. As a result, a move of the server object does not change the
    // state that the server task reads. httpd holds a pointer to it as its global user context.
    // While the server runs, only the server task changes it.
    struct server_ctx {
        bool wildcard_uri_match = false; // set from the config by _populate_httpd_config
        // The server task, set by _capture_server_task. If null, every unregistration is queued
        // to the server task.
        TaskHandle_t server_task = nullptr;
        // Registered routes. httpd holds a pointer to each record as the route's user context, and
        // a list keeps each record in place.
        std::list<handler_record> handlers = {};
#ifdef CONFIG_HTTPD_WS_SUPPORT
        // Unregistered WebSocket routes whose sessions were open at unregistration
        std::list<handler_record> retired_handlers = {};
#endif
        // Indexed by httpd_err_code_t. Shared with each running call, so that an error handler
        // that unregisters or replaces the handler for its own status stays alive until it
        // returns.
        std::array<std::shared_ptr<error_handler_type>, _httpd_err_code_count> error_handlers = {};
        // Set from the config before the server starts
        size_t max_body_size = 0;
        std::move_only_function<result<void>(int) const> on_session_open = {};
        std::move_only_function<void(int) const> on_session_close = {};
    };

    // Takes ownership of the started server at handle, whose global user context is ctx
    server(httpd_handle_t handle, std::unique_ptr<server_ctx> ctx, stop_fn_type stop_fn);

    static esp_err_t _session_open_trampoline(httpd_handle_t hd, int sockfd);
    static void _session_close_trampoline(httpd_handle_t hd, int sockfd);

    // Stores the task of the started server at handle in ctx.server_task. Waits until the server
    // task has stored it. Fails if the server task cannot take the request.
    [[nodiscard]] static result<void> _capture_server_task(httpd_handle_t handle, server_ctx& ctx);

    // Stops the server at handle with stop_fn. Retries a failed stop, and aborts if the stop never
    // succeeds, because the server task may still be using the context until it has stopped.
    static void _stop_server(httpd_handle_t handle, stop_fn_type stop_fn) noexcept;

    // Fills httpd_cfg from cfg, and sets ctx as the global user context. Installs the session
    // trampolines for the session callbacks in ctx, so these must be set first. Fails with
    // errc::invalid_arg if cfg holds an out-of-range value.
    template<typename Config>
    [[nodiscard]] static result<void>
    _populate_httpd_config(struct httpd_config& httpd_cfg, const Config& cfg, server_ctx* ctx);

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
    // Points httpd_cfg.if_name at ifr, filled from name. ifr must outlive the httpd start call.
    [[nodiscard]] static result<void> _populate_bind_to_device(
        struct httpd_config& httpd_cfg,
        std::optional<std::string_view> name,
        struct ifreq& ifr
    );
#endif
    /** @endcond */

private:
    /** @cond INTERNAL */
    // Registers the route of record with the server at handle. record must be in ctx.handlers.
    [[nodiscard]] static result<void>
    _register_with_httpd(httpd_handle_t handle, server_ctx& ctx, handler_record& record);
    // Adds record to the handlers in the context and registers its route with httpd, on the server
    // task. Removes the record again if httpd does not register the route.
    [[nodiscard]] result<void> _add_handler(handler_record record);
#ifdef CONFIG_HTTPD_WS_SUPPORT
    // Called after httpd has unregistered the WebSocket route of the record at it. If WebSocket
    // sessions are open, releases the record's reference to the handler, moves the record to
    // ctx.retired_handlers and returns true. Otherwise returns false and leaves the record in
    // ctx.handlers.
    [[nodiscard]] static bool _retire_ws_handler(
        httpd_handle_t handle,
        server_ctx& ctx,
        std::list<handler_record>::iterator it
    );
#endif
    [[nodiscard]] result<void>
    _try_register(unsigned httpd_method, std::string uri, handler_type handler);
    [[nodiscard]] static result<httpd_handle_t> _start_server(const config& cfg, server_ctx* ctx);

    // Stops the server if it is running, with _stop_server.
    void _stop() noexcept;

    static esp_err_t _uri_handler_trampoline(httpd_req_t* req);

    friend class request;

    // Calls the error handler registered for status with req, or sends the default error
    // response. Marks req to close the connection where required. Fails if the default
    // response could not be sent.
    [[nodiscard]] static result<void> _handle_error(request& req, error_status status);

    httpd_handle_t _handle;
    stop_fn_type _stop_fn;
    std::unique_ptr<server_ctx> _ctx;
    /** @endcond */
};

/**
 * @headerfile <idfxx/http/server>
 * @brief Returns a reference to the HTTP server error category singleton.
 *
 * @return Reference to the singleton server::error_category instance.
 */
[[nodiscard]] const server::error_category& http_server_category() noexcept;

/**
 * @headerfile <idfxx/http/server>
 * @brief Creates an error code from an idfxx::http::server::errc value.
 */
[[nodiscard]] inline std::error_code make_error_code(server::errc e) noexcept {
    return {std::to_underlying(e), http_server_category()};
}

/**
 * @headerfile <idfxx/http/server>
 * @brief Creates an unexpected error from an ESP-IDF error code, mapping to HTTP server
 *        error codes where possible.
 *
 * Converts the ESP-IDF error code to an HTTP server-specific error code if a mapping
 * exists. Otherwise, the error code uses the default IDFXX error category.
 *
 * @param e The ESP-IDF error code.
 * @return An unexpected value suitable for returning from result-returning functions.
 */
[[nodiscard]] std::unexpected<std::error_code> http_server_error(esp_err_t e);

} // namespace idfxx::http

/** @cond INTERNAL */
namespace std {
template<>
struct is_error_code_enum<idfxx::http::server::errc> : true_type {};
} // namespace std
/** @endcond */

/** @} */ // end of idfxx_http_server

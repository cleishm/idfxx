// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/http/types>
 * @file types.hpp
 * @brief Common HTTP types.
 *
 * @defgroup idfxx_http HTTP Types Component
 * @brief Common HTTP type definitions for ESP32.
 *
 * Provides type-safe enums for HTTP methods, response status codes,
 * authentication types and transport types, along with string conversion and
 * formatting support.
 *
 * Depends on @ref idfxx_core for error handling.
 * @{
 */

#include "sdkconfig.h"

#include <string>
#include <utility>

namespace idfxx::http {

/**
 * @headerfile <idfxx/http/types>
 * @brief HTTP request methods.
 */
enum class method : int {
    // clang-format off
    get         = 0,  ///< GET
    post        = 1,  ///< POST
    put         = 2,  ///< PUT
    patch       = 3,  ///< PATCH
    delete_     = 4,  ///< DELETE (named `delete_` because `delete` is a C++ keyword)
    head        = 5,  ///< HEAD
    notify      = 6,  ///< NOTIFY
    subscribe   = 7,  ///< SUBSCRIBE
    unsubscribe = 8,  ///< UNSUBSCRIBE
    options     = 9,  ///< OPTIONS
    copy        = 10, ///< COPY
    move        = 11, ///< MOVE
    lock        = 12, ///< LOCK
    unlock      = 13, ///< UNLOCK
    propfind    = 14, ///< PROPFIND
    proppatch   = 15, ///< PROPPATCH
    mkcol       = 16, ///< MKCOL
    report      = 17, ///< REPORT
    // clang-format on
};

/**
 * @headerfile <idfxx/http/types>
 * @brief HTTP authentication types.
 */
enum class auth_type : int {
    // clang-format off
    none   = 0, ///< No authentication
    basic  = 1, ///< HTTP Basic authentication
    digest = 2, ///< HTTP Digest authentication
    // clang-format on
};

/**
 * @headerfile <idfxx/http/types>
 * @brief HTTP transport types.
 */
enum class transport : int {
    // clang-format off
    unknown = 0, ///< Unknown transport
    tcp     = 1, ///< Plain TCP (HTTP)
    ssl     = 2, ///< SSL/TLS (HTTPS)
    // clang-format on
};

/**
 * @headerfile <idfxx/http/types>
 * @brief HTTP response status codes.
 *
 * One value per code in the IANA HTTP Status Code Registry (except the unused
 * 306 and 418). Each value equals its status number and is named after its
 * reason phrase. Other codes can be formed with `static_cast<status_code>(n)`.
 */
enum class status_code : int {
    // clang-format off
    continue_                       = 100, ///< 100 Continue
    switching_protocols             = 101, ///< 101 Switching Protocols
    processing                      = 102, ///< 102 Processing
    early_hints                     = 103, ///< 103 Early Hints
    ok                              = 200, ///< 200 OK
    created                         = 201, ///< 201 Created
    accepted                        = 202, ///< 202 Accepted
    non_authoritative_information   = 203, ///< 203 Non-Authoritative Information
    no_content                      = 204, ///< 204 No Content
    reset_content                   = 205, ///< 205 Reset Content
    partial_content                 = 206, ///< 206 Partial Content
    multi_status                    = 207, ///< 207 Multi-Status
    already_reported                = 208, ///< 208 Already Reported
    im_used                         = 226, ///< 226 IM Used
    multiple_choices                = 300, ///< 300 Multiple Choices
    moved_permanently               = 301, ///< 301 Moved Permanently
    found                           = 302, ///< 302 Found
    see_other                       = 303, ///< 303 See Other
    not_modified                    = 304, ///< 304 Not Modified
    use_proxy                       = 305, ///< 305 Use Proxy
    temporary_redirect              = 307, ///< 307 Temporary Redirect
    permanent_redirect              = 308, ///< 308 Permanent Redirect
    bad_request                     = 400, ///< 400 Bad Request
    unauthorized                    = 401, ///< 401 Unauthorized
    payment_required                = 402, ///< 402 Payment Required
    forbidden                       = 403, ///< 403 Forbidden
    not_found                       = 404, ///< 404 Not Found
    method_not_allowed              = 405, ///< 405 Method Not Allowed
    not_acceptable                  = 406, ///< 406 Not Acceptable
    proxy_authentication_required   = 407, ///< 407 Proxy Authentication Required
    request_timeout                 = 408, ///< 408 Request Timeout
    conflict                        = 409, ///< 409 Conflict
    gone                            = 410, ///< 410 Gone
    length_required                 = 411, ///< 411 Length Required
    precondition_failed             = 412, ///< 412 Precondition Failed
    content_too_large               = 413, ///< 413 Content Too Large
    uri_too_long                    = 414, ///< 414 URI Too Long
    unsupported_media_type          = 415, ///< 415 Unsupported Media Type
    range_not_satisfiable           = 416, ///< 416 Range Not Satisfiable
    expectation_failed              = 417, ///< 417 Expectation Failed
    misdirected_request             = 421, ///< 421 Misdirected Request
    unprocessable_content           = 422, ///< 422 Unprocessable Content
    locked                          = 423, ///< 423 Locked
    failed_dependency               = 424, ///< 424 Failed Dependency
    too_early                       = 425, ///< 425 Too Early
    upgrade_required                = 426, ///< 426 Upgrade Required
    precondition_required           = 428, ///< 428 Precondition Required
    too_many_requests               = 429, ///< 429 Too Many Requests
    request_header_fields_too_large = 431, ///< 431 Request Header Fields Too Large
    unavailable_for_legal_reasons   = 451, ///< 451 Unavailable For Legal Reasons
    internal_server_error           = 500, ///< 500 Internal Server Error
    not_implemented                 = 501, ///< 501 Not Implemented
    bad_gateway                     = 502, ///< 502 Bad Gateway
    service_unavailable             = 503, ///< 503 Service Unavailable
    gateway_timeout                 = 504, ///< 504 Gateway Timeout
    http_version_not_supported      = 505, ///< 505 HTTP Version Not Supported
    variant_also_negotiates         = 506, ///< 506 Variant Also Negotiates
    insufficient_storage            = 507, ///< 507 Insufficient Storage
    loop_detected                   = 508, ///< 508 Loop Detected
    not_extended                    = 510, ///< 510 Not Extended
    network_authentication_required = 511, ///< 511 Network Authentication Required
    // clang-format on
};

} // namespace idfxx::http

namespace idfxx {

/**
 * @headerfile <idfxx/http/types>
 * @brief Returns a string representation of an HTTP method.
 *
 * @param m The HTTP method to convert.
 * @return "GET", "POST", etc., or "unknown(N)" for unrecognized values.
 */
[[nodiscard]] std::string to_string(http::method m);

/**
 * @headerfile <idfxx/http/types>
 * @brief Returns a string representation of an HTTP authentication type.
 *
 * @param t The authentication type to convert.
 * @return "NONE", "BASIC", "DIGEST", or "unknown(N)" for unrecognized values.
 */
[[nodiscard]] std::string to_string(http::auth_type t);

/**
 * @headerfile <idfxx/http/types>
 * @brief Returns a string representation of an HTTP transport type.
 *
 * @param t The transport type to convert.
 * @return "UNKNOWN", "TCP", "SSL", or "unknown(N)" for unrecognized values.
 */
[[nodiscard]] std::string to_string(http::transport t);

/** @cond INTERNAL */
namespace http::detail {
// The status number and reason phrase of c (e.g. "404 Not Found"), or nullptr if c is not a listed
// status_code
[[nodiscard]] constexpr const char* status_line(status_code c) noexcept {
    switch (c) {
    case http::status_code::continue_:
        return "100 Continue";
    case http::status_code::switching_protocols:
        return "101 Switching Protocols";
    case http::status_code::processing:
        return "102 Processing";
    case http::status_code::early_hints:
        return "103 Early Hints";
    case http::status_code::ok:
        return "200 OK";
    case http::status_code::created:
        return "201 Created";
    case http::status_code::accepted:
        return "202 Accepted";
    case http::status_code::non_authoritative_information:
        return "203 Non-Authoritative Information";
    case http::status_code::no_content:
        return "204 No Content";
    case http::status_code::reset_content:
        return "205 Reset Content";
    case http::status_code::partial_content:
        return "206 Partial Content";
    case http::status_code::multi_status:
        return "207 Multi-Status";
    case http::status_code::already_reported:
        return "208 Already Reported";
    case http::status_code::im_used:
        return "226 IM Used";
    case http::status_code::multiple_choices:
        return "300 Multiple Choices";
    case http::status_code::moved_permanently:
        return "301 Moved Permanently";
    case http::status_code::found:
        return "302 Found";
    case http::status_code::see_other:
        return "303 See Other";
    case http::status_code::not_modified:
        return "304 Not Modified";
    case http::status_code::use_proxy:
        return "305 Use Proxy";
    case http::status_code::temporary_redirect:
        return "307 Temporary Redirect";
    case http::status_code::permanent_redirect:
        return "308 Permanent Redirect";
    case http::status_code::bad_request:
        return "400 Bad Request";
    case http::status_code::unauthorized:
        return "401 Unauthorized";
    case http::status_code::payment_required:
        return "402 Payment Required";
    case http::status_code::forbidden:
        return "403 Forbidden";
    case http::status_code::not_found:
        return "404 Not Found";
    case http::status_code::method_not_allowed:
        return "405 Method Not Allowed";
    case http::status_code::not_acceptable:
        return "406 Not Acceptable";
    case http::status_code::proxy_authentication_required:
        return "407 Proxy Authentication Required";
    case http::status_code::request_timeout:
        return "408 Request Timeout";
    case http::status_code::conflict:
        return "409 Conflict";
    case http::status_code::gone:
        return "410 Gone";
    case http::status_code::length_required:
        return "411 Length Required";
    case http::status_code::precondition_failed:
        return "412 Precondition Failed";
    case http::status_code::content_too_large:
        return "413 Content Too Large";
    case http::status_code::uri_too_long:
        return "414 URI Too Long";
    case http::status_code::unsupported_media_type:
        return "415 Unsupported Media Type";
    case http::status_code::range_not_satisfiable:
        return "416 Range Not Satisfiable";
    case http::status_code::expectation_failed:
        return "417 Expectation Failed";
    case http::status_code::misdirected_request:
        return "421 Misdirected Request";
    case http::status_code::unprocessable_content:
        return "422 Unprocessable Content";
    case http::status_code::locked:
        return "423 Locked";
    case http::status_code::failed_dependency:
        return "424 Failed Dependency";
    case http::status_code::too_early:
        return "425 Too Early";
    case http::status_code::upgrade_required:
        return "426 Upgrade Required";
    case http::status_code::precondition_required:
        return "428 Precondition Required";
    case http::status_code::too_many_requests:
        return "429 Too Many Requests";
    case http::status_code::request_header_fields_too_large:
        return "431 Request Header Fields Too Large";
    case http::status_code::unavailable_for_legal_reasons:
        return "451 Unavailable For Legal Reasons";
    case http::status_code::internal_server_error:
        return "500 Internal Server Error";
    case http::status_code::not_implemented:
        return "501 Not Implemented";
    case http::status_code::bad_gateway:
        return "502 Bad Gateway";
    case http::status_code::service_unavailable:
        return "503 Service Unavailable";
    case http::status_code::gateway_timeout:
        return "504 Gateway Timeout";
    case http::status_code::http_version_not_supported:
        return "505 HTTP Version Not Supported";
    case http::status_code::variant_also_negotiates:
        return "506 Variant Also Negotiates";
    case http::status_code::insufficient_storage:
        return "507 Insufficient Storage";
    case http::status_code::loop_detected:
        return "508 Loop Detected";
    case http::status_code::not_extended:
        return "510 Not Extended";
    case http::status_code::network_authentication_required:
        return "511 Network Authentication Required";
    default:
        return nullptr;
    }
}
} // namespace http::detail
/** @endcond */

/**
 * @headerfile <idfxx/http/types>
 * @brief Returns a string representation of an HTTP status code.
 *
 * @param c The status code to convert.
 * @return The status number and standard reason phrase for a listed code (e.g. "404 Not Found"),
 *         or just the number (e.g. "599") for any other value.
 */
[[nodiscard]] inline std::string to_string(http::status_code c) {
    if (const char* line = http::detail::status_line(c)) {
        return line;
    }
    return std::to_string(std::to_underlying(c));
}

} // namespace idfxx

#ifdef CONFIG_IDFXX_STD_FORMAT
/** @cond INTERNAL */
#include <algorithm>
#include <format>
namespace std {

template<>
struct formatter<idfxx::http::method> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::http::method m, FormatContext& ctx) const {
        auto s = idfxx::to_string(m);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};

template<>
struct formatter<idfxx::http::auth_type> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::http::auth_type t, FormatContext& ctx) const {
        auto s = idfxx::to_string(t);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};

template<>
struct formatter<idfxx::http::transport> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::http::transport t, FormatContext& ctx) const {
        auto s = idfxx::to_string(t);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};

template<>
struct formatter<idfxx::http::status_code> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::http::status_code v, FormatContext& ctx) const {
        auto s = idfxx::to_string(v);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};

} // namespace std
/** @endcond */
#endif // CONFIG_IDFXX_STD_FORMAT

/** @} */ // end of idfxx_http

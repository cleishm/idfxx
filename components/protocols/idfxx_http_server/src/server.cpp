// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/detail/function_ref.hpp>
#include <idfxx/error>
#include <idfxx/http/detail/server_config.hpp>
#include <idfxx/http/server>
#include <idfxx/sched>

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <esp_http_server.h>
#include <esp_idf_version.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <http_parser.h>
#include <optional>
#include <unistd.h>
#include <utility>
#include <vector>

// Verify errc enum values match ESP-IDF constants
static_assert(
    std::to_underlying(idfxx::http::server::errc::handlers_full) == ESP_ERR_HTTPD_HANDLERS_FULL
);
static_assert(
    std::to_underlying(idfxx::http::server::errc::handler_exists) == ESP_ERR_HTTPD_HANDLER_EXISTS
);
static_assert(
    std::to_underlying(idfxx::http::server::errc::invalid_request) == ESP_ERR_HTTPD_INVALID_REQ
);
static_assert(
    std::to_underlying(idfxx::http::server::errc::result_truncated) == ESP_ERR_HTTPD_RESULT_TRUNC
);
static_assert(std::to_underlying(idfxx::http::server::errc::resp_header) == ESP_ERR_HTTPD_RESP_HDR);
static_assert(std::to_underlying(idfxx::http::server::errc::resp_send) == ESP_ERR_HTTPD_RESP_SEND);
static_assert(std::to_underlying(idfxx::http::server::errc::alloc_mem) == ESP_ERR_HTTPD_ALLOC_MEM);
static_assert(std::to_underlying(idfxx::http::server::errc::task) == ESP_ERR_HTTPD_TASK);

// The method enum uses esp_http_client_method_t values, which differ from the
// http_parser enum (httpd_method_t) used by the HTTP server. Verify and provide
// conversion functions.

// clang-format off
static constexpr httpd_method_t httpd_method_map[] = {
    static_cast<httpd_method_t>(HTTP_GET),         // method::get
    static_cast<httpd_method_t>(HTTP_POST),        // method::post
    static_cast<httpd_method_t>(HTTP_PUT),         // method::put
    static_cast<httpd_method_t>(HTTP_PATCH),       // method::patch
    static_cast<httpd_method_t>(HTTP_DELETE),      // method::delete_
    static_cast<httpd_method_t>(HTTP_HEAD),        // method::head
    static_cast<httpd_method_t>(HTTP_NOTIFY),      // method::notify
    static_cast<httpd_method_t>(HTTP_SUBSCRIBE),   // method::subscribe
    static_cast<httpd_method_t>(HTTP_UNSUBSCRIBE), // method::unsubscribe
    static_cast<httpd_method_t>(HTTP_OPTIONS),     // method::options
    static_cast<httpd_method_t>(HTTP_COPY),        // method::copy
    static_cast<httpd_method_t>(HTTP_MOVE),        // method::move
    static_cast<httpd_method_t>(HTTP_LOCK),        // method::lock
    static_cast<httpd_method_t>(HTTP_UNLOCK),      // method::unlock
    static_cast<httpd_method_t>(HTTP_PROPFIND),    // method::propfind
    static_cast<httpd_method_t>(HTTP_PROPPATCH),   // method::proppatch
    static_cast<httpd_method_t>(HTTP_MKCOL),       // method::mkcol
    static_cast<httpd_method_t>(HTTP_REPORT),      // method::report
};
// clang-format on

static constexpr size_t httpd_method_count = sizeof(httpd_method_map) / sizeof(httpd_method_map[0]);

#ifdef CONFIG_HTTPD_WS_SUPPORT
// Verify ws_frame_type enum values match ESP-IDF constants
static_assert(
    std::to_underlying(idfxx::http::request::ws_frame_type::continuation) == HTTPD_WS_TYPE_CONTINUE
);
static_assert(std::to_underlying(idfxx::http::request::ws_frame_type::text) == HTTPD_WS_TYPE_TEXT);
static_assert(
    std::to_underlying(idfxx::http::request::ws_frame_type::binary) == HTTPD_WS_TYPE_BINARY
);
static_assert(
    std::to_underlying(idfxx::http::request::ws_frame_type::close) == HTTPD_WS_TYPE_CLOSE
);
static_assert(std::to_underlying(idfxx::http::request::ws_frame_type::ping) == HTTPD_WS_TYPE_PING);
static_assert(std::to_underlying(idfxx::http::request::ws_frame_type::pong) == HTTPD_WS_TYPE_PONG);
#endif

namespace {
const char* TAG = "idfxx::httpd";

// Stopping fails only when the stop request cannot be delivered to the server task (e.g. while
// lwIP is out of buffers). The server then keeps running, and the stop is safe to retry. The
// server task may still use the server context, so teardown cannot proceed until the stop
// succeeds.
constexpr int stop_attempts = 10;
constexpr std::chrono::milliseconds stop_retry_delay{50};

httpd_method_t to_httpd_method(idfxx::http::method m) {
    auto idx = static_cast<size_t>(std::to_underlying(m));
    assert(idx < httpd_method_count);
    return httpd_method_map[idx];
}

idfxx::http::method from_httpd_method(unsigned m) {
    // clang-format off
    switch (m) {
    case HTTP_GET:         return idfxx::http::method::get;
    case HTTP_POST:        return idfxx::http::method::post;
    case HTTP_PUT:         return idfxx::http::method::put;
    case HTTP_PATCH:       return idfxx::http::method::patch;
    case HTTP_DELETE:      return idfxx::http::method::delete_;
    case HTTP_HEAD:        return idfxx::http::method::head;
    case HTTP_NOTIFY:      return idfxx::http::method::notify;
    case HTTP_SUBSCRIBE:   return idfxx::http::method::subscribe;
    case HTTP_UNSUBSCRIBE: return idfxx::http::method::unsubscribe;
    case HTTP_OPTIONS:     return idfxx::http::method::options;
    case HTTP_COPY:        return idfxx::http::method::copy;
    case HTTP_MOVE:        return idfxx::http::method::move;
    case HTTP_LOCK:        return idfxx::http::method::lock;
    case HTTP_UNLOCK:      return idfxx::http::method::unlock;
    case HTTP_PROPFIND:    return idfxx::http::method::propfind;
    case HTTP_PROPPATCH:   return idfxx::http::method::proppatch;
    case HTTP_MKCOL:       return idfxx::http::method::mkcol;
    case HTTP_REPORT:      return idfxx::http::method::report;
    default:               return static_cast<idfxx::http::method>(m);
    }
    // clang-format on
}

// error_status holds one status code per httpd_err_code_t value. If ESP-IDF adds
// an error code, add its status code to error_status and to both mappings below,
// then update this count.
static_assert(HTTPD_ERR_CODE_MAX == 13);

httpd_err_code_t to_httpd_err_code(idfxx::http::error_status status) {
    using enum idfxx::http::status_code;
    // clang-format off
    switch (status.code()) {
    case bad_request:                     return HTTPD_400_BAD_REQUEST;
    case unauthorized:                    return HTTPD_401_UNAUTHORIZED;
    case forbidden:                       return HTTPD_403_FORBIDDEN;
    case not_found:                       return HTTPD_404_NOT_FOUND;
    case method_not_allowed:              return HTTPD_405_METHOD_NOT_ALLOWED;
    case request_timeout:                 return HTTPD_408_REQ_TIMEOUT;
    case length_required:                 return HTTPD_411_LENGTH_REQUIRED;
    case content_too_large:               return HTTPD_413_CONTENT_TOO_LARGE;
    case uri_too_long:                    return HTTPD_414_URI_TOO_LONG;
    case request_header_fields_too_large: return HTTPD_431_REQ_HDR_FIELDS_TOO_LARGE;
    case internal_server_error:           return HTTPD_500_INTERNAL_SERVER_ERROR;
    case not_implemented:                 return HTTPD_501_METHOD_NOT_IMPLEMENTED;
    case http_version_not_supported:      return HTTPD_505_VERSION_NOT_SUPPORTED;
    default:                              break;
    }
    // clang-format on
    // error_status only holds the codes above
    assert(false);
    return HTTPD_500_INTERNAL_SERVER_ERROR;
}

idfxx::http::status_code from_httpd_err_code(httpd_err_code_t code) {
    using enum idfxx::http::status_code;
    // clang-format off
    switch (code) {
    case HTTPD_400_BAD_REQUEST:              return bad_request;
    case HTTPD_401_UNAUTHORIZED:             return unauthorized;
    case HTTPD_403_FORBIDDEN:                return forbidden;
    case HTTPD_404_NOT_FOUND:                return not_found;
    case HTTPD_405_METHOD_NOT_ALLOWED:       return method_not_allowed;
    case HTTPD_408_REQ_TIMEOUT:              return request_timeout;
    case HTTPD_411_LENGTH_REQUIRED:          return length_required;
    case HTTPD_413_CONTENT_TOO_LARGE:        return content_too_large;
    case HTTPD_414_URI_TOO_LONG:             return uri_too_long;
    case HTTPD_431_REQ_HDR_FIELDS_TOO_LARGE: return request_header_fields_too_large;
    case HTTPD_500_INTERNAL_SERVER_ERROR:    return internal_server_error;
    case HTTPD_501_METHOD_NOT_IMPLEMENTED:   return not_implemented;
    case HTTPD_505_VERSION_NOT_SUPPORTED:    return http_version_not_supported;
    default:                                 return internal_server_error;
    }
    // clang-format on
}

// The wildcard shape of a route template, or std::nullopt if the template does not end with a
// wildcard or is too short for one. Follows httpd_uri_match_wildcard().
std::optional<idfxx::http::detail::wildcard_shape> wildcard_shape_of(std::string_view tpl) {
    if (!tpl.ends_with('*') && !tpl.ends_with("*?")) {
        return std::nullopt;
    }
    // A '?' before or after the '*' makes the character before the "?*" or "*?" optional
    bool optional_char = tpl.ends_with("?*") || tpl.ends_with('?');
    size_t special = optional_char ? 3 : 1;
    if (tpl.size() < special) {
        return std::nullopt;
    }
    return idfxx::http::detail::wildcard_shape{
        .prefix = tpl.size() - special,
        .optional_char = optional_char,
    };
}
} // namespace

namespace idfxx::http {

// =============================================================================
// Error Category
// =============================================================================

const server::error_category& http_server_category() noexcept {
    static const server::error_category instance{};
    return instance;
}

static std::optional<server::errc> make_errc(esp_err_t e) noexcept {
    switch (e) {
    case ESP_ERR_HTTPD_HANDLERS_FULL:
        return server::errc::handlers_full;
    case ESP_ERR_HTTPD_HANDLER_EXISTS:
        return server::errc::handler_exists;
    case ESP_ERR_HTTPD_INVALID_REQ:
        return server::errc::invalid_request;
    case ESP_ERR_HTTPD_RESULT_TRUNC:
        return server::errc::result_truncated;
    case ESP_ERR_HTTPD_RESP_HDR:
        return server::errc::resp_header;
    case ESP_ERR_HTTPD_RESP_SEND:
        return server::errc::resp_send;
    case ESP_ERR_HTTPD_ALLOC_MEM:
        return server::errc::alloc_mem;
    case ESP_ERR_HTTPD_TASK:
        return server::errc::task;
    default:
        return std::nullopt;
    }
}

std::unexpected<std::error_code> http_server_error(esp_err_t e) {
    if (e == ESP_ERR_NO_MEM || e == ESP_ERR_HTTPD_ALLOC_MEM) {
        idfxx::raise_no_mem();
    }
    return std::unexpected(make_errc(e)
                               .transform([](server::errc ec) {
                                   return std::error_code{
                                       std::to_underlying(ec), http_server_category()
                                   };
                               })
                               .value_or(idfxx::make_error_code(e)));
}

// Runs fn on the server task of the server at handle, and returns its result. Runs fn on the
// calling task if on_server_task is set. Otherwise queues fn to the server task and waits until it
// has run. Fails without running fn if the server task cannot take the request.
static result<void> run_on_server_task(
    httpd_handle_t handle,
    bool on_server_task,
    idfxx::detail::function_ref<result<void>()> fn
) {
    if (on_server_task) {
        return fn();
    }
    // The request lives on this stack, so the wait below has no timeout
    struct work_request {
        idfxx::detail::function_ref<result<void>()> fn;
        result<void> res;
        SemaphoreHandle_t done;
    };
    StaticSemaphore_t done_buffer;
    work_request req{.fn = fn, .res = {}, .done = xSemaphoreCreateBinaryStatic(&done_buffer)};
    esp_err_t err = httpd_queue_work(
        handle,
        [](void* arg) {
            auto* req = static_cast<work_request*>(arg);
            req->res = req->fn();
            xSemaphoreGive(req->done);
        },
        &req
    );
    if (err != ESP_OK) {
        vSemaphoreDelete(req.done);
        ESP_LOGD(TAG, "httpd_queue_work failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }
    xSemaphoreTake(req.done, portMAX_DELAY);
    vSemaphoreDelete(req.done);
    return req.res;
}

const char* server::error_category::name() const noexcept {
    return "http::server::Error";
}

std::string server::error_category::message(int ec) const {
    switch (server::errc(ec)) {
    case server::errc::handlers_full:
        return "All WebSocket route slots are in use";
    case server::errc::handler_exists:
        return "Route or error handler already registered";
    case server::errc::invalid_request:
        return "Invalid or incomplete request, or receiving it failed";
    case server::errc::result_truncated:
        return "Result string truncated";
    case server::errc::resp_header:
        return "Too many response headers, or headers too large";
    case server::errc::resp_send:
        return "Error sending response";
    case server::errc::alloc_mem:
        return "Memory allocation failed";
    case server::errc::task:
        return "Failed to create server task";
    default:
        return esp_err_to_name(static_cast<esp_err_t>(ec));
    }
}

// =============================================================================
// Trampolines
// =============================================================================

// httpd has a fixed table of slots. The server registers one slot that routes requests to the
// routes in server_ctx::handlers, and one slot for each WebSocket route. A WebSocket route needs a
// slot of its own, because httpd answers the WebSocket handshake for a slot before it calls a
// handler, and gives the session the slot's user context. The router slot comes after all other
// slots. httpd keeps the table in the order of registration: it adds a slot at the first free
// place, and when it unregisters a slot, it moves the later slots up.
//
// httpd takes the first slot that matches the path and the method of a request. _match_slot
// matches the router slot to every path. It matches the slot of a WebSocket route to the paths of
// the route, unless an earlier route that takes GET requests also matches the path. httpd takes the
// slot only for a GET request, so the slot then takes a request exactly when the route is the
// first route that matches it. The router slot takes every other request.

namespace {
// The template of the router slot. It is the only empty template, because a route cannot have an
// empty URI.
constexpr const char* router_slot_uri = "";
} // namespace

server::server_ctx*& server::_task_ctx() noexcept {
    // Each server has its own task, so this holds the context of at most one server
    thread_local server_ctx* ctx = nullptr;
    return ctx;
}

bool server::_path_matches(const server_ctx& ctx, const std::string& tpl, std::string_view path) {
    if (ctx.wildcard_uri_match) {
        return httpd_uri_match_wildcard(tpl.c_str(), path.data(), path.size());
    }
    return tpl == path;
}

bool server::handler_record::takes(unsigned m) const noexcept {
    return httpd_method == m || httpd_method == static_cast<unsigned>(HTTP_ANY);
}

const server::handler_record*
server::_first_route(const server_ctx& ctx, unsigned httpd_method, std::string_view path) {
    auto it = std::ranges::find_if(ctx.handlers, [&](const handler_record& r) {
        return r.takes(httpd_method) && _path_matches(ctx, r.uri, path);
    });
    return it != ctx.handlers.end() ? &*it : nullptr;
}

bool server::_match_slot(const char* tpl, const char* path, size_t len) {
    if (tpl[0] == '\0') {
        return true;
    }
#ifdef CONFIG_HTTPD_WS_SUPPORT
    // httpd matches slots only on the server task, where the context is set
    const server_ctx* ctx = _task_ctx();
    if (!ctx) {
        return false;
    }
    // Most paths do not match the slot's own template, which ends the check early
    std::string_view t{tpl};
    std::string_view p{path, len};
    if (ctx->wildcard_uri_match ? !httpd_uri_match_wildcard(tpl, path, len) : t != p) {
        return false;
    }
    // A WebSocket route takes only GET requests
    const handler_record* first = _first_route(*ctx, HTTP_GET, p);
    return first && first->is_websocket && first->uri == t;
#else
    return false;
#endif
}

#ifdef CONFIG_HTTPD_WS_SUPPORT
esp_err_t server::_ws_slot_trampoline(httpd_req_t* req) {
    const auto& record = *static_cast<handler_record*>(req->user_ctx);
    // Only the record of an unregistered WebSocket route has no handler. The sessions of the route
    // still point to the record. Returning an error makes httpd close the session.
    if (!record.handler) {
        ESP_LOGD(
            TAG,
            "Frame for an unregistered WebSocket route; closing connection %d",
            httpd_req_to_sockfd(req)
        );
        return ESP_FAIL;
    }
    request r{req};
    return _call_handler(r, record);
}
#endif

esp_err_t server::_route_trampoline(httpd_req_t* req) {
    auto& ctx = *static_cast<server_ctx*>(req->user_ctx);
    request r{req};
    auto path = r.path();
    if (const handler_record* record =
            _first_route(ctx, static_cast<unsigned>(req->method), path)) {
        return _call_handler(r, *record);
    }
    // As in httpd, the error is 405 if a route matches the path but no route matches the method
    bool path_found = std::ranges::any_of(ctx.handlers, [&](const handler_record& record) {
        return _path_matches(ctx, record.uri, path);
    });
    auto status = path_found ? status_code::method_not_allowed : status_code::not_found;
    ESP_LOGD(TAG, "No handler for %s: %d", req->uri, std::to_underlying(status));
    return _respond_error(r, *error_status::from(status));
}

esp_err_t server::_respond_error(request& r, error_status status) {
    // On failure the request is marked to close the connection
    (void)_handle_error(r, status);
    return r._close_connection ? ESP_FAIL : ESP_OK;
}

esp_err_t server::_call_handler(request& r, const handler_record& record) {
    // The call holds its own reference to the handler. A handler that unregisters its own route
    // then stays alive until it returns.
    auto handler = record.handler;
    r._wildcard_shape = record.wildcard;
    // The handler can unregister its own route and so erase the record. The record is not used
    // after this call.
    auto res =
        idfxx::invoke_guarded(TAG, "Handler for", r._req->uri, [&] { return (*handler)(r); });
    if (!res) {
        auto msg = res.error().message();
        ESP_LOGD(TAG, "Route handler for %s returned error: %s", r._req->uri, msg.c_str());
        return ESP_FAIL;
    }
#ifdef CONFIG_HTTPD_WS_SUPPORT
    // Unread payload would be parsed as the next frame header, so the
    // connection cannot be used further. Returning an error makes httpd close it.
    if (r._ws_payload_unread) {
        ESP_LOGW(
            TAG,
            "WebSocket handler left frame payload unread; closing connection %d",
            httpd_req_to_sockfd(r._req)
        );
        return ESP_FAIL;
    }
#endif
    // An error response sent with try_handle_error() requires the connection
    // to close. Returning an error makes httpd close it.
    if (r._close_connection) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t server::_session_open_trampoline(httpd_handle_t hd, int sockfd) {
    auto* ctx = static_cast<server_ctx*>(httpd_get_global_user_ctx(hd));
    if (ctx && ctx->on_session_open) {
        auto res = idfxx::invoke_guarded(TAG, "Session open handler", [&] {
            return ctx->on_session_open(sockfd);
        });
        if (!res) {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

void server::_session_close_trampoline(httpd_handle_t hd, int sockfd) {
    auto* ctx = static_cast<server_ctx*>(httpd_get_global_user_ctx(hd));
    if (ctx && ctx->on_session_close) {
        // An exception is logged and otherwise ignored
        (void)idfxx::invoke_guarded(TAG, "Session close handler", [&] {
            ctx->on_session_close(sockfd);
        });
    }
#ifdef CONFIG_HTTPD_WS_SUPPORT
    if (ctx) {
        // Erases a retired record once the last session that may point to it has closed. A record
        // retired without a list of sessions is kept until the server is destroyed.
        ctx->retired_handlers.remove_if([&](handler_record& r) {
            return std::erase(r.open_ws_fds, sockfd) > 0 && r.open_ws_fds.empty();
        });
    }
#endif
    // A custom close_fn replaces the server's own close of the socket, so it must be closed here.
    ::close(sockfd);
}

// =============================================================================
// Server Lifecycle
// =============================================================================

result<httpd_handle_t> server::_start_server(const config& cfg, server_ctx* ctx) {
    httpd_config_t httpd_cfg = HTTPD_DEFAULT_CONFIG();
    if (auto res = _populate_httpd_config(httpd_cfg, cfg, ctx); !res) {
        return error(res.error());
    }
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
    struct ifreq ifr{};
    if (auto res = _populate_bind_to_device(httpd_cfg, cfg.bind_to_device, ifr); !res) {
        return error(res.error());
    }
#endif

    httpd_handle_t handle = nullptr;
    esp_err_t err = httpd_start(&handle, &httpd_cfg);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }
    if (auto res = _finish_start(handle, *ctx); !res) {
        _stop_server(handle, httpd_stop);
        return error(res.error());
    }
    return handle;
}

result<void> server::_finish_start(httpd_handle_t handle, server_ctx& ctx) {
    // The server task is not known yet, so the call always queues the work and waits for it
    return run_on_server_task(handle, false, [&]() -> result<void> {
        _task_ctx() = &ctx;
        esp_err_t err = _register_router_slot(handle, ctx);
        if (err != ESP_OK) {
            return http_server_error(err);
        }
        return {};
    });
}

esp_err_t server::_register_router_slot(httpd_handle_t handle, server_ctx& ctx) {
    httpd_uri_t uri_def{};
    uri_def.uri = router_slot_uri;
    uri_def.method = static_cast<httpd_method_t>(HTTP_ANY);
    uri_def.handler = _route_trampoline;
    uri_def.user_ctx = &ctx;
    esp_err_t err = httpd_register_uri_handler(handle, &uri_def);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Registering the router slot failed: %s", esp_err_to_name(err));
    }
    return err;
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
result<void> server::_populate_bind_to_device(
    struct httpd_config& httpd_cfg,
    std::optional<std::string_view> name,
    struct ifreq& ifr
) {
    if (!name) {
        return {};
    }
    if (name->size() >= sizeof(ifr.ifr_name)) {
        return error(idfxx::errc::invalid_arg);
    }
    ifr = {};
    std::memcpy(ifr.ifr_name, name->data(), name->size());
    httpd_cfg.if_name = &ifr;
    return {};
}
#endif

result<server> server::make(config cfg) {
    // The session callbacks are in the context before the server starts, so that the server task
    // can call them from the first session
    auto ctx = std::make_unique<server_ctx>();
    ctx->on_session_open = std::move(cfg.on_session_open);
    ctx->on_session_close = std::move(cfg.on_session_close);

    return _start_server(cfg, ctx.get()).transform([&](auto handle) {
        return server{handle, std::move(ctx), httpd_stop};
    });
}

server::server(httpd_handle_t handle, std::unique_ptr<server_ctx> ctx, stop_fn_type stop_fn)
    : _handle(handle)
    , _stop_fn(stop_fn)
    , _ctx(std::move(ctx)) {}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
server::server(config cfg)
    : _handle(nullptr)
    , _stop_fn(httpd_stop)
    , _ctx(std::make_unique<server_ctx>()) {
    // The session callbacks are in the context before the server starts, so that the server task
    // can call them from the first session
    _ctx->on_session_open = std::move(cfg.on_session_open);
    _ctx->on_session_close = std::move(cfg.on_session_close);
    _handle = unwrap(_start_server(cfg, _ctx.get()));
}
#endif

server::~server() {
    _stop();
}

// The server task uses only the context, which does not move. As a result, a move does not change
// anything that the server task reads.
server::server(server&& other) noexcept
    : _handle(std::exchange(other._handle, nullptr))
    , _stop_fn(std::exchange(other._stop_fn, nullptr))
    , _ctx(std::move(other._ctx)) {}

server& server::operator=(server&& other) noexcept {
    if (this != &other) {
        // The server task of the replaced server uses its context until the server stops
        _stop();
        _handle = std::exchange(other._handle, nullptr);
        _stop_fn = std::exchange(other._stop_fn, nullptr);
        _ctx = std::move(other._ctx);
    }
    return *this;
}

void server::_stop() noexcept {
    if (_handle == nullptr) {
        return;
    }
    _stop_server(_handle, _stop_fn);
    _handle = nullptr;
}

void server::_stop_server(httpd_handle_t handle, stop_fn_type stop_fn) noexcept {
    for (int attempt = 1;; ++attempt) {
        esp_err_t err = stop_fn(handle);
        if (err == ESP_OK) {
            return;
        }
        if (attempt == stop_attempts) {
            ESP_LOGE(
                TAG,
                "Failed to stop server after %d attempts (%s); aborting",
                attempt,
                esp_err_to_name(err)
            );
            abort();
        }
        ESP_LOGW(
            TAG,
            "Failed to stop server (attempt %d of %d): %s; retrying",
            attempt,
            stop_attempts,
            esp_err_to_name(err)
        );
        idfxx::delay(stop_retry_delay);
    }
}

// =============================================================================
// Handler Registration
// =============================================================================

#ifdef CONFIG_HTTPD_WS_SUPPORT
result<void>
server::_register_ws_slot(httpd_handle_t handle, server_ctx& ctx, handler_record& record) {
    // The new record is already in ctx.handlers
    auto ws_routes = std::ranges::count_if(ctx.handlers, &handler_record::is_websocket);
    if (static_cast<size_t>(ws_routes) > ctx.max_ws_routes) {
        ESP_LOGD(TAG, "No slot left for the WebSocket route %s", record.uri.c_str());
        return http_server_error(ESP_ERR_HTTPD_HANDLERS_FULL);
    }

    httpd_uri_t uri_def{};
    uri_def.uri = record.uri.c_str();
    uri_def.method = static_cast<httpd_method_t>(record.httpd_method);
    uri_def.handler = _ws_slot_trampoline;
    uri_def.user_ctx = &record;
    uri_def.is_websocket = true;
    uri_def.handle_ws_control_frames = record.handle_ws_control_frames;
    if (!record.supported_subprotocol.empty()) {
        uri_def.supported_subprotocol = record.supported_subprotocol.c_str();
    }

    // httpd adds a slot after the last slot, and the router slot must stay last. The router slot
    // is moved after the new slot. Its template differs from every other template, so the
    // unregistration cannot fail. The table has room for the router slot again, because a
    // WebSocket route that does not fit has been rejected above, and httpd rejects any slot that
    // is registered through idf_handle(): the router slot matches every path for every method.
    (void)httpd_unregister_uri_handler(
        handle, router_slot_uri, static_cast<httpd_method_t>(HTTP_ANY)
    );
    esp_err_t err = httpd_register_uri_handler(handle, &uri_def);
    if (_register_router_slot(handle, ctx) != ESP_OK) {
        // Only a failed allocation leaves the router slot out. Without it, the server would
        // answer no request.
        ESP_LOGE(TAG, "Failed to register the router slot again; aborting");
        abort();
    }
    if (err != ESP_OK) {
        ESP_LOGD(
            TAG,
            "httpd_register_uri_handler failed for %s: %s",
            record.uri.c_str(),
            esp_err_to_name(err)
        );
        return http_server_error(err);
    }
    return {};
}
#endif

result<void> server::_try_register(unsigned httpd_method, std::string uri, handler_type handler) {
    if (!_handle) {
        return error(idfxx::errc::invalid_state);
    }

    auto wildcard = _ctx->wildcard_uri_match ? wildcard_shape_of(uri) : std::nullopt;
    return _add_handler(
        handler_record{
            .uri = std::move(uri),
            .httpd_method = httpd_method,
            .handler = std::make_shared<handler_type>(std::move(handler)),
            .wildcard = wildcard,
        }
    );
}

result<void> server::_add_handler(handler_record record) {
    // The router slot has the only empty template
    if (record.uri.empty()) {
        return error(idfxx::errc::invalid_arg);
    }
    // Only the server task changes the handler records and httpd's handler table, because it reads
    // them while it handles requests. The work uses the handle and the context, and not this
    // object.
    auto handle = _handle;
    auto& ctx = *_ctx;
    return run_on_server_task(handle, _task_ctx() == &ctx, [&]() -> result<void> {
        // As in httpd, a route already exists if its template matches the new template as a path,
        // and it takes the new route's method or any method
        if (_first_route(ctx, record.httpd_method, record.uri)) {
            ESP_LOGD(
                TAG,
                "Route %s for method %u is already registered",
                record.uri.c_str(),
                record.httpd_method
            );
            return http_server_error(ESP_ERR_HTTPD_HANDLER_EXISTS);
        }

        ctx.handlers.push_back(std::move(record));
#ifdef CONFIG_HTTPD_WS_SUPPORT
        if (ctx.handlers.back().is_websocket) {
            if (auto res = _register_ws_slot(handle, ctx, ctx.handlers.back()); !res) {
                ctx.handlers.pop_back();
                return res;
            }
        }
#endif
        return {};
    });
}

result<void> server::try_on(enum method m, std::string uri, handler_type handler) {
    return _try_register(to_httpd_method(m), std::move(uri), std::move(handler));
}

result<void> server::try_on_any(std::string uri, handler_type handler) {
    return _try_register(static_cast<unsigned>(HTTP_ANY), std::move(uri), std::move(handler));
}

result<void> server::try_unregister_handler(enum method m, std::string_view uri) {
    return _try_unregister(to_httpd_method(m), uri);
}

result<void> server::try_unregister_any(std::string_view uri) {
    return _try_unregister(static_cast<unsigned>(HTTP_ANY), uri);
}

result<void> server::_try_unregister(unsigned hm, std::string_view uri) {
    if (!_handle) {
        return error(idfxx::errc::invalid_state);
    }

    std::string uri_str{uri};
    // Only the server task changes the handler records and httpd's handler table, because it reads
    // them while it handles requests. The work uses the handle and the context, and not this
    // object.
    auto handle = _handle;
    auto& ctx = *_ctx;
    auto unregister = [&]() -> result<void> {
        auto it = std::ranges::find_if(ctx.handlers, [&](const handler_record& r) {
            return r.uri == uri_str && r.httpd_method == hm;
        });
        if (it == ctx.handlers.end()) {
            ESP_LOGD(TAG, "No route %s for method %u", uri_str.c_str(), hm);
            return http_server_error(ESP_ERR_NOT_FOUND);
        }
#ifdef CONFIG_HTTPD_WS_SUPPORT
        if (it->is_websocket) {
            esp_err_t err = httpd_unregister_uri_handler(
                handle, uri_str.c_str(), static_cast<httpd_method_t>(hm)
            );
            if (err != ESP_OK) {
                ESP_LOGD(TAG, "httpd_unregister_uri_handler failed: %s", esp_err_to_name(err));
                return http_server_error(err);
            }
            if (_retire_ws_handler(handle, ctx, it)) {
                return {};
            }
        }
#endif
        ctx.handlers.erase(it);
        return {};
    };
    return run_on_server_task(handle, _task_ctx() == &ctx, unregister);
}

#ifdef CONFIG_HTTPD_WS_SUPPORT
bool server::_retire_ws_handler(
    httpd_handle_t handle,
    server_ctx& ctx,
    std::list<handler_record>::iterator it
) {
    // Each WebSocket session of the route holds a pointer to the record. httpd does not tell which
    // route a session belongs to, so every open WebSocket session of the server is listed. The
    // list must have room for max_open_sockets sessions, and httpd keeps max_open_sockets below
    // CONFIG_LWIP_MAX_SOCKETS.
    std::vector<int> fds(CONFIG_LWIP_MAX_SOCKETS);
    size_t count = fds.size();
    if (httpd_get_client_list(handle, &count, fds.data()) == ESP_OK) {
        fds.resize(count);
        std::erase_if(fds, [&](int fd) {
            return httpd_ws_get_fd_info(handle, fd) != HTTPD_WS_CLIENT_WEBSOCKET;
        });
        if (fds.empty()) {
            return false;
        }
    } else {
        // Without a list of sessions, the record is kept until the server is destroyed
        ESP_LOGD(TAG, "httpd_get_client_list failed; keeping the handler record");
        fds.clear();
    }

    // Unless the handler is running and unregisters its own route, releasing the record's
    // reference destroys the handler and its captured state
    it->handler.reset();
    it->open_ws_fds = std::move(fds);
    ctx.retired_handlers.splice(ctx.retired_handlers.end(), ctx.handlers, it);
    return true;
}
#endif

// =============================================================================
// Error Handlers
// =============================================================================

result<void> server::try_on_error(error_status status, error_handler_type handler) {
    if (!_handle) {
        return error(idfxx::errc::invalid_state);
    }
    if (!handler) {
        return error(idfxx::errc::invalid_arg);
    }
    auto idf_code = to_httpd_err_code(status);
    auto shared = std::make_shared<error_handler_type>(std::move(handler));
    // Only the server task changes the error handlers and httpd's error handler table, because it
    // reads them while it handles requests. The work uses the handle and the context, and not this
    // object.
    auto handle = _handle;
    auto& ctx = *_ctx;
    return run_on_server_task(handle, _task_ctx() == &ctx, [&]() -> result<void> {
        auto& slot = ctx.error_handlers[idf_code];
        if (slot) {
            return http_server_error(ESP_ERR_HTTPD_HANDLER_EXISTS);
        }

        // Stored first, so the handler is in place before httpd can call the trampoline
        slot = std::move(shared);
        auto trampoline = [](httpd_req_t* req, httpd_err_code_t code) -> esp_err_t {
            request r{req};
            // Only codes that map from httpd_err_code_t are produced, so this always holds a value
            auto status = error_status::from(from_httpd_err_code(code));
            return _respond_error(r, *status);
        };
        esp_err_t err = httpd_register_err_handler(handle, idf_code, trampoline);
        if (err != ESP_OK) {
            ESP_LOGD(TAG, "httpd_register_err_handler failed: %s", esp_err_to_name(err));
            slot = nullptr;
            return http_server_error(err);
        }
        return {};
    });
}

result<void> server::try_unregister_error_handler(error_status status) {
    if (!_handle) {
        return error(idfxx::errc::invalid_state);
    }
    auto idf_code = to_httpd_err_code(status);
    // Only the server task changes the error handlers and httpd's error handler table, because it
    // reads them while it handles requests. The work uses the handle and the context, and not this
    // object.
    auto handle = _handle;
    auto& ctx = *_ctx;
    return run_on_server_task(handle, _task_ctx() == &ctx, [&]() -> result<void> {
        auto& slot = ctx.error_handlers[idf_code];
        if (!slot) {
            return http_server_error(ESP_ERR_NOT_FOUND);
        }

        // Unset first, so httpd no longer calls the trampoline once the handler is cleared
        esp_err_t err = httpd_register_err_handler(handle, idf_code, nullptr);
        if (err != ESP_OK) {
            ESP_LOGD(TAG, "httpd_register_err_handler (unset) failed: %s", esp_err_to_name(err));
            return http_server_error(err);
        }
        slot = nullptr;
        return {};
    });
}

result<void> server::_handle_error(request& req, error_status status) {
    static_assert(_httpd_err_code_count == HTTPD_ERR_CODE_MAX);

    auto idf_code = to_httpd_err_code(status);
    auto* ctx = static_cast<server_ctx*>(httpd_get_global_user_ctx(req._req->handle));
    if (ctx) {
        // The call holds its own reference to the handler. A handler that unregisters or replaces
        // the handler for its own status then stays alive until it returns.
        if (auto handler = ctx->error_handlers[idf_code]) {
            auto res = idfxx::invoke_guarded(TAG, "Error handler for", req._req->uri, [&] {
                return (*handler)(req, status.code());
            });
            if (!res) {
                auto msg = res.error().message();
                ESP_LOGD(
                    TAG,
                    "Error handler for %d returned error: %s",
                    std::to_underlying(status.code()),
                    msg.c_str()
                );
                req._close_connection = true;
            }
            // httpd always closes the connection after an internal server error
            if (status.code() == status_code::internal_server_error) {
                req._close_connection = true;
            }
            return {};
        }
    }

    req._close_connection = true;
    esp_err_t err = httpd_resp_send_err(req._req, idf_code, nullptr);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "httpd_resp_send_err failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }
    return {};
}

#ifdef CONFIG_HTTPD_WS_SUPPORT
result<void> server::try_on_ws(std::string uri, handler_type handler, ws_config ws_cfg) {
    if (!_handle) {
        return error(idfxx::errc::invalid_state);
    }

    return _add_handler(
        handler_record{
            .uri = std::move(uri),
            .httpd_method = to_httpd_method(method::get),
            .handler = std::make_shared<handler_type>(std::move(handler)),
            .is_websocket = true,
            .handle_ws_control_frames = ws_cfg.handle_control_frames,
            .supported_subprotocol = std::move(ws_cfg.supported_subprotocol),
        }
    );
}
#endif

// =============================================================================
// Session Control
// =============================================================================

result<void> server::try_close_session(int sockfd) {
    if (!_handle) {
        return error(idfxx::errc::invalid_state);
    }
    esp_err_t err = httpd_sess_trigger_close(_handle, sockfd);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "httpd_sess_trigger_close failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }
    return {};
}

// =============================================================================
// Request Properties
// =============================================================================

enum method request::method() const {
    return from_httpd_method(static_cast<unsigned>(_req->method));
}

std::string_view request::uri() const {
    return _req->uri;
}

std::string_view request::path() const {
    // Parsed as httpd parses it, so the path is the part that httpd matched against the routes
    std::string_view uri = _req->uri;
    http_parser_url url;
    http_parser_url_init(&url);
    if (http_parser_parse_url(uri.data(), uri.size(), _req->method == HTTP_CONNECT, &url) != 0 ||
        !(url.field_set & (1 << UF_PATH))) {
        return {};
    }
    return uri.substr(url.field_data[UF_PATH].off, url.field_data[UF_PATH].len);
}

std::optional<std::string_view> request::wildcard() const {
    if (!_wildcard_shape) {
        return std::nullopt;
    }
    // The router has matched the path against the route, so only the wildcard's start is found
    // here. A path shorter than the exact part does not match.
    auto p = path();
    if (p.size() < _wildcard_shape->prefix) {
        return std::nullopt;
    }
    size_t start = _wildcard_shape->prefix;
    if (_wildcard_shape->optional_char && p.size() > start) {
        ++start;
    }
    return p.substr(start);
}

size_t request::content_length() const {
    return _req->content_len;
}

int request::socket_fd() const {
    return httpd_req_to_sockfd(_req);
}

// =============================================================================
// Headers
// =============================================================================

std::optional<std::string> request::header(std::string_view field) const {
    std::string field_str{field};
    size_t len = httpd_req_get_hdr_value_len(_req, field_str.c_str());
    if (len == 0) {
        return std::nullopt;
    }
    std::string value(len, '\0');
    esp_err_t err = httpd_req_get_hdr_value_str(_req, field_str.c_str(), value.data(), len + 1);
    if (err != ESP_OK) {
        return std::nullopt;
    }
    return value;
}

// =============================================================================
// Query String
// =============================================================================

std::optional<std::string> request::query_string() const {
    size_t len = httpd_req_get_url_query_len(_req);
    if (len == 0) {
        return std::nullopt;
    }
    std::string query(len, '\0');
    esp_err_t err = httpd_req_get_url_query_str(_req, query.data(), len + 1);
    if (err != ESP_OK) {
        return std::nullopt;
    }
    return query;
}

std::optional<std::string> request::query_param(std::string_view key) const {
    if (!_query_fetched) {
        _query_cache = query_string();
        _query_fetched = true;
    }
    if (!_query_cache) {
        return std::nullopt;
    }
    std::string key_str{key};
    char value[256];
    esp_err_t err =
        httpd_query_key_value(_query_cache->c_str(), key_str.c_str(), value, sizeof(value));
    if (err != ESP_OK) {
        return std::nullopt;
    }
    return std::string(value);
}

// =============================================================================
// Request Body
// =============================================================================

result<size_t> request::try_read(byte_span buf) {
    // httpd rejects a null buffer, which an empty view may have. Once the whole body has been
    // read, httpd returns 0 without receiving.
    if (buf.empty() || _body_received >= _req->content_len) {
        return 0;
    }
    int ret = httpd_req_recv(_req, reinterpret_cast<char*>(buf.data()), buf.size());
    if (ret < 0) {
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
            return error(idfxx::errc::timeout);
        }
        return http_server_error(ESP_ERR_HTTPD_INVALID_REQ);
    }
    if (ret == 0) {
        // Body remains, so the peer closed the connection before sending all of it
        ESP_LOGD(
            TAG,
            "Request body ended after %zu of %zu bytes",
            _body_received,
            static_cast<size_t>(_req->content_len)
        );
        return http_server_error(ESP_ERR_HTTPD_INVALID_REQ);
    }
    _body_received += static_cast<size_t>(ret);
    return static_cast<size_t>(ret);
}

result<size_t> request::try_read(std::span<char> buf) {
    return try_read(byte_span{std::as_writable_bytes(buf)});
}

result<std::string> request::try_read_body() {
    size_t len = _req->content_len - std::min(_body_received, _req->content_len);
    std::string body(len, '\0');
    size_t received = 0;
    while (received < len) {
        auto n = try_read(std::span<char>{body}.subspan(received));
        if (!n) {
            return error(n.error());
        }
        if (*n == 0) {
            break;
        }
        received += *n;
    }
    body.resize(received);
    return body;
}

// =============================================================================
// Response Setup
// =============================================================================

namespace {

// Text for the status line or a header value. A line break would split the response. A null
// character would truncate the C string that httpd receives.
bool valid_header_text(std::string_view text) {
    return text.find_first_of(std::string_view{"\r\n\0", 3}) == std::string_view::npos;
}

// A header name: a token (RFC 9110, section 5.6.2).
bool valid_header_name(std::string_view name) {
    constexpr std::string_view token_chars = "0123456789"
                                             "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                             "abcdefghijklmnopqrstuvwxyz"
                                             "!#$%&'*+-.^_`|~";
    return !name.empty() && name.find_first_not_of(token_chars) == std::string_view::npos;
}

} // namespace

result<void> request::try_set_status(std::string_view status) {
    if (!valid_header_text(status)) {
        return error(idfxx::errc::invalid_arg);
    }
    _status_str.assign(status);
    httpd_resp_set_status(_req, _status_str.c_str());
    return {};
}

const char* request::_status_line(status_code code) {
    if (const char* line = detail::status_line(code)) {
        return line;
    }
    // The status line needs the space after the code even without a reason phrase (RFC 9112)
    _status_str = std::to_string(std::to_underlying(code));
    _status_str.push_back(' ');
    return _status_str.c_str();
}

void request::set_status(status_code code) {
    assert(std::to_underlying(code) >= 100 && std::to_underlying(code) <= 999);
    httpd_resp_set_status(_req, _status_line(code));
}

result<void> request::try_set_content_type(std::string_view content_type) {
    if (!valid_header_text(content_type)) {
        return error(idfxx::errc::invalid_arg);
    }
    _content_type.assign(content_type);
    httpd_resp_set_type(_req, _content_type.c_str());
    return {};
}

result<void> request::try_set_header(std::string_view field, std::string_view value) {
    if (!valid_header_name(field) || !valid_header_text(value)) {
        return error(idfxx::errc::invalid_arg);
    }
    // httpd keeps the pointers until the response is sent, so the strings must not move.
    auto& [f, v] = _resp_headers.emplace_back(field, value);
    if (auto err = httpd_resp_set_hdr(_req, f.c_str(), v.c_str()); err != ESP_OK) {
        _resp_headers.pop_back();
        return http_server_error(err);
    }
    return {};
}

// =============================================================================
// Response Sending
// =============================================================================

result<void> request::try_send(std::string_view body) {
    return try_send(byte_view{std::as_bytes(std::span{body})});
}

result<void> request::try_send(byte_view body) {
    esp_err_t err = httpd_resp_send(
        _req, reinterpret_cast<const char*>(body.data()), static_cast<ssize_t>(body.size())
    );
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "httpd_resp_send failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }
    return {};
}

result<void> request::try_send_chunk(std::string_view chunk) {
    return try_send_chunk(byte_view{std::as_bytes(std::span{chunk})});
}

result<void> request::try_send_chunk(byte_view chunk) {
    // A zero-length chunk is the terminator, which only try_end_chunked() sends
    if (chunk.empty()) {
        return {};
    }
    esp_err_t err = httpd_resp_send_chunk(
        _req, reinterpret_cast<const char*>(chunk.data()), static_cast<ssize_t>(chunk.size())
    );
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "httpd_resp_send_chunk failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }
    return {};
}

result<void> request::try_end_chunked() {
    esp_err_t err = httpd_resp_send_chunk(_req, nullptr, 0);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "httpd_resp_send_chunk (end) failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }
    return {};
}

result<void> request::try_send_error(status_code code, std::string_view message) {
    // A status code has three digits. A response with a 1xx, 204 or 304 code must not have a body
    // (RFC 9110, section 6.4.1), so the codes below 200 are rejected too.
    auto value = std::to_underlying(code);
    if (value < 200 || value > 999 || value == 204 || value == 304) {
        return error(idfxx::errc::invalid_arg);
    }
    // httpd reads the message as a C string
    std::string msg_str{message};
    esp_err_t err;
    if (auto status = error_status::from(code)) {
        // Without a message, httpd sends its default text for the code
        err = httpd_resp_send_err(
            _req, to_httpd_err_code(*status), message.empty() ? nullptr : msg_str.c_str()
        );
    } else {
        // httpd takes the length of the message with strlen(), so it must not be null
        err = httpd_resp_send_custom_err(_req, _status_line(code), msg_str.c_str());
    }
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Sending error response failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }
    return {};
}

// =============================================================================
// Error Handling
// =============================================================================

result<void> request::try_handle_error(error_status status) {
    return server::_handle_error(*this, status);
}

// =============================================================================
// WebSocket
// =============================================================================

#ifdef CONFIG_HTTPD_WS_SUPPORT
result<request::ws_frame> request::try_ws_recv(byte_span buf) {
    httpd_ws_frame_t ws_pkt{};
    ws_pkt.type = HTTPD_WS_TYPE_TEXT;

    // First call with zero length to get the frame info
    esp_err_t err = httpd_ws_recv_frame(_req, &ws_pkt, 0);
    if (err != ESP_OK) {
        // Part of the header may have been received, so the position in the
        // stream is unknown. Have the trampoline close the connection
        _ws_payload_unread = true;
        ESP_LOGD(TAG, "httpd_ws_recv_frame (header) failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }

    // With len == 0, a second call would parse the next frame's header
    if (ws_pkt.len == 0) {
        return ws_frame{
            .type = static_cast<ws_frame_type>(ws_pkt.type),
            .final = ws_pkt.final,
            .data = buf.first(0),
        };
    }

    if (ws_pkt.len > buf.size()) {
        // The payload stays unread and would be parsed as the next frame
        // header, so have the trampoline close the connection
        _ws_payload_unread = true;
        ESP_LOGD(
            TAG, "WebSocket frame of %zu bytes exceeds the %zu-byte buffer", ws_pkt.len, buf.size()
        );
        return error(idfxx::errc::invalid_size);
    }

    ws_pkt.payload = reinterpret_cast<uint8_t*>(buf.data());
    err = httpd_ws_recv_frame(_req, &ws_pkt, ws_pkt.len);
    if (err != ESP_OK) {
        // Part of the payload may have been received, so the position in the
        // stream is unknown. Have the trampoline close the connection
        _ws_payload_unread = true;
        ESP_LOGD(TAG, "httpd_ws_recv_frame (payload) failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }

    return ws_frame{
        .type = static_cast<ws_frame_type>(ws_pkt.type),
        .final = ws_pkt.final,
        .data = buf.first(ws_pkt.len),
    };
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
result<request::ws_frame_reader> request::try_ws_recv_begin() {
    // A second header read would take payload or a later frame as a header.
    // Retrying after a partially received header would do the same.
    if (_ws_frame_begun) {
        return error(idfxx::errc::invalid_state);
    }

    _ws_frame_begun = true;

    httpd_ws_frame_t ws_pkt{};
    // With len == 0 and max_len == 0, only the frame header is received
    esp_err_t err = httpd_ws_recv_frame_part(_req, &ws_pkt, 0);
    if (err != ESP_OK) {
        // Part of the header may have been received, so the position in the
        // stream is unknown. Have the trampoline close the connection
        _ws_payload_unread = true;
        ESP_LOGD(TAG, "httpd_ws_recv_frame_part (header) failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }

    return ws_frame_reader{
        *this, static_cast<ws_frame_type>(ws_pkt.type), ws_pkt.final, ws_pkt.len
    };
}

request::ws_frame_reader::ws_frame_reader(ws_frame_reader&& other) noexcept
    : _req(std::exchange(other._req, nullptr))
    , _type(other._type)
    , _final(other._final)
    , _failed(other._failed)
    , _size(other._size)
    , _remaining(other._remaining) {}

request::ws_frame_reader& request::ws_frame_reader::operator=(ws_frame_reader&& other) noexcept {
    if (this != &other) {
        _flag_if_unread();
        _req = std::exchange(other._req, nullptr);
        _type = other._type;
        _final = other._final;
        _failed = other._failed;
        _size = other._size;
        _remaining = other._remaining;
    }
    return *this;
}

request::ws_frame_reader::~ws_frame_reader() {
    _flag_if_unread();
}

void request::ws_frame_reader::_flag_if_unread() const noexcept {
    if (_req && _remaining > 0) {
        _req->_ws_payload_unread = true;
    }
}

result<byte_span> request::ws_frame_reader::try_read(byte_span buf) {
    if (!_req || _failed) {
        return error(idfxx::errc::invalid_state);
    }
    // Never call into httpd once the payload is consumed: with nothing left
    // (in particular for an empty frame) it would receive the next header.
    if (_remaining == 0) {
        return buf.first(0);
    }
    if (buf.empty()) {
        return error(idfxx::errc::invalid_arg);
    }

    // httpd keeps the partial-read position in the frame struct. A nonzero
    // len means that the header has already been received.
    httpd_ws_frame_t ws_pkt{};
    ws_pkt.type = static_cast<httpd_ws_type_t>(_type);
    ws_pkt.final = _final;
    ws_pkt.payload = reinterpret_cast<uint8_t*>(buf.data());
    ws_pkt.len = _size;
    ws_pkt.left_len = _remaining;

    esp_err_t err = httpd_ws_recv_frame_part(_req->_req, &ws_pkt, buf.size());
    if (err != ESP_OK) {
        // Part of the payload may have been received, so the position in the
        // stream is unknown. Have the trampoline close the connection
        _failed = true;
        _req->_ws_payload_unread = true;
        ESP_LOGD(TAG, "httpd_ws_recv_frame_part (payload) failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }

    size_t received = _remaining - ws_pkt.left_len;
    _remaining = ws_pkt.left_len;
    return buf.first(received);
}

result<void> request::ws_frame_reader::try_skip() {
    if (!_req || _failed) {
        return error(idfxx::errc::invalid_state);
    }
    std::array<std::byte, 64> scratch;
    while (_remaining > 0) {
        auto part = try_read(scratch);
        if (!part) {
            return error(part.error());
        }
    }
    return {};
}
#endif // ESP_IDF_VERSION >= 6.1.0

result<void> request::try_ws_send_text(std::string_view text) {
    httpd_ws_frame_t ws_pkt{};
    ws_pkt.type = HTTPD_WS_TYPE_TEXT;
    ws_pkt.payload = const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(text.data()));
    ws_pkt.len = text.size();

    esp_err_t err = httpd_ws_send_frame(_req, &ws_pkt);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "httpd_ws_send_frame failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }
    return {};
}

result<void> request::try_ws_send_binary(byte_view data) {
    httpd_ws_frame_t ws_pkt{};
    ws_pkt.type = HTTPD_WS_TYPE_BINARY;
    // httpd only reads the payload of a frame it sends
    ws_pkt.payload = const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(data.data()));
    ws_pkt.len = data.size();

    esp_err_t err = httpd_ws_send_frame(_req, &ws_pkt);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "httpd_ws_send_frame failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }
    return {};
}

result<void> request::try_ws_send(const ws_frame& frame) {
    httpd_ws_frame_t ws_pkt{};
    ws_pkt.type = static_cast<httpd_ws_type_t>(frame.type);
    ws_pkt.final = frame.final;
    ws_pkt.fragmented = !frame.final;
    ws_pkt.payload = const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(frame.data.data()));
    ws_pkt.len = frame.data.size();

    esp_err_t err = httpd_ws_send_frame(_req, &ws_pkt);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "httpd_ws_send_frame failed: %s", esp_err_to_name(err));
        return http_server_error(err);
    }
    return {};
}
#endif // CONFIG_HTTPD_WS_SUPPORT

} // namespace idfxx::http

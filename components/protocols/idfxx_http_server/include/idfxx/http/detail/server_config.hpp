// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Template definition for server::_populate_httpd_config.
// This file must be included from .cpp files that have <esp_http_server.h> available.

#pragma once

/// @cond INTERNAL

#include <idfxx/http/server>

#include <cstdint>
#include <esp_http_server.h>
#include <utility>

namespace idfxx::http::detail {

inline void noop_free(void*) {}

} // namespace idfxx::http::detail

template<typename Config>
idfxx::result<void> idfxx::http::server::_populate_httpd_config(
    struct httpd_config& httpd_cfg,
    const Config& cfg,
    server_ctx* ctx
) {
    if (cfg.max_req_hdr_len == 0 || cfg.max_uri_len == 0) {
        return idfxx::error(idfxx::errc::invalid_arg);
    }
    if ((cfg.keep_alive_idle.has_value() && cfg.keep_alive_idle->count() <= 0) ||
        (cfg.keep_alive_interval.has_value() && cfg.keep_alive_interval->count() <= 0) ||
        (cfg.keep_alive_count.has_value() && *cfg.keep_alive_count <= 0)) {
        return idfxx::error(idfxx::errc::invalid_arg);
    }

    httpd_cfg.task_priority = cfg.priority.value();
    httpd_cfg.stack_size = cfg.stack_size;
    httpd_cfg.core_id = cfg.core_affinity
        ? static_cast<BaseType_t>(std::to_underlying(*cfg.core_affinity))
        : tskNO_AFFINITY;
    httpd_cfg.server_port = cfg.server_port;
    httpd_cfg.ctrl_port = cfg.ctrl_port;
    httpd_cfg.backlog_conn = cfg.backlog_conn;
    httpd_cfg.max_open_sockets = cfg.max_open_sockets;
#ifdef CONFIG_HTTPD_WS_SUPPORT
    // Each WebSocket route has its own slot. One more slot routes the other requests.
    if (cfg.max_ws_routes >= UINT16_MAX) {
        return idfxx::error(idfxx::errc::invalid_arg);
    }
    httpd_cfg.max_uri_handlers = static_cast<uint16_t>(cfg.max_ws_routes + 1);
    ctx->max_ws_routes = cfg.max_ws_routes;
#else
    // One slot routes all requests
    httpd_cfg.max_uri_handlers = 1;
#endif
    httpd_cfg.max_resp_headers = cfg.max_resp_headers;
    httpd_cfg.max_req_hdr_len = cfg.max_req_hdr_len;
    httpd_cfg.max_uri_len = cfg.max_uri_len;
    httpd_cfg.recv_wait_timeout = static_cast<uint16_t>(cfg.recv_wait_timeout.count());
    httpd_cfg.send_wait_timeout = static_cast<uint16_t>(cfg.send_wait_timeout.count());
    httpd_cfg.lru_purge_enable = cfg.lru_purge_enable;
    httpd_cfg.enable_so_linger = cfg.enable_so_linger;
    httpd_cfg.linger_timeout = static_cast<int>(cfg.linger_timeout.count());
    httpd_cfg.keep_alive_enable = cfg.keep_alive_enable;
    // For a value of zero, httpd uses its own keep-alive defaults.
    httpd_cfg.keep_alive_idle =
        cfg.keep_alive_idle ? static_cast<int>(cfg.keep_alive_idle->count()) : 0;
    httpd_cfg.keep_alive_interval =
        cfg.keep_alive_interval ? static_cast<int>(cfg.keep_alive_interval->count()) : 0;
    httpd_cfg.keep_alive_count = cfg.keep_alive_count.value_or(0);

    // The server matches the routes itself, and httpd matches only its own slots
    httpd_cfg.uri_match_fn = server::_match_slot;
    ctx->wildcard_uri_match = cfg.wildcard_uri_match;

    // ESP-IDF calls free() on global_user_ctx if no free function is set.
    // Provide a no-op since the server destructor manages this via unique_ptr.
    httpd_cfg.global_user_ctx = ctx;
    httpd_cfg.global_user_ctx_free_fn = detail::noop_free;

    if (ctx->on_session_open) {
        httpd_cfg.open_fn = server::_session_open_trampoline;
    }
    bool has_session_close = static_cast<bool>(ctx->on_session_close);
#ifdef CONFIG_HTTPD_WS_SUPPORT
    // The close trampoline also releases the records of unregistered WebSocket routes, so it is
    // installed even without a session close handler
    has_session_close = true;
#endif
    if (has_session_close) {
        httpd_cfg.close_fn = server::_session_close_trampoline;
    }
    return {};
}

/// @endcond

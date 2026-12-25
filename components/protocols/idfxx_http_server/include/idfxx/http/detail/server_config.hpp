// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Template definition for server::_populate_httpd_config.
// This file must be included from .cpp files that have <esp_http_server.h> available.

#pragma once

/// @cond INTERNAL

#include <idfxx/chrono>
#include <idfxx/http/detail/keepalive.hpp>
#include <idfxx/http/detail/linger.hpp>
#include <idfxx/http/server>

#include <chrono>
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
    if ((cfg.recv_wait_timeout.has_value() && cfg.recv_wait_timeout->count() <= 0) ||
        (cfg.send_wait_timeout.has_value() && cfg.send_wait_timeout->count() <= 0)) {
        return idfxx::error(idfxx::errc::invalid_arg);
    }
#ifdef CONFIG_LWIP_SO_LINGER
    if (cfg.linger_timeout.has_value() && cfg.linger_timeout->count() < 0) {
        return idfxx::error(idfxx::errc::invalid_arg);
    }
#endif
    if ((cfg.keep_alive_idle.has_value() && cfg.keep_alive_idle->count() <= 0) ||
        (cfg.keep_alive_interval.has_value() && cfg.keep_alive_interval->count() <= 0) ||
        (cfg.keep_alive_count.has_value() && *cfg.keep_alive_count == 0)) {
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
    httpd_cfg.max_uri_handlers = cfg.max_uri_handlers;
    httpd_cfg.max_resp_headers = cfg.max_resp_headers;
    httpd_cfg.max_req_hdr_len = cfg.max_req_hdr_len;
    httpd_cfg.max_uri_len = cfg.max_uri_len;
    using idfxx::chrono::detail::saturating_ceil;
    // For a value of zero, httpd waits without a limit
    httpd_cfg.recv_wait_timeout = cfg.recv_wait_timeout
        ? saturating_ceil<std::chrono::duration<uint16_t>>(*cfg.recv_wait_timeout).count()
        : 0;
    httpd_cfg.send_wait_timeout = cfg.send_wait_timeout
        ? saturating_ceil<std::chrono::duration<uint16_t>>(*cfg.send_wait_timeout).count()
        : 0;
    httpd_cfg.lru_purge_enable = cfg.lru_purge;
#ifdef CONFIG_LWIP_SO_LINGER
    const auto linger = idfxx::http::detail::make_linger_fields(cfg.linger_timeout);
    httpd_cfg.enable_so_linger = linger.enable;
    httpd_cfg.linger_timeout = linger.timeout;
#endif
    httpd_cfg.keep_alive_enable = cfg.keep_alive;
    const auto keep_alive = idfxx::http::detail::make_keep_alive_fields(
        cfg.keep_alive_idle, cfg.keep_alive_interval, cfg.keep_alive_count
    );
    httpd_cfg.keep_alive_idle = keep_alive.idle;
    httpd_cfg.keep_alive_interval = keep_alive.interval;
    httpd_cfg.keep_alive_count = keep_alive.count;

    if (cfg.wildcard_uri_match) {
        httpd_cfg.uri_match_fn = httpd_uri_match_wildcard;
    }
    // Handler registration reads this to decide which routes have a wildcard
    ctx->wildcard_uri_match = cfg.wildcard_uri_match;

    ctx->max_body_size = cfg.max_body_size;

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
